#include "library_store.h"
#include "store_util.h"
#include "order_key.h"

#include <algorithm>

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
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

// 调用方必须已持有 mtx_；只清理 current 元数据，不再加锁（消除 setQueueCurrent("") 重入死锁）。
bool clearQueueCurrentLocked(sqlite3* db, std::string* err) {
    detail::Stmt del(db, "DELETE FROM play_queue_meta WHERE key = 'current';");
    if (!del.valid()) {
        detail::setSqliteErr(db, err, "clearQueueCurrent prepare", del.lastError());
        return false;
    }
    if (!del.exec()) {
        detail::setSqliteErr(db, err, "clearQueueCurrent step", del.lastError());
        return false;
    }
    return true;
}

bool isValidOrigin(const std::string& origin) {
    return origin == "user" || origin == "play_next" ||
           origin == "context" || origin == "shuffle";
}

struct QRowLite {
    int64_t id = 0;
    std::string uid;
    int64_t order_key = 0;
    std::string origin;
    int64_t track_id = -1;
};

bool loadQueueRowsLocked(sqlite3* db, std::vector<QRowLite>& rows, std::string* err) {
    rows.clear();
    detail::Stmt s(db,
        "SELECT id, uid, order_key, origin, COALESCE(track_id, -1) "
        "FROM play_queue ORDER BY order_key ASC, id ASC;");
    if (!s.valid()) {
        detail::setSqliteErr(db, err, "loadQueueRows prepare", s.lastError());
        return false;
    }
    while (s.step()) {
        QRowLite r;
        r.id = s.colInt64(0);
        r.uid = s.colText(1);
        r.order_key = s.colInt64(2);
        r.origin = s.colText(3);
        r.track_id = s.colInt64(4);
        rows.push_back(std::move(r));
    }
    if (s.hasError()) {
        detail::setSqliteErr(db, err, "loadQueueRows step", s.lastError());
        return false;
    }
    return true;
}

bool trackExistsAndFileNameLocked(sqlite3* db, int64_t track_id, std::string& file_name,
                                  bool& exists, std::string* err) {
    exists = false;
    file_name.clear();
    {
        detail::Stmt s(db, "SELECT 1 FROM tracks WHERE id = ?;");
        if (!s.valid()) {
            detail::setSqliteErr(db, err, "queue track exists prepare", s.lastError());
            return false;
        }
        s.bind(1, track_id);
        if (s.step()) exists = true;
        else if (s.hasError()) {
            detail::setSqliteErr(db, err, "queue track exists step", s.lastError());
            return false;
        }
    }
    if (!exists) return true;
    detail::Stmt f(db,
        "SELECT file_name FROM track_files WHERE track_id = ? "
        "ORDER BY (present = 1) DESC, file_path LIMIT 1;");
    if (!f.valid()) {
        detail::setSqliteErr(db, err, "queue file_name prepare", f.lastError());
        return false;
    }
    f.bind(1, track_id);
    if (f.step()) file_name = f.colText(0);
    else if (f.hasError()) {
        detail::setSqliteErr(db, err, "queue file_name step", f.lastError());
        return false;
    }
    return true;
}

bool getCurrentUidLocked(sqlite3* db, std::string& uid, std::string* err) {
    uid.clear();
    detail::Stmt s(db, "SELECT value FROM play_queue_meta WHERE key = 'current';");
    if (!s.valid()) {
        detail::setSqliteErr(db, err, "get current uid prepare", s.lastError());
        return false;
    }
    if (s.step()) { uid = s.colText(0); return true; }
    if (s.hasError()) {
        detail::setSqliteErr(db, err, "get current uid step", s.lastError());
        return false;
    }
    return true;
}

bool clearDanglingCurrentLocked(sqlite3* db, std::string* err) {
    detail::Stmt s(db,
        "DELETE FROM play_queue_meta WHERE key = 'current' "
        "AND value NOT IN (SELECT uid FROM play_queue);");
    if (!s.valid() || !s.exec()) {
        detail::setSqliteErr(db, err, "clearDanglingCurrent", s.lastError());
        return false;
    }
    return true;
}

