#include "library_store.h"
#include "store_util.h"
#include "smart_playlist.h"

#include <sqlite3.h>
#include <cstdio>
#include <string>
#include <vector>

namespace core::library {

namespace {

// 把 SELECT 第 col 列读成 std::string（NULL → 空串），写入 *out
void colText(std::string* out, sqlite3_stmt* stmt, int col) {
    const unsigned char* p = sqlite3_column_text(stmt, col);
    if (p) {
        *out = std::string(reinterpret_cast<const char*>(p),
                           static_cast<size_t>(sqlite3_column_bytes(stmt, col)));
    } else {
        out->clear();
    }
}

// 4 个返回 TrackRow 的查询共用同一段 SELECT 列表（列顺序必须一致）
constexpr const char* kTrackSelectCols =
    "t.id, t.title, COALESCE(ar.name, ''), "
    "COALESCE(t.album_id, -1), COALESCE(al.title, ''), "
    "COALESCE(t.track_no, 0), COALESCE(t.disc_no, 0), "
    "t.duration_ms, COALESCE(t.year, 0), COALESCE(t.genre, ''), "
    "COALESCE(t.codec, ''), COALESCE(t.sample_rate, 0), "
    "COALESCE(t.channels, 0), COALESCE(t.bitrate, 0), "
    "t.has_local_file, "
    "COALESCE((SELECT tf.file_path FROM track_files tf "
    "          WHERE tf.track_id = t.id AND tf.present = 1 "
    "          ORDER BY tf.file_path LIMIT 1), ''), "
    "COALESCE(t.work_key, '')";

TrackRow readTrackRow(sqlite3_stmt* stmt) {
    TrackRow r;
    r.id = sqlite3_column_int64(stmt, 0);
    colText(&r.title, stmt, 1);
    colText(&r.artist_name, stmt, 2);
    r.album_id = sqlite3_column_int64(stmt, 3);
    colText(&r.album_title, stmt, 4);
    r.track_no = sqlite3_column_int(stmt, 5);
    r.disc_no = sqlite3_column_int(stmt, 6);
    r.duration_ms = sqlite3_column_int64(stmt, 7);
    r.year = sqlite3_column_int(stmt, 8);
    colText(&r.genre, stmt, 9);
    colText(&r.codec, stmt, 10);
    r.sample_rate = sqlite3_column_int(stmt, 11);
    r.channels = sqlite3_column_int(stmt, 12);
    r.bitrate = sqlite3_column_int(stmt, 13);
    r.has_local_file = sqlite3_column_int(stmt, 14);
    colText(&r.file_path, stmt, 15);
    colText(&r.work_key, stmt, 16);
    return r;
}

std::string toLowerAsciiCopy(std::string s) {
    for (auto& c : s) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return s;
}

} // namespace

std::vector<AlbumListItem> LibraryStore::listAlbums(std::string* err) {
    std::lock_guard<std::mutex> lk(mtx_);
    detail::clearErr(err);
    std::vector<AlbumListItem> out;
    if (!db_) { detail::setSqliteErr(nullptr, err, "listAlbums"); return out; }

    detail::Stmt s(db_,
        "SELECT a.id, a.title, COALESCE(ar.name, ''), COALESCE(a.year, 0), "
        "       (SELECT COUNT(*) FROM tracks t WHERE t.album_id = a.id) "
        "FROM albums a "
        "LEFT JOIN artists ar ON ar.id = a.album_artist_id "
        "ORDER BY a.sort_name, a.id;");
    if (!s.valid()) { detail::setSqliteErr(db_, err, "listAlbums", s.lastError()); return out; }

    while (s.step()) {
        AlbumListItem r;
        r.id = s.colInt64(0);
        r.title = s.colText(1);
        r.artist_name = s.colText(2);
        r.year = s.colInt(3);
        r.track_count = s.colInt(4);
        out.push_back(std::move(r));
    }
    if (s.hasError()) {
        out.clear();
        detail::setSqliteErr(db_, err, "listAlbums", s.lastError());
    }
    return out;
}

std::vector<ArtistListItem> LibraryStore::listArtists(std::string* err) {
    std::lock_guard<std::mutex> lk(mtx_);
    detail::clearErr(err);
    std::vector<ArtistListItem> out;
    if (!db_) { detail::setSqliteErr(nullptr, err, "listArtists"); return out; }

    detail::Stmt s(db_,
        "SELECT ar.id, ar.name, "
        "  (SELECT COUNT(DISTINCT ta.track_id) FROM track_artists ta "
        "   WHERE ta.artist_id = ar.id), "
        "  (SELECT COUNT(*) FROM albums al WHERE al.album_artist_id = ar.id) "
        "FROM artists ar "
        "ORDER BY ar.sort_name, ar.id;");
    if (!s.valid()) { detail::setSqliteErr(db_, err, "listArtists", s.lastError()); return out; }

    while (s.step()) {
        ArtistListItem r;
        r.id = s.colInt64(0);
        r.name = s.colText(1);
        r.track_count = s.colInt(2);
        r.album_count = s.colInt(3);
        out.push_back(std::move(r));
    }
    if (s.hasError()) {
        out.clear();
        detail::setSqliteErr(db_, err, "listArtists", s.lastError());
    }
    return out;
}

std::vector<TrackRow> LibraryStore::listTracksByAlbum(int64_t album_id, std::string* err) {
    std::lock_guard<std::mutex> lk(mtx_);
    detail::clearErr(err);
    std::vector<TrackRow> out;
    if (!db_) { detail::setSqliteErr(nullptr, err, "listTracksByAlbum"); return out; }

    std::string sql = std::string("SELECT ") + kTrackSelectCols +
        " FROM tracks t "
        "LEFT JOIN artists ar ON ar.id = t.primary_artist_id "
        "LEFT JOIN albums al ON al.id = t.album_id "
        "WHERE t.album_id = ? "
        "ORDER BY COALESCE(t.disc_no, 0), COALESCE(t.track_no, 0), t.id;";

    detail::Stmt s(db_, sql.c_str());
    if (!s.valid()) { detail::setSqliteErr(db_, err, "listTracksByAlbum", s.lastError()); return out; }
    s.bind(1, album_id);
    while (s.step()) out.push_back(readTrackRow(s.stmtHandle()));
    if (s.hasError()) {
        out.clear();
        detail::setSqliteErr(db_, err, "listTracksByAlbum", s.lastError());
    }
    return out;
}

std::vector<TrackRow> LibraryStore::listTracksByArtist(int64_t artist_id, std::string* err) {
    std::lock_guard<std::mutex> lk(mtx_);
    detail::clearErr(err);
    std::vector<TrackRow> out;
    if (!db_) { detail::setSqliteErr(nullptr, err, "listTracksByArtist"); return out; }

    std::string sql = std::string("SELECT ") + kTrackSelectCols +
        " FROM tracks t "
        "LEFT JOIN artists ar ON ar.id = t.primary_artist_id "
        "LEFT JOIN albums al ON al.id = t.album_id "
        "WHERE t.id IN ("
        "  SELECT track_id FROM track_artists "
        "  WHERE artist_id = ?"
        ") "
        "ORDER BY t.title_sort, t.id;";

    detail::Stmt s(db_, sql.c_str());
    if (!s.valid()) { detail::setSqliteErr(db_, err, "listTracksByArtist", s.lastError()); return out; }
    s.bind(1, artist_id);
    while (s.step()) out.push_back(readTrackRow(s.stmtHandle()));
    if (s.hasError()) {
        out.clear();
        detail::setSqliteErr(db_, err, "listTracksByArtist", s.lastError());
    }
    return out;
}

std::vector<TrackRow> LibraryStore::searchTracks(const std::string& keyword, int limit,
                                                 std::string* err) {
    std::lock_guard<std::mutex> lk(mtx_);
    detail::clearErr(err);
    std::vector<TrackRow> out;
    if (!db_) { detail::setSqliteErr(nullptr, err, "searchTracks"); return out; }
    if (keyword.empty()) return out;

    // 转义 LIKE 通配符与转义符本身，避免用户输入 "100%" / "a_b" 变成模糊通配匹配
    std::string esc;
    esc.reserve(keyword.size() + 8);
    for (char c : keyword) {
        if (c == '\\' || c == '%' || c == '_') esc.push_back('\\');
        esc.push_back(c);
    }
    const std::string kw = "%" + toLowerAsciiCopy(esc) + "%";
    std::string sql = std::string("SELECT ") + kTrackSelectCols +
        " FROM tracks t "
        "LEFT JOIN artists ar ON ar.id = t.primary_artist_id "
        "LEFT JOIN albums al ON al.id = t.album_id "
        "WHERE t.title_search  LIKE ?1 ESCAPE '\\' "
        "   OR t.artist_search LIKE ?1 ESCAPE '\\' "
        "   OR t.album_search  LIKE ?1 ESCAPE '\\' "
        "ORDER BY t.title_sort, t.id";
    if (limit > 0) sql += " LIMIT ?2";
    sql += ";";

    detail::Stmt s(db_, sql.c_str());
    if (!s.valid()) { detail::setSqliteErr(db_, err, "searchTracks", s.lastError()); return out; }
    s.bind(1, kw);
    if (limit > 0) s.bind(2, limit);
    while (s.step()) out.push_back(readTrackRow(s.stmtHandle()));
    if (s.hasError()) {
        out.clear();
        detail::setSqliteErr(db_, err, "searchTracks", s.lastError());
    }
    return out;
}

std::optional<TrackRow> LibraryStore::getTrackById(int64_t track_id, std::string* err) {
    std::lock_guard<std::mutex> lk(mtx_);
    detail::clearErr(err);
    if (!db_) { detail::setSqliteErr(nullptr, err, "getTrackById"); return std::nullopt; }

    std::string sql = std::string("SELECT ") + kTrackSelectCols +
        " FROM tracks t "
        "LEFT JOIN artists ar ON ar.id = t.primary_artist_id "
        "LEFT JOIN albums al ON al.id = t.album_id "
        "WHERE t.id = ?;";

    detail::Stmt s(db_, sql.c_str());
    if (!s.valid()) { detail::setSqliteErr(db_, err, "getTrackById", s.lastError()); return std::nullopt; }
    s.bind(1, track_id);
    std::optional<TrackRow> result;
    int rc = s.stepRaw();
    if (rc == SQLITE_ROW) result = readTrackRow(s.stmtHandle());
    else if (s.hasError()) detail::setSqliteErr(db_, err, "getTrackById", s.lastError());
    return result;
}

namespace {

std::vector<TrackRow> runSmartSql(sqlite3* db, const CompiledSmartQuery& cq,
                                  int limit, int offset, std::string* err) {
    std::string sql = std::string("SELECT ") + kTrackSelectCols +
        " FROM tracks t "
        "LEFT JOIN artists ar ON ar.id = t.primary_artist_id "
        "LEFT JOIN albums al ON al.id = t.album_id ";
    if (cq.needsStatsJoin)  sql += "LEFT JOIN v_stats s ON s.stats_key = t.work_key ";
    if (cq.needsRatingJoin) sql += "LEFT JOIN track_ratings tr ON tr.work_key = t.work_key ";
    sql += "WHERE " + cq.whereSql + " ORDER BY t.title_sort, t.id";
    if (limit >= 0) sql += " LIMIT ? OFFSET ?";

    std::vector<TrackRow> out;
    detail::Stmt s(db, sql.c_str());
    if (!s.valid()) { detail::setSqliteErr(db, err, "querySmartTracks prepare", s.lastError()); return out; }
    int idx = 1;
    for (const auto& p : cq.params) {
        if (p.is_text) s.bind(idx, p.s);
        else s.bind(idx, p.i);
        ++idx;
    }
    if (limit >= 0) {
        s.bind(idx++, static_cast<int64_t>(limit));
        s.bind(idx++, static_cast<int64_t>(offset > 0 ? offset : 0));
    }
    while (s.step()) out.push_back(readTrackRow(s.stmtHandle()));
    if (s.hasError()) {
        out.clear();
        detail::setSqliteErr(db, err, "querySmartTracks step", s.lastError());
    }
    return out;
}

} // namespace

std::vector<TrackRow> LibraryStore::querySmartTracks(const std::string& smart_query_json,
                                                     int limit, int offset, std::string* err) {
    std::lock_guard<std::mutex> lk(mtx_);
    detail::clearErr(err);
    if (!db_) { detail::setSqliteErr(nullptr, err, "querySmartTracks"); return {}; }

    CompiledSmartQuery cq;
    std::string cErr;
    if (!compileSmartQuery(smart_query_json, cq, &cErr)) {
        detail::setErr(err, "querySmartTracks: " + cErr);
        return {};
    }
    return runSmartSql(db_, cq, limit, offset, err);
}

std::vector<TrackRow> LibraryStore::querySmartPlaylist(int64_t playlist_id,
                                                       int limit, int offset, std::string* err) {
    detail::clearErr(err);
    if (!db_) { detail::setSqliteErr(nullptr, err, "querySmartPlaylist"); return {}; }

    // 先短锁读 smart_query，再交给 querySmartTracks（它内部自行加锁，避免非递归互斥量重入死锁）
    std::string smartJson;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        detail::Stmt q(db_, "SELECT kind, COALESCE(smart_query, '') FROM playlists WHERE id = ? AND deleted_at IS NULL;");
        if (!q.valid()) { detail::setSqliteErr(db_, err, "querySmartPlaylist lookup", q.lastError()); return {}; }
        q.bind(1, playlist_id);
        if (!q.step()) {
            if (q.hasError()) detail::setSqliteErr(db_, err, "querySmartPlaylist step", q.lastError());
            else detail::setErr(err, "querySmartPlaylist: playlist not found or deleted");
            return {};
        }
        if (q.colText(0) != "smart") {
            detail::setErr(err, "querySmartPlaylist: playlist kind is not 'smart'");
            return {};
        }
        smartJson = q.colText(1);
    }
    return querySmartTracks(smartJson, limit, offset, err);
}

} // namespace core::library
