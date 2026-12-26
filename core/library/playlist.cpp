#include "library_store.h"
#include "smart_playlist.h"
#include "order_key.h"
#include "store_util.h"

#include <sqlite3.h>
#include <chrono>
#include <cstdio>
#include <limits>
#include <mutex>
#include <vector>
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
                                      const std::string& description,
                                      std::string* err) {
    std::lock_guard<std::mutex> lk(mtx_);
    detail::clearErr(err);
    if (!db_) { detail::setSqliteErr(nullptr, err, "createPlaylist"); return -1; }
    if (name.empty()) { detail::setErr(err, "createPlaylist: name is empty"); return -1; }

    const std::string uid = generateUuid();
    const int64_t now = nowMs();
    detail::Stmt s(db_,
        "INSERT INTO playlists(uid, name, description, kind, "
        "  created_at, updated_at, updated_by) "
        "VALUES (?, ?, ?, 'manual', ?, ?, 'local');");
    if (!s.valid()) { detail::setSqliteErr(db_, err, "createPlaylist prepare", s.lastError()); return -1; }
    s.bind(1, uid);
    s.bind(2, name);
    if (description.empty()) s.bindNull(3); else s.bind(3, description);
    s.bind(4, now);
    s.bind(5, now);
    if (!s.exec()) {
        detail::setSqliteErr(db_, err, "createPlaylist step", s.lastError());
        return -1;
    }
    return sqlite3_last_insert_rowid(db_);
}

bool LibraryStore::deletePlaylist(int64_t playlist_id, std::string* err) {
    std::lock_guard<std::mutex> lk(mtx_);
    detail::clearErr(err);
    if (!db_) { detail::setSqliteErr(nullptr, err, "deletePlaylist"); return false; }

    const int64_t now = nowMs();
    detail::ScopedTx tx(db_, err);
    if (!tx.ok()) return false;

    {
        detail::Stmt s(db_,
            "UPDATE playlists SET deleted_at = ?, updated_at = ?, updated_by = 'local' "
            "WHERE id = ? AND deleted_at IS NULL;");
        if (!s.valid()) { detail::setSqliteErr(db_, err, "deletePlaylist playlists prepare", s.lastError()); return false; }
        s.bind(1, now); s.bind(2, now); s.bind(3, playlist_id);
        if (!s.exec()) { detail::setSqliteErr(db_, err, "deletePlaylist playlists step", s.lastError()); return false; }
    }
    {
        detail::Stmt s(db_,
            "UPDATE playlist_items SET deleted_at = ?, updated_at = ?, updated_by = 'local' "
            "WHERE playlist_id = ? AND deleted_at IS NULL;");
        if (!s.valid()) { detail::setSqliteErr(db_, err, "deletePlaylist items prepare", s.lastError()); return false; }
        s.bind(1, now); s.bind(2, now); s.bind(3, playlist_id);
        if (!s.exec()) { detail::setSqliteErr(db_, err, "deletePlaylist items step", s.lastError()); return false; }
    }
    return tx.commit();
}

bool LibraryStore::renamePlaylist(int64_t playlist_id, const std::string& new_name, std::string* err) {
    std::lock_guard<std::mutex> lk(mtx_);
    detail::clearErr(err);
    if (!db_) { detail::setSqliteErr(nullptr, err, "renamePlaylist"); return false; }
    if (new_name.empty()) return true;   // 按约定空名静默 no-op

    const int64_t now = nowMs();
    detail::Stmt s(db_,
        "UPDATE playlists SET name = ?, updated_at = ?, updated_by = 'local' "
        "WHERE id = ? AND deleted_at IS NULL;");
    if (!s.valid()) { detail::setSqliteErr(db_, err, "renamePlaylist prepare", s.lastError()); return false; }
    s.bind(1, new_name); s.bind(2, now); s.bind(3, playlist_id);
    if (!s.exec()) { detail::setSqliteErr(db_, err, "renamePlaylist step", s.lastError()); return false; }
    return true;
}