bool setCurrentUidLocked(sqlite3* db, const std::string& uid, std::string* err) {
    detail::Stmt s(db,
        "INSERT OR REPLACE INTO play_queue_meta(key, value, position_ms) "
        "VALUES ('current', ?, 0);");
    if (!s.valid()) {
        detail::setSqliteErr(db, err, "setCurrentUid prepare", s.lastError());
        return false;
    }
    s.bind(1, uid);
    if (!s.exec()) {
        detail::setSqliteErr(db, err, "setCurrentUid step", s.lastError());
        return false;
    }
    return true;
}

// 调用方已持锁并开启 ScopedTx。rows 必须与 DB 当前行一致；插入成功后把新行插进本地 rows 并返回 row id。
int64_t insertQueueRowAtLocked(sqlite3* db, int64_t track_id, const std::string& origin,
                               std::vector<QRowLite>& rows, size_t pos, std::string* err) {
    std::string file_name;
    bool exists = false;
    if (!trackExistsAndFileNameLocked(db, track_id, file_name, exists, err)) return -1;
    if (!exists) {
        detail::setErr(err, "queue insert: track_id does not exist in tracks");
        return -1;
    }
    if (pos > rows.size()) pos = rows.size();

    std::vector<int64_t> keys;
    keys.reserve(rows.size());
    for (const auto& r : rows) keys.push_back(r.order_key);
    OrderKeyPlan plan = planInsertOrderKey(keys, pos);
    const std::string uid = generateUuid();
    const int64_t now = nowMs();

    auto insertSql = [&](int64_t ok) -> int64_t {
        detail::Stmt ins(db,
            "INSERT INTO play_queue(uid, order_key, track_id, file_name, origin, added_at) "
            "VALUES (?, ?, ?, ?, ?, ?);");
        if (!ins.valid()) {
            detail::setSqliteErr(db, err, "insertToQueue prepare", ins.lastError());
            return -1;
        }
        ins.bind(1, uid);
        ins.bind(2, ok);
        ins.bind(3, track_id);
        ins.bind(4, file_name);
        ins.bind(5, origin);
        ins.bind(6, now);
        if (!ins.exec()) {
            detail::setSqliteErr(db, err, "insertToQueue step", ins.lastError());
            return -1;
        }
        return sqlite3_last_insert_rowid(db);
    };

    QRowLite new_row;
    new_row.uid = uid;
    new_row.track_id = track_id;
    new_row.origin = origin;

    if (!plan.need_rebalance) {
        int64_t new_id = insertSql(plan.single_key);
        if (new_id < 0) return -1;
        new_row.id = new_id;
        new_row.order_key = plan.single_key;
        rows.insert(rows.begin() + static_cast<std::ptrdiff_t>(pos), new_row);
        return new_id;
    }

    // 需要重排：构造最终顺序的 id 列表（-1 占位新行），按 all_keys 顺序更新或插入
    std::vector<int64_t> final_ids;
    final_ids.reserve(rows.size() + 1);
    for (size_t i = 0; i < pos; ++i) final_ids.push_back(rows[i].id);
    final_ids.push_back(-1);
    for (size_t i = pos; i < rows.size(); ++i) final_ids.push_back(rows[i].id);

    int64_t new_id = -1;
    detail::Stmt upd(db, "UPDATE play_queue SET order_key = ? WHERE id = ?;");
    if (!upd.valid()) {
        detail::setSqliteErr(db, err, "queue rebalance prepare", upd.lastError());
        return -1;
    }
    for (size_t i = 0; i < final_ids.size(); ++i) {
        const int64_t ok = plan.all_keys[i];
        if (final_ids[i] == -1) {
            new_id = insertSql(ok);
            if (new_id < 0) return -1;
            new_row.id = new_id;
            new_row.order_key = ok;
            rows.insert(rows.begin() + static_cast<std::ptrdiff_t>(pos), new_row);
        } else {
            upd.reset();
            upd.bind(1, ok);
            upd.bind(2, final_ids[i]);
            if (!upd.exec()) {
                detail::setSqliteErr(db, err, "queue rebalance step", upd.lastError());
                return -1;
            }
            for (auto& r : rows) {
                if (r.id == final_ids[i]) { r.order_key = ok; break; }
            }
        }
    }
    return new_id;
}

