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
    // UUID v4 格式：版本 4 + 变体位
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

struct PendingPlaylistItem {
    int64_t id = 0;
    std::string ref_fp;
};

// 核心 resolve 逻辑：pending 里每条都用 ref_fp 查 tracks，命中就 UPDATE track_id。
// 调用方必须已在 mtx_ 锁内。
ReconcileStats resolvePendingItems(sqlite3* db,
                                   const std::vector<PendingPlaylistItem>& pending) {
    ReconcileStats stats;
    stats.scanned = static_cast<int>(pending.size());
    if (pending.empty()) return stats;

    sqlite3_exec(db, "BEGIN IMMEDIATE;", nullptr, nullptr, nullptr);

    for (const auto& p : pending) {
        int64_t track_id = -1;
        {
            sqlite3_stmt* stmt = nullptr;
            const char* sql = "SELECT id FROM tracks WHERE fingerprint = ?;";
            if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) == SQLITE_OK) {
                sqlite3_bind_text(stmt, 1, p.ref_fp.c_str(), -1, SQLITE_TRANSIENT);
                if (sqlite3_step(stmt) == SQLITE_ROW) {
                    track_id = sqlite3_column_int64(stmt, 0);
                }
                sqlite3_finalize(stmt);
            }
        }
        if (track_id < 0) {
            ++stats.unresolved;
            continue;
        }
        {
            sqlite3_stmt* stmt = nullptr;
            const char* sql =
                "UPDATE playlist_items SET track_id = ? WHERE id = ?;";
            if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) == SQLITE_OK) {
                sqlite3_bind_int64(stmt, 1, track_id);
                sqlite3_bind_int64(stmt, 2, p.id);
                sqlite3_step(stmt);
                sqlite3_finalize(stmt);
            }
        }
        ++stats.resolved;
    }

    sqlite3_exec(db, "COMMIT;", nullptr, nullptr, nullptr);
    return stats;
}

} // namespace

int64_t LibraryStore::createPlaylist(const std::string& name,
                                     const std::string& description) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (!db_) return -1;
    if (name.empty()) return -1;

    const std::string uid = generateUuid();
    const int64_t now = nowMs();

    sqlite3_stmt* stmt = nullptr;
    const char* sql =
        "INSERT INTO playlists(uid, name, description, kind, "
        "  created_at, updated_at, updated_by) "
        "VALUES (?, ?, ?, 'manual', ?, ?, 'local');";
    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        std::fprintf(stderr, "createPlaylist prepare: %s\n", sqlite3_errmsg(db_));
        return -1;
    }
    sqlite3_bind_text(stmt, 1, uid.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, name.c_str(), -1, SQLITE_TRANSIENT);
    if (description.empty()) sqlite3_bind_null(stmt, 3);
    else sqlite3_bind_text(stmt, 3, description.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 4, now);
    sqlite3_bind_int64(stmt, 5, now);

    int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    if (rc != SQLITE_DONE) {
        std::fprintf(stderr, "createPlaylist step: %s\n", sqlite3_errmsg(db_));
        return -1;
    }
    return sqlite3_last_insert_rowid(db_);
}

