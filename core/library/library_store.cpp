#include "library_store.h"
#include "schema.h"

#include <sqlite3.h>
#include <cstdio>
#include <string>
#include <chrono>

namespace core::library {

std::string toString(StoreError e) {
    switch (e) {
        case StoreError::Ok:         return "Ok";
        case StoreError::OpenFailed: return "OpenFailed";
        case StoreError::SqlError:   return "SqlError";
        case StoreError::NotFound:   return "NotFound";
        case StoreError::Duplicate:  return "Duplicate";
    }
    return "Unknown";
}

namespace {

bool execNoParams(sqlite3* db, const char* sql) {
    char* err = nullptr;
    int rc = sqlite3_exec(db, sql, nullptr, nullptr, &err);
    if (rc != SQLITE_OK) {
        std::fprintf(stderr, "sqlite exec failed: %s\n", err ? err : "(null)");
        sqlite3_free(err);
        return false;
    }
    return true;
}

int64_t nowUnixMs() {
    return static_cast<int64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count());
}

// ---------- Stmt：prepared statement RAII ----------
// 内部辅助类，仅供 LibraryStore 方法在锁内使用。不保证线程安全。
class Stmt {
public:
    Stmt(sqlite3* db, const char* sql) : db_(db) {
        int rc = sqlite3_prepare_v2(db_, sql, -1, &stmt_, nullptr);
        if (rc != SQLITE_OK) {
            std::fprintf(stderr, "sqlite prepare failed: %s | sql=%s\n",
                         sqlite3_errmsg(db_), sql);
            stmt_ = nullptr;
        }
    }
    ~Stmt() { if (stmt_) sqlite3_finalize(stmt_); }
    Stmt(const Stmt&) = delete;
    Stmt& operator=(const Stmt&) = delete;
    Stmt(Stmt&& o) noexcept : db_(o.db_), stmt_(o.stmt_) { o.stmt_ = nullptr; }
    Stmt& operator=(Stmt&& o) noexcept {
        if (this != &o) {
            if (stmt_) sqlite3_finalize(stmt_);
            db_ = o.db_;
            stmt_ = o.stmt_;
            o.stmt_ = nullptr;
        }
        return *this;
    }

    bool valid() const { return stmt_ != nullptr; }

    // bind 用 1-based 索引（sqlite 约定）
    void bind(int idx, int64_t v)  { if (stmt_) sqlite3_bind_int64(stmt_, idx, v); }
    void bind(int idx, int v)      { if (stmt_) sqlite3_bind_int(stmt_, idx, v); }
    void bind(int idx, const std::string& v) {
        if (stmt_) sqlite3_bind_text(stmt_, idx, v.c_str(),
                                     static_cast<int>(v.size()), SQLITE_TRANSIENT);
    }
    void bindNull(int idx) { if (stmt_) sqlite3_bind_null(stmt_, idx); }

    // SELECT 用：返回 true 表示有一行可读；false 表示结束或出错
    bool step() {
        if (!stmt_) return false;
        int rc = sqlite3_step(stmt_);
        if (rc == SQLITE_ROW) return true;
        if (rc == SQLITE_DONE) return false;
        std::fprintf(stderr, "sqlite step failed: %s\n", sqlite3_errmsg(db_));
        return false;
    }

    // INSERT/UPDATE/DELETE 用：返回 true 表示成功执行完
    bool exec() {
        if (!stmt_) return false;
        int rc = sqlite3_step(stmt_);
        if (rc == SQLITE_DONE) return true;
        std::fprintf(stderr, "sqlite exec step failed: %s\n", sqlite3_errmsg(db_));
        return false;
    }

    void reset() {
        if (stmt_) {
            sqlite3_reset(stmt_);
            sqlite3_clear_bindings(stmt_);
        }
    }