std::vector<PlaylistInfo> LibraryStore::listPlaylists(std::string* err) {
    std::lock_guard<std::mutex> lk(mtx_);
    detail::clearErr(err);
    std::vector<PlaylistInfo> out;
    if (!db_) { detail::setSqliteErr(nullptr, err, "listPlaylists"); return out; }

    detail::Stmt s(db_,
        "SELECT p.id, p.uid, p.name, COALESCE(p.description, ''), p.kind, "
        "  (SELECT COUNT(*) FROM playlist_items pi "
        "   WHERE pi.playlist_id = p.id AND pi.deleted_at IS NULL), "
        "  p.created_at, p.updated_at "
        "FROM playlists p "
        "WHERE p.deleted_at IS NULL "
        "ORDER BY p.updated_at DESC, p.id DESC;");
    if (!s.valid()) { detail::setSqliteErr(db_, err, "listPlaylists prepare", s.lastError()); return out; }

    while (s.step()) {
        PlaylistInfo r;
        r.id = s.colInt64(0);
        r.uid = s.colText(1);
        r.name = s.colText(2);
        r.description = s.colText(3);
        r.kind = s.colText(4);
        r.item_count = s.colInt(5);
        r.created_at = s.colInt64(6);
        r.updated_at = s.colInt64(7);
        out.push_back(std::move(r));
    }
    if (s.hasError()) {
        out.clear();
        detail::setSqliteErr(db_, err, "listPlaylists step", s.lastError());
    }
    return out;
}

std::vector<PlaylistItemRow> LibraryStore::listPlaylistItems(int64_t playlist_id, std::string* err) {
    std::lock_guard<std::mutex> lk(mtx_);
    detail::clearErr(err);
    std::vector<PlaylistItemRow> out;
    if (!db_) { detail::setSqliteErr(nullptr, err, "listPlaylistItems"); return out; }

    detail::Stmt s(db_,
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
        "ORDER BY pi.order_key, pi.id;");
    if (!s.valid()) { detail::setSqliteErr(db_, err, "listPlaylistItems prepare", s.lastError()); return out; }
    s.bind(1, playlist_id);

    while (s.step()) {
        PlaylistItemRow r;
        r.id = s.colInt64(0);
        r.uid = s.colText(1);
        r.order_key = s.colInt64(2);
        r.track_id = s.colInt64(3);
        r.ref_fingerprint = s.colText(4);
        r.ref_file_name = s.colText(5);
        r.added_at = s.colInt64(6);
        r.title = s.colText(7);
        r.artist_name = s.colText(8);
        r.album_title = s.colText(9);
        r.duration_ms = s.colInt64(10);
        r.has_local_file = s.colInt(11);
        out.push_back(std::move(r));
    }
    if (s.hasError()) {
        out.clear();
        detail::setSqliteErr(db_, err, "listPlaylistItems step", s.lastError());
    }
    return out;
}

namespace {

struct PlItemLite {
    int64_t id = 0;
    int64_t order_key = 0;
};

bool loadPlaylistItemIdsAndKeysLocked(sqlite3* db, int64_t playlist_id,
                                      std::vector<PlItemLite>& items, std::string* err) {
    items.clear();
    detail::Stmt s(db,
        "SELECT id, order_key FROM playlist_items "
        "WHERE playlist_id = ? AND deleted_at IS NULL ORDER BY order_key, id;");
    if (!s.valid()) {
        detail::setSqliteErr(db, err, "loadPlaylistItems prepare", s.lastError());
        return false;
    }
    s.bind(1, playlist_id);
    while (s.step()) {
        PlItemLite it;
        it.id = s.colInt64(0);
        it.order_key = s.colInt64(1);
        items.push_back(it);
    }
    if (s.hasError()) {
        detail::setSqliteErr(db, err, "loadPlaylistItems step", s.lastError());
        return false;
    }
    return true;
}

bool touchPlaylistLocked(sqlite3* db, int64_t playlist_id, int64_t now, std::string* err) {
    detail::Stmt u(db,
        "UPDATE playlists SET updated_at = ?, updated_by = 'local' WHERE id = ?;");
    if (!u.valid()) {
        detail::setSqliteErr(db, err, "touchPlaylist prepare", u.lastError());
        return false;
    }
    u.bind(1, now);
    u.bind(2, playlist_id);
    if (!u.exec()) {
        detail::setSqliteErr(db, err, "touchPlaylist step", u.lastError());
        return false;
    }
    return true;
}

bool updatePlaylistItemOrderKeyLocked(sqlite3* db, int64_t item_id, int64_t ok,
                                      int64_t now, std::string* err) {
    detail::Stmt u(db,
        "UPDATE playlist_items SET order_key = ?, updated_at = ?, updated_by = 'local' "
        "WHERE id = ? AND deleted_at IS NULL;");
    if (!u.valid()) {
        detail::setSqliteErr(db, err, "updatePlaylistItemOrderKey prepare", u.lastError());
        return false;
    }
    u.bind(1, ok);
    u.bind(2, now);
    u.bind(3, item_id);
    if (!u.exec()) {
        detail::setSqliteErr(db, err, "updatePlaylistItemOrderKey step", u.lastError());
        return false;
    }
    return true;
}

} // namespace