bool playNextInsertPosLocked(sqlite3* db, const std::vector<QRowLite>& rows, size_t& out_pos, std::string* err) {
    std::string cur_uid;
    if (!getCurrentUidLocked(db, cur_uid, err)) return false;
    size_t cur_idx = rows.size();
    for (size_t i = 0; i < rows.size(); ++i) {
        if (!cur_uid.empty() && rows[i].uid == cur_uid) { cur_idx = i; break; }
    }
    size_t pos = (cur_idx < rows.size()) ? cur_idx + 1 : 0;
    while (pos < rows.size() && rows[pos].origin == "play_next") ++pos;
    out_pos = pos;
    return true;
}

} // namespace

int64_t LibraryStore::addToQueue(int64_t track_id, const std::string& origin,
                                 std::string* err) {
    std::lock_guard<std::mutex> lk(mtx_);
    detail::clearErr(err);
    if (!db_) { detail::setSqliteErr(nullptr, err, "addToQueue"); return -1; }
    if (!isValidOrigin(origin)) {
        detail::setErr(err, "addToQueue: invalid origin '" + origin + "'");
        return -1;
    }
    detail::ScopedTx tx(db_, err);
    if (!tx.ok()) return -1;

    std::vector<QRowLite> rows;
    if (!loadQueueRowsLocked(db_, rows, err)) return -1;
    size_t pos = rows.size();
    if (origin == "play_next" && !playNextInsertPosLocked(db_, rows, pos, err)) return -1;

    int64_t id = insertQueueRowAtLocked(db_, track_id, origin, rows, pos, err);
    if (id < 0 || !tx.commit()) return -1;
    return id;
}

int64_t LibraryStore::insertToQueue(int64_t track_id, const std::string& origin,
                                    size_t index, std::string* err) {
    std::lock_guard<std::mutex> lk(mtx_);
    detail::clearErr(err);
    if (!db_) { detail::setSqliteErr(nullptr, err, "insertToQueue"); return -1; }
    if (!isValidOrigin(origin)) {
        detail::setErr(err, "insertToQueue: invalid origin '" + origin + "'");
        return -1;
    }
    detail::ScopedTx tx(db_, err);
    if (!tx.ok()) return -1;

    std::vector<QRowLite> rows;
    if (!loadQueueRowsLocked(db_, rows, err)) return -1;
    if (index > rows.size()) index = rows.size();
    int64_t id = insertQueueRowAtLocked(db_, track_id, origin, rows, index, err);
    if (id < 0 || !tx.commit()) return -1;
    return id;
}