    // 列读取用 0-based 索引（sqlite 约定）
    int64_t colInt64(int col) { return sqlite3_column_int64(stmt_, col); }
    int colInt(int col)       { return sqlite3_column_int(stmt_, col); }
    std::string colText(int col) {
        const unsigned char* p = sqlite3_column_text(stmt_, col);
        if (!p) return "";
        int n = sqlite3_column_bytes(stmt_, col);
        return std::string(reinterpret_cast<const char*>(p), static_cast<size_t>(n));
    }
    bool colIsNull(int col) { return sqlite3_column_type(stmt_, col) == SQLITE_NULL; }

private:
    sqlite3* db_ = nullptr;
    sqlite3_stmt* stmt_ = nullptr;
};

} // namespace

LibraryStore::LibraryStore() = default;
LibraryStore::~LibraryStore() { close(); }

StoreError LibraryStore::open(const char* utf8DbPath) {
    std::lock_guard<std::mutex> lk(mtx_);

    if (db_) {
        sqlite3_close(db_);
        db_ = nullptr;
    }

    int rc = sqlite3_open_v2(
        utf8DbPath, &db_,
        SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX,
        nullptr);
    if (rc != SQLITE_OK) {
        std::fprintf(stderr, "sqlite3_open_v2 failed: %s\n",
                     db_ ? sqlite3_errmsg(db_) : "(no handle)");
        if (db_) { sqlite3_close(db_); db_ = nullptr; }
        return StoreError::OpenFailed;
    }

    if (!execNoParams(db_, "PRAGMA foreign_keys = ON;")) {
        sqlite3_close(db_); db_ = nullptr;
        return StoreError::OpenFailed;
    }
    execNoParams(db_, "PRAGMA journal_mode = WAL;");
    execNoParams(db_, "PRAGMA synchronous = NORMAL;");
    execNoParams(db_, "PRAGMA busy_timeout = 5000;");

    if (!schema::applyMigrations(db_)) {
        sqlite3_close(db_); db_ = nullptr;
        return StoreError::SqlError;
    }

    return StoreError::Ok;
}

void LibraryStore::close() {
    std::lock_guard<std::mutex> lk(mtx_);
    if (db_) {
        sqlite3_close(db_);
        db_ = nullptr;
    }
}

bool LibraryStore::isOpen() const {
    std::lock_guard<std::mutex> lk(mtx_);
    return db_ != nullptr;
}

int LibraryStore::schemaVersion() const {
    std::lock_guard<std::mutex> lk(mtx_);
    if (!db_) return -1;
    sqlite3_stmt* stmt = nullptr;
    int rc = sqlite3_prepare_v2(
        db_, "SELECT COALESCE(MAX(version), 0) FROM schema_version;",
        -1, &stmt, nullptr);
    if (rc != SQLITE_OK) return -1;
    int v = 0;
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        v = sqlite3_column_int(stmt, 0);
    }
    sqlite3_finalize(stmt);
    return v;
}

bool LibraryStore::hasTable(const char* name) const {
    std::lock_guard<std::mutex> lk(mtx_);
    if (!db_) return false;
    sqlite3_stmt* stmt = nullptr;
    int rc = sqlite3_prepare_v2(
        db_,
        "SELECT 1 FROM sqlite_master WHERE type='table' AND name=?;",
        -1, &stmt, nullptr);
    if (rc != SQLITE_OK) return false;
    sqlite3_bind_text(stmt, 1, name, -1, SQLITE_STATIC);
    bool exists = (sqlite3_step(stmt) == SQLITE_ROW);
    sqlite3_finalize(stmt);
    return exists;
}

// ============================================================
// Artists
// ============================================================

int64_t LibraryStore::insertArtist(const std::string& name, const std::string& sort_name) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (!db_) return -1;

    Stmt s(db_, "INSERT INTO artists(name, sort_name) VALUES (?, ?);");
    if (!s.valid()) return -1;
    s.bind(1, name);
    s.bind(2, sort_name);
    if (!s.exec()) return -1;
    return sqlite3_last_insert_rowid(db_);
}

