#include "library_store.h"

#include <sqlite3.h>
#include <chrono>
#include <cstdio>
#include <mutex>
#include <random>
#include <string>

namespace core::library {

namespace {

constexpr int64_t kOrderKeyStep = 65536;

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

int64_t LibraryStore::addToQueue(int64_t track_id, const std::string& origin) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (!db_) return -1;

    // 算新的 order_key
    int64_t last_order_key = 0;
    {
        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(db_,
                "SELECT COALESCE(MAX(order_key), 0) FROM play_queue;",
                -1, &stmt, nullptr) == SQLITE_OK) {
            if (sqlite3_step(stmt) == SQLITE_ROW) {
                last_order_key = sqlite3_column_int64(stmt, 0);
            }
            sqlite3_finalize(stmt);
        }
    }
    const int64_t new_order_key = last_order_key + kOrderKeyStep;

    const std::string uid = generateUuid();
    const int64_t now = nowMs();

    sqlite3_stmt* stmt = nullptr;
    const char* sql =
        "INSERT INTO play_queue(uid, order_key, track_id, origin, added_at) "
        "VALUES (?, ?, ?, ?, ?);";
    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        std::fprintf(stderr, "addToQueue prepare: %s\n", sqlite3_errmsg(db_));
        return -1;
    }
    sqlite3_bind_text(stmt, 1, uid.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 2, new_order_key);
    sqlite3_bind_int64(stmt, 3, track_id);
    sqlite3_bind_text(stmt, 4, origin.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 5, now);

    int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    if (rc == SQLITE_CONSTRAINT) {
        std::fprintf(stderr,
            "addToQueue: constraint failed (track=%lld, origin=%s): %s\n",
            static_cast<long long>(track_id), origin.c_str(),
            sqlite3_errmsg(db_));
        return -1;
    }
    if (rc != SQLITE_DONE) {
        std::fprintf(stderr, "addToQueue step: %s\n", sqlite3_errmsg(db_));
        return -1;
    }
    return sqlite3_last_insert_rowid(db_);
}

std::vector<PlayQueueItem> LibraryStore::getQueueItems() {
    std::lock_guard<std::mutex> lk(mtx_);
    std::vector<PlayQueueItem> out;
    if (!db_) return out;

    const char* sql =
        "SELECT q.id, q.uid, q.order_key, COALESCE(q.track_id, -1), "
        "  q.origin, q.added_at, "
        "  COALESCE(t.title, ''), COALESCE(ar.name, ''), "
        "  COALESCE(al.title, ''), COALESCE(t.duration_ms, 0), "
        "  COALESCE(t.has_local_file, 0), "
        "  COALESCE((SELECT tf.file_path FROM track_files tf "
        "            WHERE tf.track_id = q.track_id AND tf.present = 1 "
        "            ORDER BY tf.file_path LIMIT 1), '') "
        "FROM play_queue q "
        "LEFT JOIN tracks t ON t.id = q.track_id "
        "LEFT JOIN artists ar ON ar.id = t.primary_artist_id "
        "LEFT JOIN albums al ON al.id = t.album_id "
        "ORDER BY q.order_key;";

    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        std::fprintf(stderr, "getQueueItems prepare: %s\n", sqlite3_errmsg(db_));
        return out;
    }

    while (sqlite3_step(stmt) == SQLITE_ROW) {
        PlayQueueItem r;
        r.id = sqlite3_column_int64(stmt, 0);
        colText(&r.uid, stmt, 1);
        r.order_key = sqlite3_column_int64(stmt, 2);
        r.track_id = sqlite3_column_int64(stmt, 3);
        colText(&r.origin, stmt, 4);
        r.added_at = sqlite3_column_int64(stmt, 5);
        colText(&r.title, stmt, 6);
        colText(&r.artist_name, stmt, 7);
        colText(&r.album_title, stmt, 8);
        r.duration_ms = sqlite3_column_int64(stmt, 9);
        r.has_local_file = sqlite3_column_int(stmt, 10);
        colText(&r.file_path, stmt, 11);
        out.push_back(std::move(r));
    }
    sqlite3_finalize(stmt);
    return out;
}