bool LibraryStore::moveQueueItem(const std::string& entry_uid, size_t new_index,
                                 std::string* err) {
    std::lock_guard<std::mutex> lk(mtx_);
    detail::clearErr(err);
    if (!db_) { detail::setSqliteErr(nullptr, err, "moveQueueItem"); return false; }

    std::vector<QRowLite> rows;
    if (!loadQueueRowsLocked(db_, rows, err)) return false;
    if (rows.empty()) {
        detail::setErr(err, "moveQueueItem: queue is empty");
        return false;
    }
    size_t cur_idx = rows.size();
    for (size_t i = 0; i < rows.size(); ++i) {
        if (rows[i].uid == entry_uid) { cur_idx = i; break; }
    }
    if (cur_idx == rows.size()) {
        detail::setErr(err, "moveQueueItem: uid not found in queue");
        return false;
    }
    if (new_index >= rows.size()) new_index = rows.size() - 1;
    if (new_index == cur_idx) return true;

    std::vector<QRowLite> final_rows = rows;
    QRowLite moved = final_rows[cur_idx];
    final_rows.erase(final_rows.begin() + static_cast<std::ptrdiff_t>(cur_idx));
    final_rows.insert(final_rows.begin() + static_cast<std::ptrdiff_t>(new_index), moved);

    std::vector<int64_t> others_keys;
    others_keys.reserve(final_rows.size() - 1);
    for (const auto& r : final_rows) {
        if (r.id != moved.id) others_keys.push_back(r.order_key);
    }
    OrderKeyPlan plan = planMoveOrderKey(others_keys, new_index);

    detail::ScopedTx tx(db_, err);
    if (!tx.ok()) return false;
    if (!plan.need_rebalance) {
        detail::Stmt u(db_, "UPDATE play_queue SET order_key = ? WHERE id = ?;");
        if (!u.valid()) {
            detail::setSqliteErr(db_, err, "moveQueueItem update prepare", u.lastError());
            return false;
        }
        u.bind(1, plan.single_key);
        u.bind(2, moved.id);
        if (!u.exec()) {
            detail::setSqliteErr(db_, err, "moveQueueItem update step", u.lastError());
            return false;
        }
    } else {
        detail::Stmt u(db_, "UPDATE play_queue SET order_key = ? WHERE id = ?;");
        if (!u.valid()) {
            detail::setSqliteErr(db_, err, "moveQueueItem rebalance prepare", u.lastError());
            return false;
        }
        for (size_t i = 0; i < final_rows.size(); ++i) {
            u.reset();
            u.bind(1, plan.all_keys[i]);
            u.bind(2, final_rows[i].id);
            if (!u.exec()) {
                detail::setSqliteErr(db_, err, "moveQueueItem rebalance step", u.lastError());
                return false;
            }
        }
    }
    return tx.commit();
}

bool LibraryStore::addContextBatch(const std::vector<int64_t>& track_ids, std::string* err) {
    std::lock_guard<std::mutex> lk(mtx_);
    detail::clearErr(err);
    if (!db_) { detail::setSqliteErr(nullptr, err, "addContextBatch"); return false; }

    detail::ScopedTx tx(db_, err);
    if (!tx.ok()) return false;

    // 先校验所有 track_id，不存在则直接失败（tx 析构回滚，旧 context 不动）
    for (int64_t tid : track_ids) {
        std::string fn;
        bool exists = false;
        if (!trackExistsAndFileNameLocked(db_, tid, fn, exists, err)) return false;
        if (!exists) {
            detail::setErr(err, "addContextBatch: a track_id does not exist in tracks");
            return false;
        }
    }

    {
        detail::Stmt d(db_, "DELETE FROM play_queue WHERE origin IN ('context', 'shuffle');");
        if (!d.valid() || !d.exec()) {
            detail::setSqliteErr(db_, err, "addContextBatch delete old context", d.lastError());
            return false;
        }
    }
    if (!clearDanglingCurrentLocked(db_, err)) return false;

    std::vector<QRowLite> rows;
    if (!loadQueueRowsLocked(db_, rows, err)) return false;
    size_t pos = 0;
    if (!track_ids.empty() && !playNextInsertPosLocked(db_, rows, pos, err)) return false;

    // 整批插入前先把剩余队列行规范化为 65536 等间距，保证整批 context 顺序干净且后续 play_next 有足够间隙
    if (!track_ids.empty()) {
        detail::Stmt u(db_, "UPDATE play_queue SET order_key = ? WHERE id = ?;");
        if (!u.valid()) {
            detail::setSqliteErr(db_, err, "addContextBatch normalize prepare", u.lastError());
            return false;
        }
        for (size_t i = 0; i < rows.size(); ++i) {
            rows[i].order_key = static_cast<int64_t>(i + 1) * kOrderKeyStep;
            u.reset();
            u.bind(1, rows[i].order_key);
            u.bind(2, rows[i].id);
            if (!u.exec()) {
                detail::setSqliteErr(db_, err, "addContextBatch normalize step", u.lastError());
                return false;
            }
        }
        size_t at = pos;
        for (int64_t tid : track_ids) {
            int64_t id = insertQueueRowAtLocked(db_, tid, "context", rows, at, err);
            if (id < 0) return false;
            ++at;
        }
    }
    return tx.commit();
}