std::optional<ArtistRow> LibraryStore::findArtistByName(const std::string& name) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (!db_) return std::nullopt;

    Stmt s(db_, "SELECT id, name, sort_name FROM artists WHERE name = ? ORDER BY id LIMIT 1;");
    if (!s.valid()) return std::nullopt;
    s.bind(1, name);
    if (!s.step()) return std::nullopt;

    ArtistRow r;
    r.id = s.colInt64(0);
    r.name = s.colText(1);
    r.sort_name = s.colText(2);
    return r;
}

int64_t LibraryStore::findOrCreateArtist(const std::string& name, const std::string& sort_name) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (!db_) return -1;

    // 先查
    {
        Stmt sel(db_, "SELECT id FROM artists WHERE name = ? ORDER BY id LIMIT 1;");
        if (!sel.valid()) return -1;
        sel.bind(1, name);
        if (sel.step()) return sel.colInt64(0);
    }

    // 未命中，插入
    Stmt ins(db_, "INSERT INTO artists(name, sort_name) VALUES (?, ?);");
    if (!ins.valid()) return -1;
    ins.bind(1, name);
    ins.bind(2, sort_name);
    if (!ins.exec()) return -1;
    return sqlite3_last_insert_rowid(db_);
}

int64_t LibraryStore::countArtists() {
    std::lock_guard<std::mutex> lk(mtx_);
    if (!db_) return -1;

    Stmt s(db_, "SELECT COUNT(*) FROM artists;");
    if (!s.valid()) return -1;
    if (!s.step()) return -1;
    return s.colInt64(0);
}

// ============================================================
// Genres
// ============================================================

int64_t LibraryStore::findOrCreateGenre(const std::string& name,
                                        const std::string& sort_name,
                                        const std::string& normalized_name) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (!db_) return -1;

    // 先尝试插入（normalized_name 有 UNIQUE 约束；已存在时被 OR IGNORE 静默跳过）
    {
        Stmt ins(db_, "INSERT OR IGNORE INTO genres(name, sort_name, normalized_name) VALUES (?, ?, ?);");
        if (!ins.valid()) return -1;
        ins.bind(1, name);
        ins.bind(2, sort_name);
        ins.bind(3, normalized_name);
        if (!ins.exec()) return -1;
    }

    // 再查，得到 id（无论是刚插入的还是原本就有的）
    Stmt sel(db_, "SELECT id FROM genres WHERE normalized_name = ?;");
    if (!sel.valid()) return -1;
    sel.bind(1, normalized_name);
    if (!sel.step()) return -1;
    return sel.colInt64(0);
}

std::optional<GenreRow> LibraryStore::findGenreByNormalized(const std::string& normalized_name) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (!db_) return std::nullopt;

    Stmt s(db_, "SELECT id, name, sort_name, normalized_name FROM genres WHERE normalized_name = ?;");
    if (!s.valid()) return std::nullopt;
    s.bind(1, normalized_name);
    if (!s.step()) return std::nullopt;

    GenreRow r;
    r.id = s.colInt64(0);
    r.name = s.colText(1);
    r.sort_name = s.colText(2);
    r.normalized_name = s.colText(3);
    return r;
}

int64_t LibraryStore::countGenres() {
    std::lock_guard<std::mutex> lk(mtx_);
    if (!db_) return -1;

    Stmt s(db_, "SELECT COUNT(*) FROM genres;");
    if (!s.valid()) return -1;
    if (!s.step()) return -1;
    return s.colInt64(0);
}

// ============================================================
// Albums
// ============================================================