void LibraryStore::deletePlaylist(int64_t playlist_id) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (!db_) return;

    const int64_t now = nowMs();

    sqlite3_exec(db_, "BEGIN IMMEDIATE;", nullptr, nullptr, nullptr);
    bool ok = true;

    {
        sqlite3_stmt* stmt = nullptr;
        const char* sql =
            "UPDATE playlists SET deleted_at = ?, updated_at = ?, "
            "  updated_by = 'local' "
            "WHERE id = ? AND deleted_at IS NULL;";
        if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) {
            std::fprintf(stderr, "deletePlaylist prepare (playlists): %s\n",
                         sqlite3_errmsg(db_));
            ok = false;
        } else {
            sqlite3_bind_int64(stmt, 1, now);
            sqlite3_bind_int64(stmt, 2, now);
            sqlite3_bind_int64(stmt, 3, playlist_id);
            int rc = sqlite3_step(stmt);
            sqlite3_finalize(stmt);
            if (rc != SQLITE_DONE) {
                std::fprintf(stderr, "deletePlaylist step (playlists): %s\n",
                             sqlite3_errmsg(db_));
                ok = false;
            }
        }
    }
    if (ok) {
        sqlite3_stmt* stmt = nullptr;
        const char* sql =
            "UPDATE playlist_items SET deleted_at = ?, updated_at = ?, "
            "  updated_by = 'local' "
            "WHERE playlist_id = ? AND deleted_at IS NULL;";
        if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) {
            std::fprintf(stderr, "deletePlaylist prepare (items): %s\n",
                         sqlite3_errmsg(db_));
            ok = false;
        } else {
            sqlite3_bind_int64(stmt, 1, now);
            sqlite3_bind_int64(stmt, 2, now);
            sqlite3_bind_int64(stmt, 3, playlist_id);
            int rc = sqlite3_step(stmt);
            sqlite3_finalize(stmt);
            if (rc != SQLITE_DONE) {
                std::fprintf(stderr, "deletePlaylist step (items): %s\n",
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

void LibraryStore::renamePlaylist(int64_t playlist_id, const std::string& new_name) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (!db_) return;
    if (new_name.empty()) return;

    const int64_t now = nowMs();
    sqlite3_stmt* stmt = nullptr;
    const char* sql =
        "UPDATE playlists SET name = ?, updated_at = ?, updated_by = 'local' "
        "WHERE id = ? AND deleted_at IS NULL;";
    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        std::fprintf(stderr, "renamePlaylist prepare: %s\n", sqlite3_errmsg(db_));
        return;
    }
    sqlite3_bind_text(stmt, 1, new_name.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 2, now);
    sqlite3_bind_int64(stmt, 3, playlist_id);
    sqlite3_step(stmt);
    sqlite3_finalize(stmt);
}

std::vector<PlaylistInfo> LibraryStore::listPlaylists() {
    std::lock_guard<std::mutex> lk(mtx_);
    std::vector<PlaylistInfo> out;
    if (!db_) return out;

    const char* sql =
        "SELECT p.id, p.uid, p.name, COALESCE(p.description, ''), p.kind, "
        "  (SELECT COUNT(*) FROM playlist_items pi "
        "   WHERE pi.playlist_id = p.id AND pi.deleted_at IS NULL), "
        "  p.created_at, p.updated_at "
        "FROM playlists p "
        "WHERE p.deleted_at IS NULL "
        "ORDER BY p.updated_at DESC, p.id DESC;";

    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        std::fprintf(stderr, "listPlaylists prepare: %s\n", sqlite3_errmsg(db_));
        return out;
    }

    while (sqlite3_step(stmt) == SQLITE_ROW) {
        PlaylistInfo r;
        r.id = sqlite3_column_int64(stmt, 0);
        colText(&r.uid, stmt, 1);
        colText(&r.name, stmt, 2);
        colText(&r.description, stmt, 3);
        colText(&r.kind, stmt, 4);
        r.item_count = sqlite3_column_int(stmt, 5);
        r.created_at = sqlite3_column_int64(stmt, 6);
        r.updated_at = sqlite3_column_int64(stmt, 7);
        out.push_back(std::move(r));
    }
    sqlite3_finalize(stmt);
    return out;
}