bool LibraryStore::clearContextQueue(std::string* err) {
    std::lock_guard<std::mutex> lk(mtx_);
    detail::clearErr(err);
    if (!db_) { detail::setSqliteErr(nullptr, err, "clearContextQueue"); return false; }

    detail::ScopedTx tx(db_, err);
    if (!tx.ok()) return false;
    {
        detail::Stmt d(db_, "DELETE FROM play_queue WHERE origin = 'context';");
        if (!d.valid() || !d.exec()) {
            detail::setSqliteErr(db_, err, "clearContextQueue delete", d.lastError());
            return false;
        }
    }
    if (!clearDanglingCurrentLocked(db_, err)) return false;
    return tx.commit();
}

bool LibraryStore::shuffleContextQueue(std::string* err) {
    std::lock_guard<std::mutex> lk(mtx_);
    detail::clearErr(err);
    if (!db_) { detail::setSqliteErr(nullptr, err, "shuffleContextQueue"); return false; }

    std::vector<QRowLite> rows;
    if (!loadQueueRowsLocked(db_, rows, err)) return false;

    std::vector<size_t> slots;
    std::vector<QRowLite> ctx_rows;
    for (size_t i = 0; i < rows.size(); ++i) {
        if (rows[i].origin == "context" || rows[i].origin == "shuffle") {
            slots.push_back(i);
            ctx_rows.push_back(rows[i]);
        }
    }
    if (slots.empty()) return true;

    static std::mt19937_64 rng{std::random_device{}()};
    std::shuffle(ctx_rows.begin(), ctx_rows.end(), rng);

    detail::ScopedTx tx(db_, err);
    if (!tx.ok()) return false;
    detail::Stmt u(db_, "UPDATE play_queue SET order_key = ?, origin = 'shuffle' WHERE id = ?;");
    if (!u.valid()) {
        detail::setSqliteErr(db_, err, "shuffleContextQueue update prepare", u.lastError());
        return false;
    }
    for (size_t k = 0; k < slots.size(); ++k) {
        u.reset();
        u.bind(1, rows[slots[k]].order_key);
        u.bind(2, ctx_rows[k].id);
        if (!u.exec()) {
            detail::setSqliteErr(db_, err, "shuffleContextQueue update step", u.lastError());
            return false;
        }
    }
    return tx.commit();
}

bool LibraryStore::unshuffleQueue(const std::string& restore_origin, std::string* err) {
    std::lock_guard<std::mutex> lk(mtx_);
    detail::clearErr(err);
    if (!db_) { detail::setSqliteErr(nullptr, err, "unshuffleQueue"); return false; }
    if (restore_origin != "context" && restore_origin != "user") {
        detail::setErr(err, "unshuffleQueue: restore_origin must be 'context' or 'user'");
        return false;
    }
    detail::ScopedTx tx(db_, err);
    if (!tx.ok()) return false;
    detail::Stmt u(db_, "UPDATE play_queue SET origin = ? WHERE origin = 'shuffle';");
    if (!u.valid()) {
        detail::setSqliteErr(db_, err, "unshuffleQueue update prepare", u.lastError());
        return false;
    }
    u.bind(1, restore_origin);
    if (!u.exec()) {
        detail::setSqliteErr(db_, err, "unshuffleQueue step", u.lastError());
        return false;
    }
    return tx.commit();
}