int64_t LibraryStore::findOrCreateAlbum(const std::string& title,
                                        int64_t album_artist_id,
                                        int year,
                                        const std::string& sort_name) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (!db_) return -1;

    // 先查（album_artist_id 为 -1 时映射成 NULL，但唯一索引用了 COALESCE(album_artist_id, -1)）
    {
        Stmt sel(db_,
            "SELECT id FROM albums WHERE title = ? "
            "AND COALESCE(album_artist_id, -1) = ? ORDER BY id LIMIT 1;");
        if (!sel.valid()) return -1;
        sel.bind(1, title);
        sel.bind(2, album_artist_id);
        if (sel.step()) return sel.colInt64(0);
    }

    // 未命中，插入
    Stmt ins(db_,
        "INSERT INTO albums(title, album_artist_id, year, sort_name) "
        "VALUES (?, ?, ?, ?);");
    if (!ins.valid()) return -1;
    ins.bind(1, title);
    if (album_artist_id < 0) ins.bindNull(2);
    else                     ins.bind(2, album_artist_id);
    if (year > 0) ins.bind(3, year);
    else          ins.bindNull(3);
    ins.bind(4, sort_name);
    if (!ins.exec()) return -1;
    return sqlite3_last_insert_rowid(db_);
}

// ============================================================
// Tracks
// ============================================================

int64_t LibraryStore::insertTrack(const TrackInsertParams& p) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (!db_) return -1;

    Stmt ins(db_,
        "INSERT INTO tracks("
        "  fingerprint, work_key, album_id, primary_artist_id,"
        "  title, track_no, disc_no, duration_ms, year, genre,"
        "  title_sort, artist_sort, album_sort,"
        "  title_search, artist_search, album_search,"
        "  codec, sample_rate, channels, bitrate,"
        "  has_local_file, added_at, fingerprint_version"
        ") VALUES ("
        "  ?, ?, ?, ?,"
        "  ?, ?, ?, ?, ?, ?,"
        "  ?, ?, ?,"
        "  ?, ?, ?,"
        "  ?, ?, ?, ?,"
        "  0, ?, ?"
        ");");
    if (!ins.valid()) return -1;

    int idx = 1;
    ins.bind(idx++, p.fingerprint);
    if (p.work_key.empty()) ins.bindNull(idx++); else ins.bind(idx++, p.work_key);
    if (p.album_id < 0) ins.bindNull(idx++); else ins.bind(idx++, p.album_id);
    if (p.primary_artist_id < 0) ins.bindNull(idx++); else ins.bind(idx++, p.primary_artist_id);
    ins.bind(idx++, p.title);
    if (p.track_no > 0) ins.bind(idx++, p.track_no); else ins.bindNull(idx++);
    if (p.disc_no > 0)  ins.bind(idx++, p.disc_no);  else ins.bindNull(idx++);
    ins.bind(idx++, p.duration_ms);
    if (p.year > 0) ins.bind(idx++, p.year); else ins.bindNull(idx++);
    if (p.genre.empty()) ins.bindNull(idx++); else ins.bind(idx++, p.genre);
    ins.bind(idx++, p.title_sort);
    ins.bind(idx++, p.artist_sort);
    ins.bind(idx++, p.album_sort);
    ins.bind(idx++, p.title_search);
    ins.bind(idx++, p.artist_search);
    ins.bind(idx++, p.album_search);
    if (p.codec.empty()) ins.bindNull(idx++); else ins.bind(idx++, p.codec);
    if (p.sample_rate > 0) ins.bind(idx++, p.sample_rate); else ins.bindNull(idx++);
    if (p.channels > 0)    ins.bind(idx++, p.channels);    else ins.bindNull(idx++);
    if (p.bitrate > 0)     ins.bind(idx++, p.bitrate);     else ins.bindNull(idx++);
    ins.bind(idx++, p.added_at);
    ins.bind(idx++, p.fingerprint_version);

    if (!ins.exec()) return -1;
    return sqlite3_last_insert_rowid(db_);
}

std::optional<int64_t> LibraryStore::findTrackByFingerprint(const std::string& fingerprint) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (!db_) return std::nullopt;

    Stmt s(db_, "SELECT id FROM tracks WHERE fingerprint = ?;");
    if (!s.valid()) return std::nullopt;
    s.bind(1, fingerprint);
    if (!s.step()) return std::nullopt;
    return s.colInt64(0);
}