void LibraryStore::removeFromQueue(const std::string& entry_uid) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (!db_) return;
    if (entry_uid.empty()) return;

    sqlite3_exec(db_, "BEGIN IMMEDIATE;", nullptr, nullptr, nullptr);
    bool ok = true;

    {
        sqlite3_stmt* stmt = nullptr;
        const char* sql = "DELETE FROM play_queue WHERE uid = ?;";
        if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) {
            std::fprintf(stderr, "removeFromQueue prepare (queue): %s\n",
                         sqlite3_errmsg(db_));
            ok = false;
        } else {
            sqlite3_bind_text(stmt, 1, entry_uid.c_str(), -1, SQLITE_TRANSIENT);
            int rc = sqlite3_step(stmt);
            sqlite3_finalize(stmt);
            if (rc != SQLITE_DONE) {
                std::fprintf(stderr, "removeFromQueue step (queue): %s\n",
                             sqlite3_errmsg(db_));
                ok = false;
            }
        }
    }
    if (ok) {
        sqlite3_stmt* stmt = nullptr;
        const char* sql =
            "DELETE FROM play_queue_meta WHERE key = 'current' AND value = ?;";
        if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) {
            std::fprintf(stderr, "removeFromQueue prepare (meta): %s\n",
                         sqlite3_errmsg(db_));
            ok = false;
        } else {
            sqlite3_bind_text(stmt, 1, entry_uid.c_str(), -1, SQLITE_TRANSIENT);
            int rc = sqlite3_step(stmt);
            sqlite3_finalize(stmt);
            if (rc != SQLITE_DONE) {
                std::fprintf(stderr, "removeFromQueue step (meta): %s\n",
                             sqlite3_errmsg(db_));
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

void LibraryStore::clearQueue() {
    std::lock_guard<std::mutex> lk(mtx_);
    if (!db_) return;

    sqlite3_exec(db_, "BEGIN IMMEDIATE;", nullptr, nullptr, nullptr);
    bool ok = true;

    if (ok) {
        char* err = nullptr;
        if (sqlite3_exec(db_, "DELETE FROM play_queue;", nullptr, nullptr, &err) != SQLITE_OK) {
            std::fprintf(stderr, "clearQueue exec (queue): %s\n", err ? err : "(null)");
            sqlite3_free(err);
            ok = false;
        }
    }
    if (ok) {
        char* err = nullptr;
        if (sqlite3_exec(db_,
                "DELETE FROM play_queue_meta WHERE key = 'current';",
                nullptr, nullptr, &err) != SQLITE_OK) {
            std::fprintf(stderr, "clearQueue exec (meta): %s\n", err ? err : "(null)");
            sqlite3_free(err);
            ok = false;
        }
    }

    if (ok) {
        sqlite3_exec(db_, "COMMIT;", nullptr, nullptr, nullptr);
    } else {
        sqlite3_exec(db_, "ROLLBACK;", nullptr, nullptr, nullptr);
    }
}

void LibraryStore::setQueueCurrent(const std::string& entry_uid, int64_t position_ms) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (!db_) return;

    if (entry_uid.empty()) {
        clearQueueCurrent();
        return;
    }

    sqlite3_stmt* stmt = nullptr;
    const char* sql =
        "INSERT OR REPLACE INTO play_queue_meta(key, value, position_ms) "
        "VALUES ('current', ?, ?);";
    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        std::fprintf(stderr, "setQueueCurrent prepare: %s\n", sqlite3_errmsg(db_));
        return;
    }
    sqlite3_bind_text(stmt, 1, entry_uid.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 2, position_ms);
    sqlite3_step(stmt);
    sqlite3_finalize(stmt);
}

void LibraryStore::clearQueueCurrent() {
    std::lock_guard<std::mutex> lk(mtx_);
    if (!db_) return;

    sqlite3_exec(db_,
        "DELETE FROM play_queue_meta WHERE key = 'current';",
        nullptr, nullptr, nullptr);
}

PlayQueueCurrent LibraryStore::getQueueCurrent() {
    std::lock_guard<std::mutex> lk(mtx_);
    PlayQueueCurrent out;
    if (!db_) return out;

    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db_,
            "SELECT value, position_ms FROM play_queue_meta WHERE key = 'current';",
            -1, &stmt, nullptr) == SQLITE_OK) {
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            colText(&out.uid, stmt, 0);
            out.position_ms = sqlite3_column_int64(stmt, 1);
        }
        sqlite3_finalize(stmt);
    }
    return out;
}

} // namespace core::library