#include "library_store.h"
#include "schema.h"
#include "path_utils.h"
#include "sort_key.h"
#include "store_util.h"

#include <sqlite3.h>
#include <cstdio>
#include <ctime>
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

} // namespace

using detail::Stmt;
using detail::ScopedTx;
using detail::clearErr;
using detail::setErr;
using detail::setSqliteErr;


namespace {
bool localTmFromMs(int64_t ms, std::tm& outTm) {
    int64_t sec = ms / 1000;
    if (ms % 1000 != 0 && ms < 0) --sec;
    std::time_t t = static_cast<std::time_t>(sec);
#ifdef _WIN32
    if (localtime_s(&outTm, &t) != 0) return false;
#else
    if (!localtime_r(&t, &outTm)) return false;
#endif
    return true;
}

void localDaySqlFunc(sqlite3_context* ctx, int argc, sqlite3_value** argv) {
    if (argc != 1 || sqlite3_value_type(argv[0]) == SQLITE_NULL) {
        sqlite3_result_null(ctx);
        return;
    }
    const int64_t ms = sqlite3_value_int64(argv[0]);
    std::tm tmv{};
    if (!localTmFromMs(ms, tmv)) {
        sqlite3_result_null(ctx);
        return;
    }
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d",
                  tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday);
    sqlite3_result_text(ctx, buf, -1, SQLITE_TRANSIENT);
}
} // namespace

namespace detail {
bool registerLocalDayFunction(sqlite3* db) {
    if (!db) return false;
    int rc = sqlite3_create_function_v2(
        db, "local_day", 1, SQLITE_UTF8 | SQLITE_DETERMINISTIC,
        nullptr, localDaySqlFunc, nullptr, nullptr, nullptr);
    if (rc != SQLITE_OK) {
        std::fprintf(stderr, "register local_day failed: %s\n", sqlite3_errmsg(db));
        return false;
    }
    return true;
}
} // namespace detail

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

    if (!detail::registerLocalDayFunction(db_)) {
        sqlite3_close(db_); db_ = nullptr;
        return StoreError::SqlError;
    }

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

int64_t LibraryStore::insertArtist(const std::string& name, const std::string& sort_name,
                                   std::string* err) {
    std::lock_guard<std::mutex> lk(mtx_);
    clearErr(err);
    if (!db_) { setSqliteErr(nullptr, err, "insertArtist"); return -1; }

    Stmt s(db_, "INSERT INTO artists(name, sort_name) VALUES (?, ?);");
    if (!s.valid()) { setSqliteErr(db_, err, "insertArtist", s.lastError()); return -1; }
    s.bind(1, name);
    s.bind(2, sort_name);
    if (!s.exec()) { setSqliteErr(db_, err, "insertArtist", s.lastError()); return -1; }
    return sqlite3_last_insert_rowid(db_);
}

std::optional<ArtistRow> LibraryStore::findArtistByName(const std::string& name,
                                                        std::string* err) {
    std::lock_guard<std::mutex> lk(mtx_);
    clearErr(err);
    if (!db_) { setSqliteErr(nullptr, err, "findArtistByName"); return std::nullopt; }

    Stmt s(db_, "SELECT id, name, sort_name FROM artists WHERE name = ? ORDER BY id LIMIT 1;");
    if (!s.valid()) { setSqliteErr(db_, err, "findArtistByName", s.lastError()); return std::nullopt; }
    s.bind(1, name);
    if (s.stepRaw() != SQLITE_ROW) {
        if (s.hasError()) setSqliteErr(db_, err, "findArtistByName", s.lastError());
        return std::nullopt;
    }

    ArtistRow r;
    r.id = s.colInt64(0);
    r.name = s.colText(1);
    r.sort_name = s.colText(2);
    return r;
}

int64_t LibraryStore::findOrCreateArtistLocked(const std::string& name,
                                               const std::string& sort_name,
                                               std::string* err) {
    {
        Stmt sel(db_, "SELECT id FROM artists WHERE name = ? ORDER BY id LIMIT 1;");
        if (!sel.valid()) { setSqliteErr(db_, err, "findOrCreateArtist", sel.lastError()); return -1; }
        sel.bind(1, name);
        int rc = sel.stepRaw();
        if (rc == SQLITE_ROW) return sel.colInt64(0);
        if (sel.hasError()) { setSqliteErr(db_, err, "findOrCreateArtist", sel.lastError()); return -1; }
    }

    Stmt ins(db_, "INSERT INTO artists(name, sort_name) VALUES (?, ?);");
    if (!ins.valid()) { setSqliteErr(db_, err, "findOrCreateArtist", ins.lastError()); return -1; }
    ins.bind(1, name);
    ins.bind(2, sort_name);
    if (!ins.exec()) { setSqliteErr(db_, err, "findOrCreateArtist", ins.lastError()); return -1; }
    return sqlite3_last_insert_rowid(db_);
}