// ============================================================
// Track files
// ============================================================

int64_t LibraryStore::insertTrackFile(int64_t track_id,
                                      const std::string& file_path,
                                      const std::string& folder_path,
                                      const std::string& file_name,
                                      int64_t file_size,
                                      int64_t file_mtime,
                                      int64_t fp_size,
                                      int64_t fp_mtime,
                                      int64_t fp_verified_at,
                                      int64_t added_at) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (!db_) return -1;

    Stmt ins(db_,
        "INSERT INTO track_files("
        "  track_id, file_path, folder_path, file_name,"
        "  file_size, file_mtime, present, added_at,"
        "  fp_size, fp_mtime, fp_verified_at"
        ") VALUES (?, ?, ?, ?, ?, ?, 1, ?, ?, ?, ?);");
    if (!ins.valid()) return -1;

    int idx = 1;
    ins.bind(idx++, track_id);
    ins.bind(idx++, file_path);
    ins.bind(idx++, folder_path);
    ins.bind(idx++, file_name);
    ins.bind(idx++, file_size);
    ins.bind(idx++, file_mtime);
    ins.bind(idx++, added_at);
    if (fp_size >= 0) ins.bind(idx++, fp_size); else ins.bindNull(idx++);
    if (fp_mtime >= 0) ins.bind(idx++, fp_mtime); else ins.bindNull(idx++);
    if (fp_verified_at >= 0) ins.bind(idx++, fp_verified_at); else ins.bindNull(idx++);

    if (!ins.exec()) return -1;
    return sqlite3_last_insert_rowid(db_);
}

std::optional<TrackFileRow> LibraryStore::findTrackFileByPath(const std::string& file_path) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (!db_) return std::nullopt;

    Stmt s(db_,
        "SELECT id, track_id, file_path, file_size, file_mtime, present, fp_verified_at "
        "FROM track_files WHERE file_path = ?;");
    if (!s.valid()) return std::nullopt;
    s.bind(1, file_path);
    if (!s.step()) return std::nullopt;

    TrackFileRow r;
    r.id = s.colInt64(0);
    r.track_id = s.colInt64(1);
    r.file_path = s.colText(2);
    r.file_size = s.colInt64(3);
    r.file_mtime = s.colInt64(4);
    r.present = s.colInt(5);
    if (!s.colIsNull(6)) r.fp_verified_at = s.colInt64(6);
    return r;
}

void LibraryStore::markFilePresent(int64_t track_file_id,
                                   int64_t file_size,
                                   int64_t file_mtime,
                                   int64_t fp_verified_at) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (!db_) return;

    Stmt s(db_,
        "UPDATE track_files SET present = 1, file_size = ?, file_mtime = ?, "
        "fp_verified_at = ? WHERE id = ?;");
    if (!s.valid()) return;
    s.bind(1, file_size);
    s.bind(2, file_mtime);
    if (fp_verified_at >= 0) s.bind(3, fp_verified_at);
    else                     s.bindNull(3);
    s.bind(4, track_file_id);
    s.exec();
}

void LibraryStore::reassignTrackFile(int64_t track_file_id,
                                     int64_t new_track_id,
                                     int64_t file_size,
                                     int64_t file_mtime,
                                     int64_t fp_verified_at) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (!db_) return;

    Stmt s(db_,
        "UPDATE track_files SET track_id = ?, present = 1, file_size = ?, "
        "file_mtime = ?, fp_verified_at = ? WHERE id = ?;");
    if (!s.valid()) return;
    s.bind(1, new_track_id);
    s.bind(2, file_size);
    s.bind(3, file_mtime);
    if (fp_verified_at >= 0) s.bind(4, fp_verified_at);
    else                     s.bindNull(4);
    s.bind(5, track_file_id);
    s.exec();
}

// ============================================================
// Track 关联
// ============================================================