std::vector<PlaylistItemRow> LibraryStore::listPlaylistItems(int64_t playlist_id) {
    std::lock_guard<std::mutex> lk(mtx_);
    std::vector<PlaylistItemRow> out;
    if (!db_) return out;

    const char* sql =
        "SELECT pi.id, pi.uid, pi.order_key, COALESCE(pi.track_id, -1), "
        "  COALESCE(pi.ref_fingerprint, ''), COALESCE(pi.ref_file_name, ''), "
        "  pi.added_at, "
        "  COALESCE(t.title, ''), COALESCE(ar.name, ''), "
        "  COALESCE(al.title, ''), COALESCE(t.duration_ms, 0), "
        "  COALESCE(t.has_local_file, 0) "
        "FROM playlist_items pi "
        "LEFT JOIN tracks t ON t.id = pi.track_id "
        "LEFT JOIN artists ar ON ar.id = t.primary_artist_id "
        "LEFT JOIN albums al ON al.id = t.album_id "
        "WHERE pi.playlist_id = ? AND pi.deleted_at IS NULL "
        "ORDER BY pi.order_key;";

    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        std::fprintf(stderr, "listPlaylistItems prepare: %s\n", sqlite3_errmsg(db_));
        return out;
    }
    sqlite3_bind_int64(stmt, 1, playlist_id);

    while (sqlite3_step(stmt) == SQLITE_ROW) {
        PlaylistItemRow r;
        r.id = sqlite3_column_int64(stmt, 0);
        colText(&r.uid, stmt, 1);
        r.order_key = sqlite3_column_int64(stmt, 2);
        r.track_id = sqlite3_column_int64(stmt, 3);
        colText(&r.ref_fingerprint, stmt, 4);
        colText(&r.ref_file_name, stmt, 5);
        r.added_at = sqlite3_column_int64(stmt, 6);
        colText(&r.title, stmt, 7);
        colText(&r.artist_name, stmt, 8);
        colText(&r.album_title, stmt, 9);
        r.duration_ms = sqlite3_column_int64(stmt, 10);
        r.has_local_file = sqlite3_column_int(stmt, 11);
        out.push_back(std::move(r));
    }
    sqlite3_finalize(stmt);
    return out;
}

int64_t LibraryStore::addTrackToPlaylist(int64_t playlist_id, int64_t track_id) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (!db_) return -1;

    // 读 track 的 fingerprint 和第一个 present=1 的 file_name（为跨设备同步准备 ref_* 字段）
    std::string ref_fingerprint;
    std::string ref_file_name;
    {
        sqlite3_stmt* stmt = nullptr;
        const char* sql =
            "SELECT COALESCE(t.fingerprint, ''), "
            "       COALESCE((SELECT tf.file_name FROM track_files tf "
            "                 WHERE tf.track_id = t.id AND tf.present = 1 "
            "                 ORDER BY tf.file_path LIMIT 1), '') "
            "FROM tracks t WHERE t.id = ?;";
        if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) == SQLITE_OK) {
            sqlite3_bind_int64(stmt, 1, track_id);
            if (sqlite3_step(stmt) == SQLITE_ROW) {
                colText(&ref_fingerprint, stmt, 0);
                colText(&ref_file_name, stmt, 1);
            }
            sqlite3_finalize(stmt);
        }
    }

    // 算新的 order_key：末尾追加 = max + 65536
    int64_t last_order_key = 0;
    {
        sqlite3_stmt* stmt = nullptr;
        const char* sql =
            "SELECT COALESCE(MAX(order_key), 0) FROM playlist_items "
            "WHERE playlist_id = ? AND deleted_at IS NULL;";
        if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) == SQLITE_OK) {
            sqlite3_bind_int64(stmt, 1, playlist_id);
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
        "INSERT INTO playlist_items(uid, playlist_id, order_key, track_id, "
        "  ref_fingerprint, ref_file_name, "
        "  added_at, updated_at, updated_by) "
        "VALUES (?, ?, ?, ?, ?, ?, ?, ?, 'local');";
    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        std::fprintf(stderr, "addTrackToPlaylist prepare: %s\n", sqlite3_errmsg(db_));
        return -1;
    }
    sqlite3_bind_text(stmt, 1, uid.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 2, playlist_id);
    sqlite3_bind_int64(stmt, 3, new_order_key);
    sqlite3_bind_int64(stmt, 4, track_id);
    if (ref_fingerprint.empty()) sqlite3_bind_null(stmt, 5);
    else sqlite3_bind_text(stmt, 5, ref_fingerprint.c_str(), -1, SQLITE_TRANSIENT);
    if (ref_file_name.empty()) sqlite3_bind_null(stmt, 6);
    else sqlite3_bind_text(stmt, 6, ref_file_name.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 7, now);
    sqlite3_bind_int64(stmt, 8, now);

    int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    if (rc == SQLITE_CONSTRAINT) {
        std::fprintf(stderr,
            "addTrackToPlaylist: constraint failed (playlist=%lld, track=%lld): %s\n",
            static_cast<long long>(playlist_id),
            static_cast<long long>(track_id),
            sqlite3_errmsg(db_));
        return -1;
    }
    if (rc != SQLITE_DONE) {
        std::fprintf(stderr, "addTrackToPlaylist step: %s\n", sqlite3_errmsg(db_));
        return -1;
    }

    // 更新 playlist 的 updated_at
    {
        sqlite3_stmt* up = nullptr;
        const char* usql =
            "UPDATE playlists SET updated_at = ?, updated_by = 'local' WHERE id = ?;";
        if (sqlite3_prepare_v2(db_, usql, -1, &up, nullptr) == SQLITE_OK) {
            sqlite3_bind_int64(up, 1, now);
            sqlite3_bind_int64(up, 2, playlist_id);
            sqlite3_step(up);
            sqlite3_finalize(up);
        }
    }

    return sqlite3_last_insert_rowid(db_);
}