int64_t LibraryStore::findOrCreateArtist(const std::string& name, const std::string& sort_name,
                                         std::string* err) {
    std::lock_guard<std::mutex> lk(mtx_);
    clearErr(err);
    if (!db_) { setSqliteErr(nullptr, err, "findOrCreateArtist"); return -1; }
    ScopedTx tx(db_, err);
    if (!tx.ok()) return -1;
    int64_t id = findOrCreateArtistLocked(name, sort_name, err);
    if (id < 0 || !tx.commit()) return -1;
    return id;
}

int64_t LibraryStore::countArtists(std::string* err) {
    std::lock_guard<std::mutex> lk(mtx_);
    clearErr(err);
    if (!db_) { setSqliteErr(nullptr, err, "countArtists"); return -1; }

    Stmt s(db_, "SELECT COUNT(*) FROM artists;");
    if (!s.valid()) { setSqliteErr(db_, err, "countArtists", s.lastError()); return -1; }
    if (s.stepRaw() != SQLITE_ROW) {
        setSqliteErr(db_, err, "countArtists", s.lastError().empty() ? "count query returned no row" : s.lastError());
        return -1;
    }
    return s.colInt64(0);
}

// ============================================================
// Genres
// ============================================================

int64_t LibraryStore::findOrCreateGenreLocked(const std::string& name,
                                              const std::string& sort_name,
                                              const std::string& normalized_name,
                                              std::string* err) {
    {
        Stmt ins(db_, "INSERT OR IGNORE INTO genres(name, sort_name, normalized_name) VALUES (?, ?, ?);");
        if (!ins.valid()) { setSqliteErr(db_, err, "findOrCreateGenre", ins.lastError()); return -1; }
        ins.bind(1, name);
        ins.bind(2, sort_name);
        ins.bind(3, normalized_name);
        if (!ins.exec()) { setSqliteErr(db_, err, "findOrCreateGenre", ins.lastError()); return -1; }
    }

    Stmt sel(db_, "SELECT id FROM genres WHERE normalized_name = ?;");
    if (!sel.valid()) { setSqliteErr(db_, err, "findOrCreateGenre", sel.lastError()); return -1; }
    sel.bind(1, normalized_name);
    if (sel.stepRaw() != SQLITE_ROW) {
        setSqliteErr(db_, err, "findOrCreateGenre",
                     sel.lastError().empty() ? "genre row missing after insert" : sel.lastError());
        return -1;
    }
    return sel.colInt64(0);
}

int64_t LibraryStore::findOrCreateGenre(const std::string& name,
                                        const std::string& sort_name,
                                        const std::string& normalized_name,
                                        std::string* err) {
    std::lock_guard<std::mutex> lk(mtx_);
    clearErr(err);
    if (!db_) { setSqliteErr(nullptr, err, "findOrCreateGenre"); return -1; }
    ScopedTx tx(db_, err);
    if (!tx.ok()) return -1;
    int64_t id = findOrCreateGenreLocked(name, sort_name, normalized_name, err);
    if (id < 0 || !tx.commit()) return -1;
    return id;
}

std::optional<GenreRow> LibraryStore::findGenreByNormalized(const std::string& normalized_name,
                                                            std::string* err) {
    std::lock_guard<std::mutex> lk(mtx_);
    clearErr(err);
    if (!db_) { setSqliteErr(nullptr, err, "findGenreByNormalized"); return std::nullopt; }

    Stmt s(db_, "SELECT id, name, sort_name, normalized_name FROM genres WHERE normalized_name = ?;");
    if (!s.valid()) { setSqliteErr(db_, err, "findGenreByNormalized", s.lastError()); return std::nullopt; }
    s.bind(1, normalized_name);
    if (s.stepRaw() != SQLITE_ROW) {
        if (s.hasError()) setSqliteErr(db_, err, "findGenreByNormalized", s.lastError());
        return std::nullopt;
    }

    GenreRow r;
    r.id = s.colInt64(0);
    r.name = s.colText(1);
    r.sort_name = s.colText(2);
    r.normalized_name = s.colText(3);
    return r;
}