void LibraryStore::insertTrackArtist(int64_t track_id, int64_t artist_id,
                                     const std::string& role, int position) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (!db_) return;

    Stmt s(db_,
        "INSERT OR IGNORE INTO track_artists(track_id, artist_id, role, position) "
        "VALUES (?, ?, ?, ?);");
    if (!s.valid()) return;
    s.bind(1, track_id);
    s.bind(2, artist_id);
    s.bind(3, role);
    s.bind(4, position);
    s.exec();
}

void LibraryStore::insertTrackGenre(int64_t track_id, int64_t genre_id, int position) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (!db_) return;

    Stmt s(db_,
        "INSERT OR IGNORE INTO track_genres(track_id, genre_id, position) "
        "VALUES (?, ?, ?);");
    if (!s.valid()) return;
    s.bind(1, track_id);
    s.bind(2, genre_id);
    s.bind(3, position);
    s.exec();
}

// ============================================================
// 批量更新
// ============================================================

void LibraryStore::markAllFilesAbsent() {
    std::lock_guard<std::mutex> lk(mtx_);
    if (!db_) return;
    execNoParams(db_, "UPDATE track_files SET present = 0;");
}

void LibraryStore::recalcAllHasLocalFile() {
    std::lock_guard<std::mutex> lk(mtx_);
    if (!db_) return;
    execNoParams(db_,
        "UPDATE tracks SET has_local_file = EXISTS("
        "  SELECT 1 FROM track_files "
        "  WHERE track_files.track_id = tracks.id AND track_files.present = 1"
        ");");
}

std::vector<LibraryStore::TrackSummary> LibraryStore::listAllTracks() {
    std::lock_guard<std::mutex> lk(mtx_);
    std::vector<TrackSummary> out;
    if (!db_) return out;

    Stmt s(db_,
        "SELECT t.id, t.title, "
        "       COALESCE(a.name, ''), "
        "       COALESCE(al.title, ''), "
        "       t.duration_ms, t.has_local_file "
        "FROM tracks t "
        "LEFT JOIN artists a ON a.id = t.primary_artist_id "
        "LEFT JOIN albums al ON al.id = t.album_id "
        "ORDER BY t.title_sort;");
    if (!s.valid()) return out;

    while (s.step()) {
        TrackSummary r;
        r.id = s.colInt64(0);
        r.title = s.colText(1);
        r.artist_name = s.colText(2);
        r.album_title = s.colText(3);
        r.duration_ms = s.colInt64(4);
        r.has_local_file = s.colInt(5);
        out.push_back(std::move(r));
    }
    return out;
}

void LibraryStore::upsertLibraryFolder(const std::string& path, bool checked) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (!db_) return;

    Stmt s(db_,
        "INSERT INTO library_folders(path, checked, added_at) "
        "VALUES (?, ?, ?) "
        "ON CONFLICT(path) DO UPDATE SET checked = excluded.checked;");
    if (!s.valid()) return;
    s.bind(1, path);
    s.bind(2, checked ? 1 : 0);
    s.bind(3, nowUnixMs());
    s.exec();
}

void LibraryStore::removeLibraryFolder(const std::string& path) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (!db_) return;

    Stmt s(db_, "DELETE FROM library_folders WHERE path = ?;");
    if (!s.valid()) return;
    s.bind(1, path);
    s.exec();
}

std::vector<LibraryFolderRow> LibraryStore::listLibraryFolders() {
    std::lock_guard<std::mutex> lk(mtx_);
    std::vector<LibraryFolderRow> out;
    if (!db_) return out;

    Stmt s(db_,
        "SELECT path, checked, added_at FROM library_folders ORDER BY path;");
    if (!s.valid()) return out;

    while (s.step()) {
        LibraryFolderRow r;
        r.path = s.colText(0);
        r.checked = s.colInt(1);
        r.added_at = s.colInt64(2);
        out.push_back(std::move(r));
    }
    return out;
}


} // namespace core::library