void LibraryStore::removePlaylistItem(int64_t item_id) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (!db_) return;

    const int64_t now = nowMs();
    sqlite3_stmt* stmt = nullptr;
    const char* sql =
        "UPDATE playlist_items SET deleted_at = ?, updated_at = ?, "
        "  updated_by = 'local' "
        "WHERE id = ? AND deleted_at IS NULL;";
    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        std::fprintf(stderr, "removePlaylistItem prepare: %s\n", sqlite3_errmsg(db_));
        return;
    }
    sqlite3_bind_int64(stmt, 1, now);
    sqlite3_bind_int64(stmt, 2, now);
    sqlite3_bind_int64(stmt, 3, item_id);
    sqlite3_step(stmt);
    sqlite3_finalize(stmt);
}

void LibraryStore::setPlaylistItemTrackId(int64_t item_id, int64_t track_id) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (!db_) return;

    // 不动 updated_at / updated_by —— track_id 是本机映射，对端不需要，
    // 也不应该触发再同步。
    sqlite3_stmt* stmt = nullptr;
    const char* sql =
        "UPDATE playlist_items SET track_id = ? "
        "WHERE id = ? AND deleted_at IS NULL;";
    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        std::fprintf(stderr, "setPlaylistItemTrackId prepare: %s\n",
                     sqlite3_errmsg(db_));
        return;
    }
    sqlite3_bind_int64(stmt, 1, track_id);
    sqlite3_bind_int64(stmt, 2, item_id);
    sqlite3_step(stmt);
    sqlite3_finalize(stmt);
}

ReconcileStats LibraryStore::reconcilePlaylistItems(int64_t playlist_id) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (!db_) return {};

    std::vector<PendingPlaylistItem> pending;
    {
        sqlite3_stmt* stmt = nullptr;
        const char* sql =
            "SELECT id, ref_fingerprint FROM playlist_items "
            "WHERE playlist_id = ? AND deleted_at IS NULL "
            "  AND track_id IS NULL "
            "  AND ref_fingerprint IS NOT NULL AND ref_fingerprint != '';";
        if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) {
            std::fprintf(stderr, "reconcilePlaylistItems prepare: %s\n", sqlite3_errmsg(db_));
            return {};
        }
        sqlite3_bind_int64(stmt, 1, playlist_id);
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            PendingPlaylistItem p;
            p.id = sqlite3_column_int64(stmt, 0);
            colText(&p.ref_fp, stmt, 1);
            pending.push_back(std::move(p));
        }
        sqlite3_finalize(stmt);
    }

    return resolvePendingItems(db_, pending);
}

ReconcileStats LibraryStore::reconcileAllPlaylistItems() {
    std::lock_guard<std::mutex> lk(mtx_);
    if (!db_) return {};

    std::vector<PendingPlaylistItem> pending;
    {
        sqlite3_stmt* stmt = nullptr;
        const char* sql =
            "SELECT id, ref_fingerprint FROM playlist_items "
            "WHERE deleted_at IS NULL "
            "  AND track_id IS NULL "
            "  AND ref_fingerprint IS NOT NULL AND ref_fingerprint != '';";
        if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) {
            std::fprintf(stderr, "reconcileAllPlaylistItems prepare: %s\n", sqlite3_errmsg(db_));
            return {};
        }
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            PendingPlaylistItem p;
            p.id = sqlite3_column_int64(stmt, 0);
            colText(&p.ref_fp, stmt, 1);
            pending.push_back(std::move(p));
        }
        sqlite3_finalize(stmt);
    }

    return resolvePendingItems(db_, pending);
}

} // namespace core::library