int64_t LibraryStore::countGenres(std::string* err) {
    std::lock_guard<std::mutex> lk(mtx_);
    clearErr(err);
    if (!db_) { setSqliteErr(nullptr, err, "countGenres"); return -1; }

    Stmt s(db_, "SELECT COUNT(*) FROM genres;");
    if (!s.valid()) { setSqliteErr(db_, err, "countGenres", s.lastError()); return -1; }
    if (s.stepRaw() != SQLITE_ROW) {
        setSqliteErr(db_, err, "countGenres", s.lastError().empty() ? "count query returned no row" : s.lastError());
        return -1;
    }
    return s.colInt64(0);
}

// ============================================================
// Albums
// ============================================================

int64_t LibraryStore::findOrCreateAlbumLocked(const std::string& title,
                                              int64_t album_artist_id,
                                              int year,
                                              const std::string& sort_name,
                                              std::string* err) {
    {
        Stmt sel(db_,
            "SELECT id FROM albums WHERE title = ? "
            "AND COALESCE(album_artist_id, -1) = ? ORDER BY id LIMIT 1;");
        if (!sel.valid()) { setSqliteErr(db_, err, "findOrCreateAlbum", sel.lastError()); return -1; }
        sel.bind(1, title);
        sel.bind(2, album_artist_id);
        int rc = sel.stepRaw();
        if (rc == SQLITE_ROW) return sel.colInt64(0);
        if (sel.hasError()) { setSqliteErr(db_, err, "findOrCreateAlbum", sel.lastError()); return -1; }
    }

    Stmt ins(db_,
        "INSERT INTO albums(title, album_artist_id, year, sort_name) "
        "VALUES (?, ?, ?, ?);");
    if (!ins.valid()) { setSqliteErr(db_, err, "findOrCreateAlbum", ins.lastError()); return -1; }
    ins.bind(1, title);
    if (album_artist_id < 0) ins.bindNull(2);
    else                     ins.bind(2, album_artist_id);
    if (year > 0) ins.bind(3, year);
    else          ins.bindNull(3);
    ins.bind(4, sort_name);
    if (!ins.exec()) { setSqliteErr(db_, err, "findOrCreateAlbum", ins.lastError()); return -1; }
    return sqlite3_last_insert_rowid(db_);
}

int64_t LibraryStore::findOrCreateAlbum(const std::string& title,
                                        int64_t album_artist_id,
                                        int year,
                                        const std::string& sort_name,
                                        std::string* err) {
    std::lock_guard<std::mutex> lk(mtx_);
    clearErr(err);
    if (!db_) { setSqliteErr(nullptr, err, "findOrCreateAlbum"); return -1; }
    ScopedTx tx(db_, err);
    if (!tx.ok()) return -1;
    int64_t id = findOrCreateAlbumLocked(title, album_artist_id, year, sort_name, err);
    if (id < 0 || !tx.commit()) return -1;
    return id;
}

// ============================================================
// Tracks
// ============================================================

int64_t LibraryStore::insertTrackLocked(const TrackInsertParams& p, std::string* err) {
    Stmt ins(db_,
        "INSERT INTO tracks("
        "  fingerprint, work_key, album_id, primary_artist_id,"
        "  title, track_no, disc_no, duration_ms, year, genre,"
        "  title_sort, artist_sort, album_sort,"
        "  title_search, artist_search, album_search,"
        "  codec, sample_rate, channels, bitrate,"
        "  has_local_file, added_at"
        ") VALUES ("
        "  ?, ?, ?, ?,"
        "  ?, ?, ?, ?, ?, ?,"
        "  ?, ?, ?,"
        "  ?, ?, ?,"
        "  ?, ?, ?, ?,"
        "  0, ?"
        ");");
    if (!ins.valid()) { setSqliteErr(db_, err, "insertTrack", ins.lastError()); return -1; }

    int idx = 1;
    ins.bind(idx++, p.fingerprint);
    // work_key 为 NOT NULL：调用方未给出时按未知作品退到 "未知\x1f指纹"
    if (p.work_key.empty()) ins.bind(idx++, makeUnknownWorkKey(p.fingerprint));
    else                    ins.bind(idx++, p.work_key);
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

    if (!ins.exec()) { setSqliteErr(db_, err, "insertTrack", ins.lastError()); return -1; }
    return sqlite3_last_insert_rowid(db_);
}

