#include "library_store.h"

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

std::vector<AlbumListItem> LibraryStore::listAlbums() {
    std::lock_guard<std::mutex> lk(mtx_);
    std::vector<AlbumListItem> out;
    if (!db_) return out;

    const char* sql =
        "SELECT a.id, a.title, COALESCE(ar.name, ''), COALESCE(a.year, 0), "
        "       (SELECT COUNT(*) FROM tracks t WHERE t.album_id = a.id) "
        "FROM albums a "
        "LEFT JOIN artists ar ON ar.id = a.album_artist_id "
        "ORDER BY a.sort_name, a.id;";

    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        std::fprintf(stderr, "listAlbums prepare failed: %s\n", sqlite3_errmsg(db_));
        return out;
    }

    while (sqlite3_step(stmt) == SQLITE_ROW) {
        AlbumListItem r;
        r.id = sqlite3_column_int64(stmt, 0);
        colText(&r.title, stmt, 1);
        colText(&r.artist_name, stmt, 2);
        r.year = sqlite3_column_int(stmt, 3);
        r.track_count = sqlite3_column_int(stmt, 4);
        out.push_back(std::move(r));
    }
    sqlite3_finalize(stmt);
    return out;
}

std::vector<ArtistListItem> LibraryStore::listArtists() {
    std::lock_guard<std::mutex> lk(mtx_);
    std::vector<ArtistListItem> out;
    if (!db_) return out;

    const char* sql =
        "SELECT ar.id, ar.name, "
        "  (SELECT COUNT(DISTINCT ta.track_id) FROM track_artists ta "
        "   WHERE ta.artist_id = ar.id), "
        "  (SELECT COUNT(*) FROM albums al WHERE al.album_artist_id = ar.id) "
        "FROM artists ar "
        "ORDER BY ar.sort_name, ar.id;";

    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        std::fprintf(stderr, "listArtists prepare failed: %s\n", sqlite3_errmsg(db_));
        return out;
    }

    while (sqlite3_step(stmt) == SQLITE_ROW) {
        ArtistListItem r;
        r.id = sqlite3_column_int64(stmt, 0);
        colText(&r.name, stmt, 1);
        r.track_count = sqlite3_column_int(stmt, 2);
        r.album_count = sqlite3_column_int(stmt, 3);
        out.push_back(std::move(r));
    }
    sqlite3_finalize(stmt);
    return out;
}

std::vector<TrackRow> LibraryStore::listTracksByAlbum(int64_t album_id) {
    std::lock_guard<std::mutex> lk(mtx_);
    std::vector<TrackRow> out;
    if (!db_) return out;

    std::string sql = std::string("SELECT ") + kTrackSelectCols +
        " FROM tracks t "
        "LEFT JOIN artists ar ON ar.id = t.primary_artist_id "
        "LEFT JOIN albums al ON al.id = t.album_id "
        "WHERE t.album_id = ? "
        "ORDER BY COALESCE(t.disc_no, 0), COALESCE(t.track_no, 0), t.id;";

    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
        std::fprintf(stderr, "listTracksByAlbum prepare failed: %s\n", sqlite3_errmsg(db_));
        return out;
    }
    sqlite3_bind_int64(stmt, 1, album_id);

    while (sqlite3_step(stmt) == SQLITE_ROW) {
        out.push_back(readTrackRow(stmt));
    }
    sqlite3_finalize(stmt);
    return out;
}

std::vector<TrackRow> LibraryStore::listTracksByArtist(int64_t artist_id) {
    std::lock_guard<std::mutex> lk(mtx_);
    std::vector<TrackRow> out;
    if (!db_) return out;

    std::string sql = std::string("SELECT ") + kTrackSelectCols +
        " FROM tracks t "
        "LEFT JOIN artists ar ON ar.id = t.primary_artist_id "
        "LEFT JOIN albums al ON al.id = t.album_id "
        "WHERE t.id IN ("
        "  SELECT track_id FROM track_artists "
        "  WHERE artist_id = ?"
        ") "
        "ORDER BY t.title_sort, t.id;";

    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
        std::fprintf(stderr, "listTracksByArtist prepare failed: %s\n", sqlite3_errmsg(db_));
        return out;
    }
    sqlite3_bind_int64(stmt, 1, artist_id);

    while (sqlite3_step(stmt) == SQLITE_ROW) {
        out.push_back(readTrackRow(stmt));
    }
    sqlite3_finalize(stmt);
    return out;
}

std::vector<TrackRow> LibraryStore::searchTracks(const std::string& keyword, int limit) {
    std::lock_guard<std::mutex> lk(mtx_);
    std::vector<TrackRow> out;
    if (!db_) return out;

    // 空关键词直接返回空
    if (keyword.empty()) return out;

    const std::string kw = "%" + toLowerAsciiCopy(keyword) + "%";

    std::string sql = std::string("SELECT ") + kTrackSelectCols +
        " FROM tracks t "
        "LEFT JOIN artists ar ON ar.id = t.primary_artist_id "
        "LEFT JOIN albums al ON al.id = t.album_id "
        "WHERE t.title_search  LIKE ?1 "
        "   OR t.artist_search LIKE ?1 "
        "   OR t.album_search  LIKE ?1 "
        "ORDER BY t.title_sort, t.id";

    if (limit > 0) {
        sql += " LIMIT ?2";
    }
    sql += ";";

    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
        std::fprintf(stderr, "searchTracks prepare failed: %s\n", sqlite3_errmsg(db_));
        return out;
    }
    sqlite3_bind_text(stmt, 1, kw.c_str(), static_cast<int>(kw.size()), SQLITE_TRANSIENT);
    if (limit > 0) {
        sqlite3_bind_int(stmt, 2, limit);
    }

    while (sqlite3_step(stmt) == SQLITE_ROW) {
        out.push_back(readTrackRow(stmt));
    }
    sqlite3_finalize(stmt);
    return out;
}

std::optional<TrackRow> LibraryStore::getTrackById(int64_t track_id) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (!db_) return std::nullopt;

    std::string sql = std::string("SELECT ") + kTrackSelectCols +
        " FROM tracks t "
        "LEFT JOIN artists ar ON ar.id = t.primary_artist_id "
        "LEFT JOIN albums al ON al.id = t.album_id "
        "WHERE t.id = ?;";

    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
        std::fprintf(stderr, "getTrackById prepare failed: %s\n", sqlite3_errmsg(db_));
        return std::nullopt;
    }
    sqlite3_bind_int64(stmt, 1, track_id);

    std::optional<TrackRow> result;
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        result = readTrackRow(stmt);
    }
    sqlite3_finalize(stmt);
    return result;
}

} // namespace core::library