int64_t LibraryStore::addTrackToPlaylist(int64_t playlist_id, int64_t track_id, std::string* err) {
    return insertTrackToPlaylist(playlist_id, track_id,
                                 std::numeric_limits<size_t>::max(), err);
}

int64_t LibraryStore::insertTrackToPlaylist(int64_t playlist_id, int64_t track_id,
                                            size_t index, std::string* err) {
    std::lock_guard<std::mutex> lk(mtx_);
    detail::clearErr(err);
    if (!db_) { detail::setSqliteErr(nullptr, err, "insertTrackToPlaylist"); return -1; }

    // 校验 playlist 存在且未删除
    {
        detail::Stmt chk(db_,
            "SELECT 1 FROM playlists WHERE id = ? AND deleted_at IS NULL;");
        if (!chk.valid()) {
            detail::setSqliteErr(db_, err, "playlist exists prepare", chk.lastError());
            return -1;
        }
        chk.bind(1, playlist_id);
        if (!chk.step()) {
            if (chk.hasError()) detail::setSqliteErr(db_, err, "playlist exists step", chk.lastError());
            else detail::setErr(err, "insertTrackToPlaylist: playlist does not exist or is deleted");
            return -1;
        }
    }

    // 读 track 的 fingerprint 和第一个 present=1 的 file_name（为跨设备同步准备 ref_* 字段）
    std::string ref_fingerprint;
    std::string ref_file_name;
    {
        detail::Stmt f(db_,
            "SELECT COALESCE(t.fingerprint, ''), "
            "       COALESCE((SELECT tf.file_name FROM track_files tf "
            "                 WHERE tf.track_id = t.id AND tf.present = 1 "
            "                 ORDER BY tf.file_path LIMIT 1), '') "
            "FROM tracks t WHERE t.id = ?;");
        if (!f.valid()) {
            detail::setSqliteErr(db_, err, "insertTrackToPlaylist track prepare", f.lastError());
            return -1;
        }
        f.bind(1, track_id);
        if (!f.step()) {
            if (f.hasError()) detail::setSqliteErr(db_, err, "insertTrackToPlaylist track step", f.lastError());
            else detail::setErr(err, "insertTrackToPlaylist: track_id does not exist");
            return -1;
        }
        ref_fingerprint = f.colText(0);
        ref_file_name = f.colText(1);
    }

    std::vector<PlItemLite> items;
    if (!loadPlaylistItemIdsAndKeysLocked(db_, playlist_id, items, err)) return -1;
    if (index > items.size()) index = items.size();

    std::vector<int64_t> keys;
    keys.reserve(items.size());
    for (const auto& it : items) keys.push_back(it.order_key);
    OrderKeyPlan plan = planInsertOrderKey(keys, index);

    detail::ScopedTx tx(db_, err);
    if (!tx.ok()) return -1;

    const std::string uid = generateUuid();
    const int64_t now = nowMs();
    int64_t new_item_id = -1;

    auto doInsert = [&](int64_t ok) -> int64_t {
        detail::Stmt ins(db_,
            "INSERT INTO playlist_items(uid, playlist_id, order_key, track_id, "
            "  ref_fingerprint, ref_file_name, added_at, updated_at, updated_by) "
            "VALUES (?, ?, ?, ?, ?, ?, ?, ?, 'local');");
        if (!ins.valid()) {
            detail::setSqliteErr(db_, err, "insertTrackToPlaylist prepare", ins.lastError());
            return -1;
        }
        ins.bind(1, uid);
        ins.bind(2, playlist_id);
        ins.bind(3, ok);
        ins.bind(4, track_id);
        if (ref_fingerprint.empty()) ins.bindNull(5); else ins.bind(5, ref_fingerprint);
        if (ref_file_name.empty()) ins.bindNull(6); else ins.bind(6, ref_file_name);
        ins.bind(7, now);
        ins.bind(8, now);
        if (!ins.exec()) {
            detail::setSqliteErr(db_, err, "insertTrackToPlaylist step", ins.lastError());
            return -1;
        }
        return sqlite3_last_insert_rowid(db_);
    };

    if (!plan.need_rebalance) {
        new_item_id = doInsert(plan.single_key);
        if (new_item_id < 0) return -1;
    } else {
        // 整表重排：受影响条目（含移动位置变化的新行与既有行）统一写 order_key 和 updated_at
        std::vector<int64_t> final_ids;
        final_ids.reserve(items.size() + 1);
        for (size_t i = 0; i < index; ++i) final_ids.push_back(items[i].id);
        final_ids.push_back(-1);
        for (size_t i = index; i < items.size(); ++i) final_ids.push_back(items[i].id);
        for (size_t i = 0; i < final_ids.size(); ++i) {
            if (final_ids[i] == -1) {
                new_item_id = doInsert(plan.all_keys[i]);
                if (new_item_id < 0) return -1;
            } else {
                if (!updatePlaylistItemOrderKeyLocked(db_, final_ids[i], plan.all_keys[i], now, err)) {
                    return -1;
                }
            }
        }
    }

    if (!touchPlaylistLocked(db_, playlist_id, now, err)) return -1;
    if (!tx.commit()) return -1;
    return new_item_id;
}