int64_t LibraryStore::insertTrack(const TrackInsertParams& p, std::string* err) {
    std::lock_guard<std::mutex> lk(mtx_);
    clearErr(err);
    if (!db_) { setSqliteErr(nullptr, err, "insertTrack"); return -1; }
    if (p.fingerprint.empty()) {
        setErr(err, "insertTrack: empty fingerprint");
        return -1;
    }
    ScopedTx tx(db_, err);
    if (!tx.ok()) return -1;
    int64_t id = insertTrackLocked(p, err);
    if (id < 0 || !tx.commit()) return -1;
    return id;
}

std::optional<int64_t> LibraryStore::findTrackByFingerprint(const std::string& fingerprint,
                                                            std::string* err) {
    std::lock_guard<std::mutex> lk(mtx_);
    clearErr(err);
    if (!db_) { setSqliteErr(nullptr, err, "findTrackByFingerprint"); return std::nullopt; }

    Stmt s(db_, "SELECT id FROM tracks WHERE fingerprint = ?;");
    if (!s.valid()) { setSqliteErr(db_, err, "findTrackByFingerprint", s.lastError()); return std::nullopt; }
    s.bind(1, fingerprint);
    if (s.stepRaw() != SQLITE_ROW) {
        if (s.hasError()) setSqliteErr(db_, err, "findTrackByFingerprint", s.lastError());
        return std::nullopt;
    }
    return s.colInt64(0);
}

// ============================================================
// Track files
// ============================================================

bool LibraryStore::updateHasLocalFileForTrackLocked(int64_t track_id, std::string* err) {
    Stmt u(db_,
        "UPDATE tracks SET has_local_file = EXISTS("
        "  SELECT 1 FROM track_files WHERE track_id = ? AND present = 1"
        ") WHERE id = ?;");
    if (!u.valid()) { setSqliteErr(db_, err, "updateHasLocalFile", u.lastError()); return false; }
    u.bind(1, track_id);
    u.bind(2, track_id);
    if (!u.exec()) { setSqliteErr(db_, err, "updateHasLocalFile", u.lastError()); return false; }
    return true;
}

int64_t LibraryStore::insertTrackFileLocked(int64_t track_id,
                                            const std::string& norm_file,
                                            int64_t file_size,
                                            int64_t file_mtime,
                                            int64_t fp_size,
                                            int64_t fp_mtime,
                                            int64_t fp_verified_at,
                                            int64_t added_at,
                                            std::string* err) {
    std::string norm_folder, norm_name;
    splitNormalizedPath(norm_file, norm_folder, norm_name);

    Stmt ins(db_,
        "INSERT INTO track_files("
        "  track_id, file_path, folder_path, file_name,"
        "  file_size, file_mtime, present, added_at,"
        "  fp_size, fp_mtime, fp_verified_at"
        ") VALUES (?, ?, ?, ?, ?, ?, 1, ?, ?, ?, ?);");
    if (!ins.valid()) { setSqliteErr(db_, err, "insertTrackFile", ins.lastError()); return -1; }

    int idx = 1;
    ins.bind(idx++, track_id);
    ins.bind(idx++, norm_file);
    ins.bind(idx++, norm_folder);
    ins.bind(idx++, norm_name);
    ins.bind(idx++, file_size);
    ins.bind(idx++, file_mtime);
    ins.bind(idx++, added_at);
    if (fp_size >= 0) ins.bind(idx++, fp_size); else ins.bindNull(idx++);
    if (fp_mtime >= 0) ins.bind(idx++, fp_mtime); else ins.bindNull(idx++);
    if (fp_verified_at >= 0) ins.bind(idx++, fp_verified_at); else ins.bindNull(idx++);

    if (!ins.exec()) { setSqliteErr(db_, err, "insertTrackFile", ins.lastError()); return -1; }
    int64_t file_id = sqlite3_last_insert_rowid(db_);
    if (!updateHasLocalFileForTrackLocked(track_id, err)) return -1;
    return file_id;
}

