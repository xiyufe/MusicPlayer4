#include "library_store.h"

#include <sqlite3.h>
#include <chrono>
#include <cstdio>
#include <mutex>
#include <random>
#include <string>

namespace core::library {

namespace {

std::string generateUuid() {
    static std::mutex m;
    static std::mt19937_64 rng{std::random_device{}()};
    std::lock_guard<std::mutex> lk(m);
    uint64_t hi = rng();
    uint64_t lo = rng();
    hi = (hi & 0xFFFFFFFFFFFF0FFFULL) | 0x0000000000004000ULL;
    lo = (lo & 0x3FFFFFFFFFFFFFFFULL) | 0x8000000000000000ULL;
    char buf[37];
    std::snprintf(buf, sizeof(buf),
        "%08x-%04x-%04x-%04x-%012llx",
        static_cast<unsigned>(hi >> 32),
        static_cast<unsigned>((hi >> 16) & 0xFFFF),
        static_cast<unsigned>(hi & 0xFFFF),
        static_cast<unsigned>(lo >> 48),
        static_cast<unsigned long long>(lo & 0xFFFFFFFFFFFFULL));
    return buf;
}

int64_t nowMs() {
    return static_cast<int64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count());
}

void colText(std::string* out, sqlite3_stmt* stmt, int col) {
    const unsigned char* p = sqlite3_column_text(stmt, col);
    if (p) {
        *out = std::string(reinterpret_cast<const char*>(p),
                           static_cast<size_t>(sqlite3_column_bytes(stmt, col)));
    } else {
        out->clear();
    }
}

} // namespace

// ============================================================
// Ratings
// ============================================================

int LibraryStore::getTrackRating(const std::string& work_key) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (!db_) return 0;
    if (work_key.empty()) return 0;

    sqlite3_stmt* stmt = nullptr;
    const char* sql = "SELECT rating FROM track_ratings WHERE work_key = ?;";
    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        std::fprintf(stderr, "getTrackRating prepare: %s\n", sqlite3_errmsg(db_));
        return 0;
    }
    sqlite3_bind_text(stmt, 1, work_key.c_str(), -1, SQLITE_TRANSIENT);
    int rating = 0;
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        rating = sqlite3_column_int(stmt, 0);
    }
    sqlite3_finalize(stmt);
    return rating;
}

void LibraryStore::setTrackRating(const std::string& work_key, int rating) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (!db_) return;
    if (work_key.empty()) return;
    if (rating < 0 || rating > 5) return;

    const int64_t now = nowMs();
    sqlite3_stmt* stmt = nullptr;
    const char* sql =
        "INSERT INTO track_ratings(work_key, rating, updated_at, updated_by) "
        "VALUES (?, ?, ?, 'local') "
        "ON CONFLICT(work_key) DO UPDATE SET "
        "  rating = excluded.rating, "
        "  updated_at = excluded.updated_at, "
        "  updated_by = excluded.updated_by;";
    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        std::fprintf(stderr, "setTrackRating prepare: %s\n", sqlite3_errmsg(db_));
        return;
    }
    sqlite3_bind_text(stmt, 1, work_key.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(stmt, 2, rating);
    sqlite3_bind_int64(stmt, 3, now);
    sqlite3_step(stmt);
    sqlite3_finalize(stmt);
}

// ============================================================
// Play history + stats
// ============================================================