bool LibraryStore::movePlaylistItem(int64_t item_id, size_t new_index, std::string* err) {
    std::lock_guard<std::mutex> lk(mtx_);
    detail::clearErr(err);
    if (!db_) { detail::setSqliteErr(nullptr, err, "movePlaylistItem"); return false; }

    int64_t playlist_id = -1;
    {
        detail::Stmt s(db_,
            "SELECT playlist_id FROM playlist_items WHERE id = ? AND deleted_at IS NULL;");
        if (!s.valid()) {
            detail::setSqliteErr(db_, err, "movePlaylistItem lookup prepare", s.lastError());
            return false;
        }
        s.bind(1, item_id);
        if (s.step()) playlist_id = s.colInt64(0);
        else {
            if (s.hasError()) detail::setSqliteErr(db_, err, "movePlaylistItem lookup step", s.lastError());
            else detail::setErr(err, "movePlaylistItem: item not found or deleted");
            return false;
        }
    }

    std::vector<PlItemLite> items;
    if (!loadPlaylistItemIdsAndKeysLocked(db_, playlist_id, items, err)) return false;
    size_t cur_idx = items.size();
    for (size_t i = 0; i < items.size(); ++i) {
        if (items[i].id == item_id) { cur_idx = i; break; }
    }
    if (cur_idx == items.size() || items.empty()) {
        detail::setErr(err, "movePlaylistItem: item not in active list");
        return false;
    }
    if (new_index >= items.size()) new_index = items.size() - 1;

    std::vector<PlItemLite> final_items = items;
    PlItemLite moved = final_items[cur_idx];
    final_items.erase(final_items.begin() + static_cast<std::ptrdiff_t>(cur_idx));
    final_items.insert(final_items.begin() + static_cast<std::ptrdiff_t>(new_index), moved);

    std::vector<int64_t> others_keys;
    others_keys.reserve(final_items.size() - 1);
    for (const auto& it : final_items) {
        if (it.id != moved.id) others_keys.push_back(it.order_key);
    }
    OrderKeyPlan plan = planMoveOrderKey(others_keys, new_index);
    const int64_t now = nowMs();

    detail::ScopedTx tx(db_, err);
    if (!tx.ok()) return false;
    if (!plan.need_rebalance) {
        if (!updatePlaylistItemOrderKeyLocked(db_, moved.id, plan.single_key, now, err)) return false;
    } else {
        for (size_t i = 0; i < final_items.size(); ++i) {
            if (!updatePlaylistItemOrderKeyLocked(db_, final_items[i].id, plan.all_keys[i], now, err)) {
                return false;
            }
        }
    }
    if (!touchPlaylistLocked(db_, playlist_id, now, err)) return false;
    return tx.commit();
}

bool LibraryStore::removePlaylistItem(int64_t item_id, std::string* err) {
    std::lock_guard<std::mutex> lk(mtx_);
    detail::clearErr(err);
    if (!db_) { detail::setSqliteErr(nullptr, err, "removePlaylistItem"); return false; }

    const int64_t now = nowMs();
    detail::Stmt s(db_,
        "UPDATE playlist_items SET deleted_at = ?, updated_at = ?, updated_by = 'local' "
        "WHERE id = ? AND deleted_at IS NULL;");
    if (!s.valid()) { detail::setSqliteErr(db_, err, "removePlaylistItem prepare", s.lastError()); return false; }
    s.bind(1, now); s.bind(2, now); s.bind(3, item_id);
    if (!s.exec()) { detail::setSqliteErr(db_, err, "removePlaylistItem step", s.lastError()); return false; }
    return true;
}