bool LibraryStore::advanceQueueCurrent(std::string* err) {
    std::lock_guard<std::mutex> lk(mtx_);
    detail::clearErr(err);
    if (!db_) { detail::setSqliteErr(nullptr, err, "advanceQueueCurrent"); return false; }

    std::vector<QRowLite> rows;
    if (!loadQueueRowsLocked(db_, rows, err)) return false;
    std::string cur_uid;
    if (!getCurrentUidLocked(db_, cur_uid, err)) return false;

    size_t cur_idx = rows.size();
    for (size_t i = 0; i < rows.size(); ++i) {
        if (!cur_uid.empty() && rows[i].uid == cur_uid) { cur_idx = i; break; }
    }
    if (cur_idx == rows.size()) {
        detail::setErr(err, "advanceQueueCurrent: no valid current item");
        return false;
    }

    detail::ScopedTx tx(db_, err);
    if (!tx.ok()) return false;
    if (rows[cur_idx].origin == "play_next") {
        detail::Stmt d(db_, "DELETE FROM play_queue WHERE id = ?;");
        if (!d.valid()) {
            detail::setSqliteErr(db_, err, "advanceQueueCurrent delete prepare", d.lastError());
            return false;
        }
        d.bind(1, rows[cur_idx].id);
        if (!d.exec()) {
            detail::setSqliteErr(db_, err, "advanceQueueCurrent delete step", d.lastError());
            return false;
        }
    }
    if (cur_idx + 1 < rows.size()) {
        if (!setCurrentUidLocked(db_, rows[cur_idx + 1].uid, err)) return false;
    } else {
        if (!clearQueueCurrentLocked(db_, err)) return false;
    }
    return tx.commit();
}

std::vector<PlayQueueItem> LibraryStore::getQueueItems(std::string* err) {
    std::lock_guard<std::mutex> lk(mtx_);
    detail::clearErr(err);
    std::vector<PlayQueueItem> out;
    if (!db_) { detail::setSqliteErr(nullptr, err, "getQueueItems"); return out; }

    detail::Stmt stmt(db_,
        "SELECT q.id, q.uid, q.order_key, COALESCE(q.track_id, -1), "
        "  q.origin, q.added_at, "
        "  COALESCE(t.title, ''), COALESCE(ar.name, ''), "
        "  COALESCE(al.title, ''), COALESCE(t.duration_ms, 0), "
        "  COALESCE(t.has_local_file, 0), "
        "  COALESCE((SELECT tf.file_path FROM track_files tf "
        "            WHERE tf.track_id = q.track_id AND tf.present = 1 "
        "            ORDER BY tf.file_path LIMIT 1), ''), "
        "  COALESCE(q.file_name, '') "
        "FROM play_queue q "
        "LEFT JOIN tracks t ON t.id = q.track_id "
        "LEFT JOIN artists ar ON ar.id = t.primary_artist_id "
        "LEFT JOIN albums al ON al.id = t.album_id "
        "ORDER BY q.order_key, q.id;");
    if (!stmt.valid()) {
        detail::setSqliteErr(db_, err, "getQueueItems prepare", stmt.lastError());
        return out;
    }
    while (stmt.step()) {
        PlayQueueItem r;
        r.id = stmt.colInt64(0);
        r.uid = stmt.colText(1);
        r.order_key = stmt.colInt64(2);
        r.track_id = stmt.colInt64(3);
        r.origin = stmt.colText(4);
        r.added_at = stmt.colInt64(5);
        r.title = stmt.colText(6);
        r.artist_name = stmt.colText(7);
        r.album_title = stmt.colText(8);
        r.duration_ms = stmt.colInt64(9);
        r.has_local_file = static_cast<int>(stmt.colInt64(10));
        r.file_path = stmt.colText(11);
        r.file_name = stmt.colText(12);
        out.push_back(std::move(r));
    }
    if (stmt.hasError()) {
        detail::setSqliteErr(db_, err, "getQueueItems step", stmt.lastError());
        out.clear();
    }
    return out;
}