void LibraryStore::recordPlay(int64_t track_id, int64_t played_ms) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (!db_) return;
    if (played_ms <= 0) return;

    std::string work_key, title, artist;
    int64_t duration_ms = 0;
    {
        sqlite3_stmt* stmt = nullptr;
        const char* sql =
            "SELECT COALESCE(t.work_key, ''), t.title, COALESCE(t.duration_ms, 0), "
            "       COALESCE(ar.name, '') "
            "FROM tracks t "
            "LEFT JOIN artists ar ON ar.id = t.primary_artist_id "
            "WHERE t.id = ?;";
        if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) {
            std::fprintf(stderr, "recordPlay prepare (tracks): %s\n", sqlite3_errmsg(db_));
            return;
        }
        sqlite3_bind_int64(stmt, 1, track_id);
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            colText(&work_key, stmt, 0);
            colText(&title, stmt, 1);
            duration_ms = sqlite3_column_int64(stmt, 2);
            colText(&artist, stmt, 3);
        } else {
            sqlite3_finalize(stmt);
            std::fprintf(stderr, "recordPlay: track %lld not found\n",
                         static_cast<long long>(track_id));
            return;
        }
        sqlite3_finalize(stmt);
    }

    if (work_key.empty()) {
        std::fprintf(stderr, "recordPlay: track %lld has no work_key, skipping\n",
                     static_cast<long long>(track_id));
        return;
    }

    const int counted = (duration_ms > 0 && played_ms * 2 >= duration_ms) ? 1 : 0;
    const int64_t now = nowMs();
    const std::string uid = generateUuid();

    sqlite3_exec(db_, "BEGIN IMMEDIATE;", nullptr, nullptr, nullptr);
    bool ok = true;

    // 1. INSERT play_history
    if (ok) {
        sqlite3_stmt* stmt = nullptr;
        const char* sql =
            "INSERT INTO play_history(uid, work_key, played_at, played_ms, "
            "  title_snapshot, artist_snapshot, device_id, counted, "
            "  updated_at, updated_by) "
            "VALUES (?, ?, ?, ?, ?, ?, 'local', ?, ?, 'local');";
        if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) {
            std::fprintf(stderr, "recordPlay prepare (history): %s\n", sqlite3_errmsg(db_));
            ok = false;
        } else {
            sqlite3_bind_text(stmt, 1, uid.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(stmt, 2, work_key.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_int64(stmt, 3, now);
            sqlite3_bind_int64(stmt, 4, played_ms);
            sqlite3_bind_text(stmt, 5, title.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(stmt, 6, artist.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_int(stmt, 7, counted);
            sqlite3_bind_int64(stmt, 8, now);
            int rc = sqlite3_step(stmt);
            sqlite3_finalize(stmt);
            if (rc != SQLITE_DONE) {
                std::fprintf(stderr, "recordPlay step (history): %s\n", sqlite3_errmsg(db_));
                ok = false;
            }
        }
    }

    // 2. UPSERT play_stats
    if (ok) {
        sqlite3_stmt* stmt = nullptr;
        const char* sql =
            "INSERT INTO play_stats(stats_key, device_id, "
            "  play_count, total_played_ms, last_played_at, "
            "  title_snapshot, artist_snapshot, updated_at, updated_by) "
            "VALUES (?, 'local', ?, ?, ?, ?, ?, ?, 'local') "
            "ON CONFLICT(stats_key, device_id) DO UPDATE SET "
            "  play_count = play_count + excluded.play_count, "
            "  total_played_ms = total_played_ms + excluded.total_played_ms, "
            "  last_played_at = excluded.last_played_at, "
            "  title_snapshot = excluded.title_snapshot, "
            "  artist_snapshot = excluded.artist_snapshot, "
            "  updated_at = excluded.updated_at, "
            "  updated_by = excluded.updated_by;";
        if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) {
            std::fprintf(stderr, "recordPlay prepare (stats): %s\n", sqlite3_errmsg(db_));
            ok = false;
        } else {
            sqlite3_bind_text(stmt, 1, work_key.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_int(stmt, 2, counted);
            sqlite3_bind_int64(stmt, 3, played_ms);
            sqlite3_bind_int64(stmt, 4, now);
            sqlite3_bind_text(stmt, 5, title.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(stmt, 6, artist.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_int64(stmt, 7, now);
            int rc = sqlite3_step(stmt);
            sqlite3_finalize(stmt);
            if (rc != SQLITE_DONE) {
                std::fprintf(stderr, "recordPlay step (stats): %s\n", sqlite3_errmsg(db_));
                ok = false;
            }
        }
    }

    if (ok) {
        sqlite3_exec(db_, "COMMIT;", nullptr, nullptr, nullptr);
    } else {
        sqlite3_exec(db_, "ROLLBACK;", nullptr, nullptr, nullptr);
    }
}

std::vector<PlayHistoryRow> LibraryStore::listPlayHistory(int limit, int offset) {
    std::lock_guard<std::mutex> lk(mtx_);
    std::vector<PlayHistoryRow> out;
    if (!db_) return out;
    if (limit <= 0) return out;

    const char* sql =
        "SELECT uid, COALESCE(work_key, ''), played_at, played_ms, "
        "       COALESCE(title_snapshot, ''), COALESCE(artist_snapshot, ''), "
        "       device_id, counted "
        "FROM play_history "
        "ORDER BY played_at DESC, uid DESC "
        "LIMIT ? OFFSET ?;";

    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        std::fprintf(stderr, "listPlayHistory prepare: %s\n", sqlite3_errmsg(db_));
        return out;
    }
    sqlite3_bind_int(stmt, 1, limit);
    sqlite3_bind_int(stmt, 2, offset);

    while (sqlite3_step(stmt) == SQLITE_ROW) {
        PlayHistoryRow r;
        colText(&r.uid, stmt, 0);
        colText(&r.work_key, stmt, 1);
        r.played_at = sqlite3_column_int64(stmt, 2);
        r.played_ms = sqlite3_column_int64(stmt, 3);
        colText(&r.title_snapshot, stmt, 4);
        colText(&r.artist_snapshot, stmt, 5);
        colText(&r.device_id, stmt, 6);
        r.counted = sqlite3_column_int(stmt, 7);
        out.push_back(std::move(r));
    }
    sqlite3_finalize(stmt);
    return out;
}

// ============================================================
// Stats queries
// ============================================================

std::vector<PlayStatsRow> LibraryStore::getTopPlayed(int limit) {
    std::lock_guard<std::mutex> lk(mtx_);
    std::vector<PlayStatsRow> out;
    if (!db_) return out;
    if (limit <= 0) return out;

    const char* sql =
        "SELECT stats_key, play_count, total_played_ms "
        "FROM v_stats "
        "WHERE play_count > 0 "
        "ORDER BY play_count DESC, stats_key "
        "LIMIT ?;";

    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        std::fprintf(stderr, "getTopPlayed prepare: %s\n", sqlite3_errmsg(db_));
        return out;
    }
    sqlite3_bind_int(stmt, 1, limit);

    while (sqlite3_step(stmt) == SQLITE_ROW) {
        PlayStatsRow r;
        colText(&r.stats_key, stmt, 0);
        r.play_count = sqlite3_column_int64(stmt, 1);
        r.total_played_ms = sqlite3_column_int64(stmt, 2);
        out.push_back(std::move(r));
    }
    sqlite3_finalize(stmt);
    return out;
}

PlayStatsSummary LibraryStore::getStatsSummary() {
    std::lock_guard<std::mutex> lk(mtx_);
    PlayStatsSummary out;
    if (!db_) return out;

    const char* sql =
        "SELECT COALESCE(SUM(play_count), 0), "
        "       COALESCE(SUM(total_played_ms), 0), "
        "       COUNT(*) "
        "FROM v_stats;";

    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        std::fprintf(stderr, "getStatsSummary prepare: %s\n", sqlite3_errmsg(db_));
        return out;
    }
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        out.total_plays = sqlite3_column_int64(stmt, 0);
        out.total_played_ms = sqlite3_column_int64(stmt, 1);
        out.total_tracks = sqlite3_column_int64(stmt, 2);
    }
    sqlite3_finalize(stmt);
    return out;
}

} // namespace core::library