int64_t LibraryStore::insertTrackFile(int64_t track_id,
                                      const std::string& file_path,
                                      const std::string& folder_path,
                                      const std::string& file_name,
                                      int64_t file_size,
                                      int64_t file_mtime,
                                      int64_t fp_size,
                                      int64_t fp_mtime,
                                      int64_t fp_verified_at,
                                      int64_t added_at,
                                      std::string* err) {
    std::lock_guard<std::mutex> lk(mtx_);
    clearErr(err);
    if (!db_) { setSqliteErr(nullptr, err, "insertTrackFile"); return -1; }
    (void)folder_path;
    (void)file_name;
    const std::string norm_file = normalizePath(file_path);
    if (norm_file.empty()) {
        setErr(err, "insertTrackFile: empty or invalid file_path");
        return -1;
    }
    ScopedTx tx(db_, err);
    if (!tx.ok()) return -1;
    int64_t id = insertTrackFileLocked(track_id, norm_file, file_size, file_mtime,
                                       fp_size, fp_mtime, fp_verified_at, added_at, err);
    if (id < 0 || !tx.commit()) return -1;
    return id;
}

std::optional<TrackFileRow> LibraryStore::findTrackFileByPath(const std::string& file_path,
                                                              std::string* err) {
    std::lock_guard<std::mutex> lk(mtx_);
    clearErr(err);
    if (!db_) { setSqliteErr(nullptr, err, "findTrackFileByPath"); return std::nullopt; }

    const std::string norm_file = normalizePath(file_path);
    if (norm_file.empty()) return std::nullopt;
    Stmt s(db_,
        "SELECT id, track_id, file_path, file_size, file_mtime, present, fp_verified_at "
        "FROM track_files WHERE file_path = ? COLLATE " CORE_LIBRARY_PATH_COLLATE ";");
    if (!s.valid()) { setSqliteErr(db_, err, "findTrackFileByPath", s.lastError()); return std::nullopt; }
    s.bind(1, norm_file);
    if (s.stepRaw() != SQLITE_ROW) {
        if (s.hasError()) setSqliteErr(db_, err, "findTrackFileByPath", s.lastError());
        return std::nullopt;
    }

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

bool LibraryStore::markFilePresent(int64_t track_file_id,
                                   int64_t file_size,
                                   int64_t file_mtime,
                                   int64_t fp_verified_at,
                                   std::string* err) {
    std::lock_guard<std::mutex> lk(mtx_);
    clearErr(err);
    if (!db_) { setSqliteErr(nullptr, err, "markFilePresent"); return false; }

    ScopedTx tx(db_, err);
    if (!tx.ok()) return false;

    int64_t track_id = -1;
    {
        Stmt s(db_, "SELECT track_id FROM track_files WHERE id = ?;");
        if (!s.valid()) { setSqliteErr(db_, err, "markFilePresent", s.lastError()); return false; }
        s.bind(1, track_file_id);
        if (s.stepRaw() != SQLITE_ROW) {
            if (s.hasError()) setSqliteErr(db_, err, "markFilePresent", s.lastError());
            else setErr(err, "markFilePresent: track_file id " + std::to_string(track_file_id) + " not found");
            return false;
        }
        track_id = s.colInt64(0);
    }

    Stmt u(db_,
        "UPDATE track_files SET present = 1, file_size = ?, file_mtime = ?, "
        "fp_verified_at = ? WHERE id = ?;");
    if (!u.valid()) { setSqliteErr(db_, err, "markFilePresent", u.lastError()); return false; }
    u.bind(1, file_size);
    u.bind(2, file_mtime);
    if (fp_verified_at >= 0) u.bind(3, fp_verified_at);
    else                     u.bindNull(3);
    u.bind(4, track_file_id);
    if (!u.exec()) { setSqliteErr(db_, err, "markFilePresent", u.lastError()); return false; }
    if (!updateHasLocalFileForTrackLocked(track_id, err)) return false;
    return tx.commit();
}

bool LibraryStore::reassignTrackFile(int64_t track_file_id,
                                     int64_t new_track_id,
                                     int64_t file_size,
                                     int64_t file_mtime,
                                     int64_t fp_verified_at,
                                     std::string* err) {
    std::lock_guard<std::mutex> lk(mtx_);
    clearErr(err);
    if (!db_) { setSqliteErr(nullptr, err, "reassignTrackFile"); return false; }

    ScopedTx tx(db_, err);
    if (!tx.ok()) return false;

    int64_t old_track_id = -1;
    {
        Stmt sel(db_, "SELECT track_id FROM track_files WHERE id = ?;");
        if (!sel.valid()) { setSqliteErr(db_, err, "reassignTrackFile", sel.lastError()); return false; }
        sel.bind(1, track_file_id);
        if (sel.stepRaw() != SQLITE_ROW) {
            if (sel.hasError()) setSqliteErr(db_, err, "reassignTrackFile", sel.lastError());
            else setErr(err, "reassignTrackFile: track_file id " + std::to_string(track_file_id) + " not found");
            return false;
        }
        old_track_id = sel.colInt64(0);
    }

    Stmt s(db_,
        "UPDATE track_files SET track_id = ?, present = 1, file_size = ?, "
        "file_mtime = ?, fp_verified_at = ? WHERE id = ?;");
    if (!s.valid()) { setSqliteErr(db_, err, "reassignTrackFile", s.lastError()); return false; }
    s.bind(1, new_track_id);
    s.bind(2, file_size);
    s.bind(3, file_mtime);
    if (fp_verified_at >= 0) s.bind(4, fp_verified_at);
    else                     s.bindNull(4);
    s.bind(5, track_file_id);
    if (!s.exec()) { setSqliteErr(db_, err, "reassignTrackFile", s.lastError()); return false; }
    if (!updateHasLocalFileForTrackLocked(old_track_id, err)) return false;
    if (new_track_id != old_track_id &&
        !updateHasLocalFileForTrackLocked(new_track_id, err)) return false;
    return tx.commit();
}

// ============================================================
// Track 关联
// ============================================================

bool LibraryStore::insertTrackArtist(int64_t track_id, int64_t artist_id,
                                     const std::string& role, int position,
                                     std::string* err) {
    std::lock_guard<std::mutex> lk(mtx_);
    clearErr(err);
    if (!db_) { setSqliteErr(nullptr, err, "insertTrackArtist"); return false; }

    ScopedTx tx(db_, err);
    if (!tx.ok()) return false;
    // ON CONFLICT 只忽略主键重复；外键不存在等错误正常报错返回 false
    Stmt s(db_,
        "INSERT INTO track_artists(track_id, artist_id, role, position) "
        "VALUES (?, ?, ?, ?) "
        "ON CONFLICT(track_id, artist_id, role) DO NOTHING;");
    if (!s.valid()) { setSqliteErr(db_, err, "insertTrackArtist", s.lastError()); return false; }
    s.bind(1, track_id);
    s.bind(2, artist_id);
    s.bind(3, role);
    s.bind(4, position);
    if (!s.exec()) { setSqliteErr(db_, err, "insertTrackArtist", s.lastError()); return false; }
    return tx.commit();
}

bool LibraryStore::insertTrackGenre(int64_t track_id, int64_t genre_id, int position,
                                    std::string* err) {
    std::lock_guard<std::mutex> lk(mtx_);
    clearErr(err);
    if (!db_) { setSqliteErr(nullptr, err, "insertTrackGenre"); return false; }

    ScopedTx tx(db_, err);
    if (!tx.ok()) return false;
    Stmt s(db_,
        "INSERT INTO track_genres(track_id, genre_id, position) "
        "VALUES (?, ?, ?) "
        "ON CONFLICT(track_id, genre_id) DO NOTHING;");
    if (!s.valid()) { setSqliteErr(db_, err, "insertTrackGenre", s.lastError()); return false; }
    s.bind(1, track_id);
    s.bind(2, genre_id);
    s.bind(3, position);
    if (!s.exec()) { setSqliteErr(db_, err, "insertTrackGenre", s.lastError()); return false; }
    return tx.commit();
}

// ============================================================
// 批量更新
// ============================================================

bool LibraryStore::markAllFilesAbsent(std::string* err) {
    std::lock_guard<std::mutex> lk(mtx_);
    clearErr(err);
    if (!db_) { setSqliteErr(nullptr, err, "markAllFilesAbsent"); return false; }

    ScopedTx tx(db_, err);
    if (!tx.ok()) return false;

    Stmt u1(db_, "UPDATE track_files SET present = 0;");
    if (!u1.valid() || !u1.exec()) {
        setSqliteErr(db_, err, "markAllFilesAbsent", u1.lastError());
        return false;
    }
    Stmt u2(db_, "UPDATE tracks SET has_local_file = 0 WHERE has_local_file != 0;");
    if (!u2.valid() || !u2.exec()) {
        setSqliteErr(db_, err, "markAllFilesAbsent", u2.lastError());
        return false;
    }
    return tx.commit();
}

bool LibraryStore::settleAbsentFiles(const std::vector<std::string>& enumerated_paths,
                                      std::string* err) {
    std::lock_guard<std::mutex> lk(mtx_);
    clearErr(err);
    if (!db_) { setSqliteErr(nullptr, err, "settleAbsentFiles"); return false; }
    // 注意：空 enumerated_paths 合法（本次完整扫描确实没找到任何文件），照常结算。
    // 防误伤的保证来自调用方：只有未取消且完整跑完的扫描才会调用本函数。

    ScopedTx tx(db_, err);
    if (!tx.ok()) return false;

    auto execRaw = [&](const char* sql, const char* label) {
        detail::Stmt s(db_, sql);
        if (!s.valid() || !s.exec()) {
            setSqliteErr(db_, err, label, s.lastError());
            return false;
        }
        return true;
    };

    if (!execRaw("CREATE TEMP TABLE IF NOT EXISTS temp_scan_seen(path TEXT PRIMARY KEY COLLATE " CORE_LIBRARY_PATH_COLLATE ") WITHOUT ROWID;", "settle create seen")) return false;
    if (!execRaw("DELETE FROM temp_scan_seen;", "settle clear seen")) return false;

    {
        detail::Stmt ins(db_, "INSERT OR IGNORE INTO temp_scan_seen(path) VALUES (?);");
        if (!ins.valid()) { setSqliteErr(db_, err, "settle ins prepare", ins.lastError()); return false; }
        for (const auto& p : enumerated_paths) {
            std::string np = normalizePath(p);
            if (np.empty()) continue;
            ins.reset();
            ins.bind(1, np);
            if (!ins.exec()) {
                setSqliteErr(db_, err, "settle ins step", ins.lastError());
                return false;
            }
        }
    }

    if (!execRaw("CREATE TEMP TABLE IF NOT EXISTS temp_scan_aff_tracks(track_id INTEGER PRIMARY KEY) WITHOUT ROWID;", "settle create aff")) return false;
    if (!execRaw("DELETE FROM temp_scan_aff_tracks;", "settle clear aff")) return false;

    if (!execRaw(
        "INSERT INTO temp_scan_aff_tracks SELECT DISTINCT track_id FROM track_files "
        "WHERE present <> 0 AND file_path NOT IN (SELECT path FROM temp_scan_seen);",
        "settle fill aff tracks")) return false;

    if (!execRaw(
        "UPDATE track_files SET present = 0 "
        "WHERE present <> 0 AND file_path NOT IN (SELECT path FROM temp_scan_seen);",
        "settle update absent files")) return false;

    if (!execRaw(
        "UPDATE tracks SET has_local_file = EXISTS("
        "  SELECT 1 FROM track_files WHERE track_id = tracks.id AND present = 1) "
        "WHERE id IN (SELECT track_id FROM temp_scan_aff_tracks);",
        "settle update has_local_file")) return false;

    if (!execRaw("DROP TABLE IF EXISTS temp_scan_seen;", "settle drop seen")) return false;
    if (!execRaw("DROP TABLE IF EXISTS temp_scan_aff_tracks;", "settle drop aff")) return false;

    return tx.commit();
}

bool LibraryStore::beginTransaction(std::string* err) {
    std::lock_guard<std::mutex> lk(mtx_);
    clearErr(err);
    if (!db_) { setSqliteErr(nullptr, err, "beginTransaction"); return false; }
    if (sqlite3_get_autocommit(db_) == 0) return true;  // 已在事务中，幂等
    detail::Stmt s(db_, "BEGIN IMMEDIATE;");
    if (!s.valid() || !s.exec()) { setSqliteErr(db_, err, "beginTransaction", s.lastError()); return false; }
    return true;
}

bool LibraryStore::commitTransaction(std::string* err) {
    std::lock_guard<std::mutex> lk(mtx_);
    clearErr(err);
    if (!db_) { setSqliteErr(nullptr, err, "commitTransaction"); return false; }
    if (sqlite3_get_autocommit(db_) != 0) return true;  // 无外层事务，无需提交
    detail::Stmt s(db_, "COMMIT;");
    if (!s.valid() || !s.exec()) { setSqliteErr(db_, err, "commitTransaction", s.lastError()); return false; }
    return true;
}

bool LibraryStore::rollbackTransaction(std::string* err) {
    std::lock_guard<std::mutex> lk(mtx_);
    clearErr(err);
    if (!db_) return false;
    if (sqlite3_get_autocommit(db_) != 0) return true;
    detail::Stmt s(db_, "ROLLBACK;");
    if (!s.valid() || !s.exec()) {
        setSqliteErr(db_, err, "rollbackTransaction", s.lastError());
        return false;
    }
    return true;
}

bool LibraryStore::recalcAllHasLocalFile(std::string* err) {
    std::lock_guard<std::mutex> lk(mtx_);
    clearErr(err);
    if (!db_) { setSqliteErr(nullptr, err, "recalcAllHasLocalFile"); return false; }

    Stmt s(db_,
        "UPDATE tracks SET has_local_file = EXISTS("
        "  SELECT 1 FROM track_files "
        "  WHERE track_files.track_id = tracks.id AND track_files.present = 1"
        ");");
    if (!s.valid()) { setSqliteErr(db_, err, "recalcAllHasLocalFile", s.lastError()); return false; }
    if (!s.exec()) { setSqliteErr(db_, err, "recalcAllHasLocalFile", s.lastError()); return false; }
    return true;
}

std::vector<LibraryStore::TrackSummary> LibraryStore::listAllTracks(std::string* err) {
    std::lock_guard<std::mutex> lk(mtx_);
    clearErr(err);
    std::vector<TrackSummary> out;
    if (!db_) { setSqliteErr(nullptr, err, "listAllTracks"); return out; }

    Stmt s(db_,
        "SELECT t.id, t.title, "
        "       COALESCE(a.name, ''), "
        "       COALESCE(al.title, ''), "
        "       t.duration_ms, t.has_local_file "
        "FROM tracks t "
        "LEFT JOIN artists a ON a.id = t.primary_artist_id "
        "LEFT JOIN albums al ON al.id = t.album_id "
        "ORDER BY t.title_sort;");
    if (!s.valid()) { setSqliteErr(db_, err, "listAllTracks", s.lastError()); return out; }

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
    if (s.hasError()) {
        out.clear();
        setSqliteErr(db_, err, "listAllTracks", s.lastError());
    }
    return out;
}

bool LibraryStore::upsertLibraryFolder(const std::string& path, bool checked,
                                       std::string* err) {
    std::lock_guard<std::mutex> lk(mtx_);
    clearErr(err);
    if (!db_) { setSqliteErr(nullptr, err, "upsertLibraryFolder"); return false; }

    const std::string norm = normalizePath(path);
    if (norm.empty()) {
        setErr(err, "upsertLibraryFolder: empty or invalid path");
        return false;
    }
    Stmt s(db_,
        "INSERT INTO library_folders(path, checked, added_at) "
        "VALUES (?, ?, ?) "
        "ON CONFLICT(path) DO UPDATE SET checked = excluded.checked;");
    if (!s.valid()) { setSqliteErr(db_, err, "upsertLibraryFolder", s.lastError()); return false; }
    s.bind(1, norm);
    s.bind(2, checked ? 1 : 0);
    s.bind(3, nowUnixMs());
    if (!s.exec()) { setSqliteErr(db_, err, "upsertLibraryFolder", s.lastError()); return false; }
    return true;
}

bool LibraryStore::removeLibraryFolder(const std::string& path, std::string* err) {
    std::lock_guard<std::mutex> lk(mtx_);
    clearErr(err);
    if (!db_) { setSqliteErr(nullptr, err, "removeLibraryFolder"); return false; }

    const std::string norm = normalizePath(path);
    if (norm.empty()) return true;
    Stmt s(db_, "DELETE FROM library_folders WHERE path = ?;");
    if (!s.valid()) { setSqliteErr(db_, err, "removeLibraryFolder", s.lastError()); return false; }
    s.bind(1, norm);
    if (!s.exec()) { setSqliteErr(db_, err, "removeLibraryFolder", s.lastError()); return false; }
    return true;
}

std::vector<LibraryFolderRow> LibraryStore::listLibraryFolders(std::string* err) {
    std::lock_guard<std::mutex> lk(mtx_);
    clearErr(err);
    std::vector<LibraryFolderRow> out;
    if (!db_) { setSqliteErr(nullptr, err, "listLibraryFolders"); return out; }

    Stmt s(db_,
        "SELECT path, checked, added_at FROM library_folders ORDER BY path;");
    if (!s.valid()) { setSqliteErr(db_, err, "listLibraryFolders", s.lastError()); return out; }

    while (s.step()) {
        LibraryFolderRow r;
        r.path = s.colText(0);
        r.checked = s.colInt(1);
        r.added_at = s.colInt64(2);
        out.push_back(std::move(r));
    }
    if (s.hasError()) {
        out.clear();
        setSqliteErr(db_, err, "listLibraryFolders", s.lastError());
    }
    return out;
}

} // namespace core::library