bool LibraryStore::removeFromQueue(const std::string& entry_uid, std::string* err) {
    std::lock_guard<std::mutex> lk(mtx_);
    detail::clearErr(err);
    if (!db_) { detail::setSqliteErr(nullptr, err, "removeFromQueue"); return false; }
    if (entry_uid.empty()) return true;

    detail::ScopedTx tx(db_, err);
    if (!tx.ok()) return false;
    {
        detail::Stmt q(db_, "DELETE FROM play_queue WHERE uid = ?;");
        if (!q.valid()) {
            detail::setSqliteErr(db_, err, "removeFromQueue queue prepare", q.lastError());
            return false;
        }
        q.bind(1, entry_uid);
        if (!q.exec()) {
            detail::setSqliteErr(db_, err, "removeFromQueue queue step", q.lastError());
            return false;
        }
    }
    {
        detail::Stmt m(db_,
            "DELETE FROM play_queue_meta WHERE key = 'current' AND value = ?;");
        if (!m.valid()) {
            detail::setSqliteErr(db_, err, "removeFromQueue meta prepare", m.lastError());
            return false;
        }
        m.bind(1, entry_uid);
        if (!m.exec()) {
            detail::setSqliteErr(db_, err, "removeFromQueue meta step", m.lastError());
            return false;
        }
    }
    return tx.commit();
}

bool LibraryStore::clearQueue(std::string* err) {
    std::lock_guard<std::mutex> lk(mtx_);
    detail::clearErr(err);
    if (!db_) { detail::setSqliteErr(nullptr, err, "clearQueue"); return false; }

    detail::ScopedTx tx(db_, err);
    if (!tx.ok()) return false;
    {
        detail::Stmt q(db_, "DELETE FROM play_queue;");
        if (!q.valid() || !q.exec()) {
            detail::setSqliteErr(db_, err, "clearQueue play_queue", q.lastError());
            return false;
        }
    }
    if (!clearQueueCurrentLocked(db_, err)) return false;
    return tx.commit();
}

bool LibraryStore::setQueueCurrent(const std::string& entry_uid, int64_t position_ms,
                                   std::string* err) {
    std::lock_guard<std::mutex> lk(mtx_);
    detail::clearErr(err);
    if (!db_) { detail::setSqliteErr(nullptr, err, "setQueueCurrent"); return false; }

    if (entry_uid.empty()) {
        // 直接调锁内辅助函数，不能调 public clearQueueCurrent()（非递归 mutex 会重入死锁）
        return clearQueueCurrentLocked(db_, err);
    }
    if (position_ms < 0) {
        detail::setErr(err, "setQueueCurrent: position_ms must be >= 0");
        return false;
    }

    detail::Stmt stmt(db_,
        "INSERT OR REPLACE INTO play_queue_meta(key, value, position_ms) "
        "VALUES ('current', ?, ?);");
    if (!stmt.valid()) {
        detail::setSqliteErr(db_, err, "setQueueCurrent prepare", stmt.lastError());
        return false;
    }
    stmt.bind(1, entry_uid);
    stmt.bind(2, position_ms);
    if (!stmt.exec()) {
        detail::setSqliteErr(db_, err, "setQueueCurrent step", stmt.lastError());
        return false;
    }
    return true;
}

bool LibraryStore::clearQueueCurrent(std::string* err) {
    std::lock_guard<std::mutex> lk(mtx_);
    detail::clearErr(err);
    if (!db_) { detail::setSqliteErr(nullptr, err, "clearQueueCurrent"); return false; }
    return clearQueueCurrentLocked(db_, err);
}

PlayQueueCurrent LibraryStore::getQueueCurrent(std::string* err) {
    std::lock_guard<std::mutex> lk(mtx_);
    detail::clearErr(err);
    PlayQueueCurrent out;
    if (!db_) { detail::setSqliteErr(nullptr, err, "getQueueCurrent"); return out; }

    detail::Stmt stmt(db_,
        "SELECT value, position_ms FROM play_queue_meta WHERE key = 'current';");
    if (!stmt.valid()) {
        detail::setSqliteErr(db_, err, "getQueueCurrent prepare", stmt.lastError());
        return out;
    }
    if (stmt.step()) {
        out.uid = stmt.colText(0);
        out.position_ms = stmt.colInt64(1);
    } else if (stmt.hasError()) {
        detail::setSqliteErr(db_, err, "getQueueCurrent step", stmt.lastError());
    }
    return out;
}

} // namespace core::library