bool LibraryStore::setPlaylistItemTrackId(int64_t item_id, int64_t track_id, std::string* err) {
    std::lock_guard<std::mutex> lk(mtx_);
    detail::clearErr(err);
    if (!db_) { detail::setSqliteErr(nullptr, err, "setPlaylistItemTrackId"); return false; }

    detail::Stmt s(db_,
        "UPDATE playlist_items SET track_id = ? "
        "WHERE id = ? AND deleted_at IS NULL;");
    if (!s.valid()) { detail::setSqliteErr(db_, err, "setPlaylistItemTrackId prepare", s.lastError()); return false; }
    s.bind(1, track_id); s.bind(2, item_id);
    if (!s.exec()) { detail::setSqliteErr(db_, err, "setPlaylistItemTrackId step", s.lastError()); return false; }
    return true;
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

int64_t LibraryStore::createSmartPlaylist(const std::string& name, const std::string& smart_query_json,
                                           const std::string& description, std::string* err) {
    detail::clearErr(err);
    if (!db_) { detail::setSqliteErr(nullptr, err, "createSmartPlaylist"); return -1; }
    if (name.empty()) { detail::setErr(err, "createSmartPlaylist: name is empty"); return -1; }

    CompiledSmartQuery compiled;
    std::string cErr;
    if (!compileSmartQuery(smart_query_json, compiled, &cErr)) {
        detail::setErr(err, "createSmartPlaylist: " + cErr);
        return -1;
    }

    std::lock_guard<std::mutex> lk(mtx_);
    detail::ScopedTx tx(db_, err);
    if (!tx.ok()) return -1;
    const std::string uid = generateUuid();
    const int64_t now = nowMs();
    detail::Stmt s(db_,
        "INSERT INTO playlists(uid, name, description, kind, smart_query, "
        "  created_at, updated_at, updated_by) "
        "VALUES (?, ?, ?, 'smart', ?, ?, ?, 'local');");
    if (!s.valid()) { detail::setSqliteErr(db_, err, "createSmartPlaylist prepare", s.lastError()); return -1; }
    s.bind(1, uid);
    s.bind(2, name);
    if (description.empty()) s.bindNull(3); else s.bind(3, description);
    s.bind(4, smart_query_json);
    s.bind(5, now);
    s.bind(6, now);
    if (!s.exec()) { detail::setSqliteErr(db_, err, "createSmartPlaylist step", s.lastError()); return -1; }
    int64_t id = sqlite3_last_insert_rowid(db_);
    if (!tx.commit()) return -1;
    return id;
}

bool LibraryStore::setSmartPlaylistQuery(int64_t playlist_id, const std::string& smart_query_json,
                                         std::string* err) {
    detail::clearErr(err);
    if (!db_) { detail::setSqliteErr(nullptr, err, "setSmartPlaylistQuery"); return false; }

    CompiledSmartQuery compiled;
    std::string cErr;
    if (!compileSmartQuery(smart_query_json, compiled, &cErr)) {
        detail::setErr(err, "setSmartPlaylistQuery: " + cErr);
        return false;
    }

    std::lock_guard<std::mutex> lk(mtx_);
    detail::ScopedTx tx(db_, err);
    if (!tx.ok()) return false;
    detail::Stmt s(db_,
        "UPDATE playlists SET kind = 'smart', smart_query = ?, updated_at = ?, updated_by = 'local' "
        "WHERE id = ? AND deleted_at IS NULL;");
    if (!s.valid()) { detail::setSqliteErr(db_, err, "setSmartPlaylistQuery prepare", s.lastError()); return false; }
    s.bind(1, smart_query_json);
    s.bind(2, nowMs());
    s.bind(3, playlist_id);
    if (!s.exec()) { detail::setSqliteErr(db_, err, "setSmartPlaylistQuery step", s.lastError()); return false; }
    if (sqlite3_changes(db_) != 1) {
        detail::setErr(err, "setSmartPlaylistQuery: playlist not found or deleted");
        return false;
    }
    return tx.commit();
}

} // namespace core::library