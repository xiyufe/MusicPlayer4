#include <doctest.h>
#include <sqlite3.h>
#include <cstdio>
#include <filesystem>
#include <chrono>

#include "library/library_store.h"

using namespace core::library;

namespace {

int64_t makeTrack(LibraryStore& s, const char* fp, const char* title) {
    TrackInsertParams p{};
    p.fingerprint = fp;
    p.title = title;
    p.title_sort = "1x";
    p.artist_sort = "";
    p.album_sort = "";
    p.title_search = title;
    p.artist_search = "";
    p.album_search = "";
    p.duration_ms = 1000;
    p.added_at = 100;
    return s.insertTrack(p);
}

} // namespace

TEST_CASE("queue: empty at start") {
    LibraryStore s;
    REQUIRE(s.open(":memory:") == StoreError::Ok);

    CHECK(s.getQueueItems().empty());
    auto cur = s.getQueueCurrent();
    CHECK(cur.uid.empty());
    CHECK(cur.position_ms == 0);
}

TEST_CASE("queue: user appends and play_next inserts after current") {
    LibraryStore s;
    REQUIRE(s.open(":memory:") == StoreError::Ok);
    int64_t t1 = makeTrack(s, "fp-q1", "Song 1");
    int64_t t2 = makeTrack(s, "fp-q2", "Song 2");
    int64_t t3 = makeTrack(s, "fp-q3", "Song 3");

    auto id1 = s.addToQueue(t1, "user");
    auto id2 = s.addToQueue(t2, "play_next");
    auto id3 = s.addToQueue(t3, "play_next");
    CHECK(id1 > 0);
    CHECK(id2 > 0);
    CHECK(id3 > 0);

    // 无 current 时 play_next 插到队首 play_next 段末尾（FIFO）：t2, t3 在 t1 前
    auto items = s.getQueueItems();
    REQUIRE(items.size() == 3);
    CHECK(items[0].track_id == t2);
    CHECK(items[0].origin == "play_next");
    CHECK(items[1].track_id == t3);
    CHECK(items[1].origin == "play_next");
    CHECK(items[2].track_id == t1);
    CHECK(items[2].origin == "user");
    CHECK(items[0].order_key < items[1].order_key);
    CHECK(items[1].order_key < items[2].order_key);

    // 标题从 tracks 展开
    CHECK(items[2].title == "Song 1");
    CHECK(items[0].title == "Song 2");
}

TEST_CASE("queue: duplicate track_id allowed in same queue") {
    LibraryStore s;
    REQUIRE(s.open(":memory:") == StoreError::Ok);
    int64_t t1 = makeTrack(s, "fp-dup", "Song");

    s.addToQueue(t1, "user");
    s.addToQueue(t1, "user");
    auto items = s.getQueueItems();
    REQUIRE(items.size() == 2);
    CHECK(items[0].track_id == t1);
    CHECK(items[1].track_id == t1);
    CHECK(items[0].uid != items[1].uid);
}

TEST_CASE("queue: invalid origin is rejected") {
    LibraryStore s;
    REQUIRE(s.open(":memory:") == StoreError::Ok);
    int64_t t1 = makeTrack(s, "fp-badorigin", "Song");

    CHECK(s.addToQueue(t1, "invalid_origin") == -1);
    CHECK(s.getQueueItems().empty());
}

TEST_CASE("queue: nonexistent track is rejected") {
    LibraryStore s;
    REQUIRE(s.open(":memory:") == StoreError::Ok);

    CHECK(s.addToQueue(999999, "user") == -1);
    CHECK(s.getQueueItems().empty());
}

TEST_CASE("queue: set/get current entry and position") {
    LibraryStore s;
    REQUIRE(s.open(":memory:") == StoreError::Ok);
    int64_t t1 = makeTrack(s, "fp-cur", "Song");

    s.addToQueue(t1, "user");
    auto items = s.getQueueItems();
    REQUIRE(items.size() == 1);

    s.setQueueCurrent(items[0].uid, 12345);
    auto cur = s.getQueueCurrent();
    CHECK(cur.uid == items[0].uid);
    CHECK(cur.position_ms == 12345);

    // 更新位置
    s.setQueueCurrent(items[0].uid, 67890);
    cur = s.getQueueCurrent();
    CHECK(cur.position_ms == 67890);

    // 清除
    s.clearQueueCurrent();
    cur = s.getQueueCurrent();
    CHECK(cur.uid.empty());
    CHECK(cur.position_ms == 0);
}

TEST_CASE("queue: removing current entry clears current too") {
    LibraryStore s;
    REQUIRE(s.open(":memory:") == StoreError::Ok);
    int64_t t1 = makeTrack(s, "fp-rmcur", "Song");

    s.addToQueue(t1, "user");
    auto items = s.getQueueItems();
    std::string uid = items[0].uid;
    s.setQueueCurrent(uid, 5000);
    REQUIRE_FALSE(s.getQueueCurrent().uid.empty());

    s.removeFromQueue(uid);
    CHECK(s.getQueueItems().empty());
    CHECK(s.getQueueCurrent().uid.empty());
}

TEST_CASE("queue: removing non-current entry keeps current") {
    LibraryStore s;
    REQUIRE(s.open(":memory:") == StoreError::Ok);
    int64_t t1 = makeTrack(s, "fp-a", "A");
    int64_t t2 = makeTrack(s, "fp-b", "B");

    s.addToQueue(t1, "user");
    s.addToQueue(t2, "user");
    auto items = s.getQueueItems();
    std::string uid_a = items[0].uid;
    std::string uid_b = items[1].uid;
    s.setQueueCurrent(uid_b, 3000);

    s.removeFromQueue(uid_a);
    items = s.getQueueItems();
    REQUIRE(items.size() == 1);
    CHECK(items[0].uid == uid_b);

    auto cur = s.getQueueCurrent();
    CHECK(cur.uid == uid_b);
    CHECK(cur.position_ms == 3000);
}

TEST_CASE("queue: clearQueue wipes all entries and current") {
    LibraryStore s;
    REQUIRE(s.open(":memory:") == StoreError::Ok);
    int64_t t1 = makeTrack(s, "fp-clear", "Song");

    s.addToQueue(t1, "user");
    auto items = s.getQueueItems();
    s.setQueueCurrent(items[0].uid, 1000);
    REQUIRE_FALSE(s.getQueueCurrent().uid.empty());

    s.clearQueue();
    CHECK(s.getQueueItems().empty());
    CHECK(s.getQueueCurrent().uid.empty());
}

TEST_CASE("queue: getQueueItems includes file_path") {
    LibraryStore s;
    REQUIRE(s.open(":memory:") == StoreError::Ok);

    TrackInsertParams p{};
    p.fingerprint = "fp-qfp";
    p.title = "Test Song";
    p.title_sort = "1test";
    p.artist_sort = "";
    p.album_sort = "";
    p.title_search = "test song";
    p.artist_search = "";
    p.album_search = "";
    p.duration_ms = 1000;
    p.added_at = 100;
    int64_t t1 = s.insertTrack(p);
    REQUIRE(t1 > 0);

    s.insertTrackFile(t1, "D:/music/test.mp3", "D:/music", "test.mp3",
                      4096, 1234567, 4096, 1234567, 2000000, 2000000);

    s.addToQueue(t1, "user");

    auto items = s.getQueueItems();
    REQUIRE(items.size() == 1);
    CHECK(items[0].file_path == "D:/music/test.mp3");
}

TEST_CASE("queue: setQueueCurrent empty string does not deadlock and returns bool/err") {
    LibraryStore s;
    REQUIRE(s.open(":memory:") == StoreError::Ok);
    int64_t t1 = makeTrack(s, "fp-q8-lock", "LockTest");
    REQUIRE(s.addToQueue(t1) > 0);
    auto items = s.getQueueItems();
    REQUIRE(items.size() == 1);

    std::string err = "stale";
    REQUIRE(s.setQueueCurrent(items[0].uid, 4321, &err));
    CHECK(err.empty());
    REQUIRE(s.getQueueCurrent().uid == items[0].uid);

    // 同线程传空 uid：旧实现会因重入非递归 mutex 永久卡死
    REQUIRE(s.setQueueCurrent("", 0, &err));
    CHECK(s.getQueueCurrent().uid.empty());
    CHECK(s.getQueueCurrent().position_ms == 0);

    // 负 position_ms 拒绝且保留旧值
    REQUIRE(s.setQueueCurrent(items[0].uid, 100, &err));
    err.clear();
    CHECK_FALSE(s.setQueueCurrent(items[0].uid, -5, &err));
    CHECK_FALSE(err.empty());
    CHECK(s.getQueueCurrent().position_ms == 100);
}

TEST_CASE("queue: file_name snapshot written and survives ON DELETE SET NULL") {
    const auto uniq = std::chrono::steady_clock::now().time_since_epoch().count();
    const std::string dbPath =
        (std::filesystem::temp_directory_path() / ("mpq8_" + std::to_string(uniq) + ".db")).string();
    struct Guard {
        std::string p;
        ~Guard() {
            std::remove(p.c_str());
            std::remove((p + "-wal").c_str());
            std::remove((p + "-shm").c_str());
        }
    } guard{dbPath};

    {
        LibraryStore s;
        REQUIRE(s.open(dbPath.c_str()) == StoreError::Ok);
        int64_t t1 = makeTrack(s, "fp-snap8", "SnapSong");
        std::string err;
        REQUIRE(s.insertTrackFile(t1, "D:/music/snap.mp3", "D:/music/", "snap.mp3",
                                  1000, 1, 1000, 1, 0, 100, &err) > 0);

        REQUIRE(s.addToQueue(t1, "user", &err) > 0);
        REQUIRE(err.empty());
        auto items = s.getQueueItems(&err);
        REQUIRE(items.size() == 1);
        CHECK(items[0].file_name == "snap.mp3");

        // 另一连接删除曲目 -> ON DELETE SET NULL，队列保留行与 file_name 快照
        sqlite3* raw = nullptr;
        REQUIRE(sqlite3_open(dbPath.c_str(), &raw) == SQLITE_OK);
        sqlite3_exec(raw, "PRAGMA foreign_keys = ON; PRAGMA busy_timeout = 5000;", nullptr, nullptr, nullptr);
        REQUIRE(sqlite3_exec(raw, "DELETE FROM track_files;", nullptr, nullptr, nullptr) == SQLITE_OK);
        REQUIRE(sqlite3_exec(raw, "DELETE FROM tracks;", nullptr, nullptr, nullptr) == SQLITE_OK);
        sqlite3_close(raw);

        items = s.getQueueItems(&err);
        REQUIRE(items.size() == 1);
        CHECK(items[0].track_id == -1);
        CHECK(items[0].file_name == "snap.mp3");
        CHECK(items[0].title.empty());
    }
}


namespace {

std::vector<int64_t> queueTrackIds(LibraryStore& s) {
    std::vector<int64_t> v;
    for (const auto& it : s.getQueueItems()) v.push_back(it.track_id);
    return v;
}

} // namespace

TEST_CASE("queue: play_next inserts FIFO after current play_next block and is consumed on advance") {
    LibraryStore s;
    REQUIRE(s.open(":memory:") == StoreError::Ok);
    std::vector<int64_t> t;
    for (int i = 0; i < 6; ++i) t.push_back(makeTrack(s, ("fp-r9-a" + std::to_string(i)).c_str(), "S"));

    // 无 current 时 addToQueue(play_next) 放队首 play_next 段末尾
    REQUIRE(s.addToQueue(t[0], "play_next") > 0);
    REQUIRE(s.addToQueue(t[1], "play_next") > 0);
    auto q = s.getQueueItems();
    REQUIRE(q.size() == 2);
    CHECK(q[0].track_id == t[0]);
    CHECK(q[1].track_id == t[1]);

    REQUIRE(s.addToQueue(t[2], "user") > 0);
    REQUIRE(s.addToQueue(t[3], "user") > 0);
    // 设当前项为 q[1]（uid 对应 t[1]），再插 play_next 应在它后面（t[0]、t[1] 之间连续 play_next 块末尾）
    REQUIRE(s.setQueueCurrent(q[1].uid, 5000));
    REQUIRE(s.addToQueue(t[4], "play_next") > 0);
    q = s.getQueueItems();
    std::vector<int64_t> expect1{t[0], t[1], t[4], t[2], t[3]};
    CHECK(queueTrackIds(s) == expect1);

    // current 目前是 t[1]（origin=play_next），前进时 t[1] 用完即弃删除，current 移到 t[4] 且 position_ms=0
    REQUIRE(s.advanceQueueCurrent());
    q = s.getQueueItems();
    std::vector<int64_t> expect2{t[0], t[4], t[2], t[3]};
    CHECK(queueTrackIds(s) == expect2);
    CHECK(s.getQueueCurrent().uid == q[1].uid);
    CHECK(s.getQueueCurrent().position_ms == 0);
}

TEST_CASE("queue: advance semantics from play_next and user, end of queue clears current") {
    LibraryStore s;
    REQUIRE(s.open(":memory:") == StoreError::Ok);
    int64_t a = makeTrack(s, "fp-r9-adv-a", "A");
    int64_t b = makeTrack(s, "fp-r9-adv-b", "B");
    int64_t c = makeTrack(s, "fp-r9-adv-c", "C");
    s.addToQueue(a, "user");
    auto q = s.getQueueItems();
    REQUIRE(q.size() == 1);
    REQUIRE(s.setQueueCurrent(q[0].uid, 12345));
    s.addToQueue(b, "play_next");
    s.addToQueue(c, "user");

    q = s.getQueueItems();
    REQUIRE(q.size() == 3);
    CHECK(q[1].track_id == b);
    // 当前为 a(user)：前进到 b，a 保留在队列，position_ms 归零
    REQUIRE(s.setQueueCurrent(q[0].uid, 12345));
    REQUIRE(s.advanceQueueCurrent());
    CHECK(s.getQueueCurrent().uid == q[1].uid);
    CHECK(s.getQueueCurrent().position_ms == 0);
    CHECK(s.getQueueItems().size() == 3);

    // 当前为 b(play_next)：前进到 c，b 被用完即弃删除
    REQUIRE(s.advanceQueueCurrent());
    q = s.getQueueItems();
    REQUIRE(q.size() == 2);
    CHECK(q[0].track_id == a);
    CHECK(q[1].track_id == c);
    CHECK(s.getQueueCurrent().uid == q[1].uid);

    // 末尾前进：清空 current，队列保留
    REQUIRE(s.advanceQueueCurrent());
    CHECK(s.getQueueCurrent().uid.empty());
    CHECK(s.getQueueItems().size() == 2);

    // 无 current 时 advance 返回 false 并写 err
    std::string err;
    CHECK_FALSE(s.advanceQueueCurrent(&err));
    CHECK_FALSE(err.empty());
}

TEST_CASE("queue: insertToQueue and moveQueueItem with rebalance and current following uid") {
    LibraryStore s;
    REQUIRE(s.open(":memory:") == StoreError::Ok);
    std::vector<int64_t> t;
    for (int i = 0; i < 30; ++i) t.push_back(makeTrack(s, ("fp-r9-mv" + std::to_string(i)).c_str(), "M"));

    for (int i = 0; i < 10; ++i) REQUIRE(s.addToQueue(t[i], "user") > 0);
    auto q0 = s.getQueueItems();
    std::string cur_uid = q0[5].uid;
    REQUIRE(s.setQueueCurrent(cur_uid, 777));

    // 把 index 0 移到末尾（new_index 传超大数夹取到末尾）
    REQUIRE(s.moveQueueItem(q0[0].uid, 9999));
    // 把 cur_uid 移到 index 0
    REQUIRE(s.moveQueueItem(cur_uid, 0));
    q0 = s.getQueueItems();
    CHECK(q0[0].uid == cur_uid);
    CHECK(s.getQueueCurrent().uid == cur_uid);
    CHECK(s.getQueueCurrent().position_ms == 777);

    // 反复在 index 1 与 2 之间插 60 次，制造微小间隙触发整队重排
    std::vector<int64_t> inserted;
    for (int i = 0; i < 60; ++i) {
        int64_t tid = t[10 + (i % 20)];
        // 用足够多不同 track_id 避免重复？队列允许同 track_id 重复，这里直接用 t[i%30]
        (void)tid;
        int64_t r = s.insertToQueue(t[i % 10], "context", 1);
        REQUIRE(r > 0);
        inserted.push_back(t[i % 10]);
    }
    auto items = s.getQueueItems();
    REQUIRE(items.size() == 10 + 60);
    for (size_t i = 1; i < items.size(); ++i) CHECK(items[i].order_key > items[i - 1].order_key);
    // 每个新插入都在 index=1，所以逆序排列在开头 cur_uid 之后：最后插的 t[9] 在最前
    for (size_t i = 0; i < inserted.size(); ++i) {
        CHECK(items[1 + i].track_id == inserted[inserted.size() - 1 - i]);
    }
    CHECK(items[0].uid == cur_uid);

    // 中间插到队首与非法 uid
    CHECK(s.insertToQueue(t[20], "user", 0) > 0);
    CHECK(s.getQueueItems()[0].track_id == t[20]);
    std::string err;
    CHECK_FALSE(s.moveQueueItem("no-such-uid", 0, &err));
    CHECK_FALSE(err.empty());
}

TEST_CASE("queue: context batch, clearContextQueue, shuffle/unshuffle origins") {
    LibraryStore s;
    REQUIRE(s.open(":memory:") == StoreError::Ok);
    std::vector<int64_t> t;
    for (int i = 0; i < 12; ++i) t.push_back(makeTrack(s, ("fp-r9-cb" + std::to_string(i)).c_str(), "C"));

    s.addToQueue(t[0], "user");
    auto init_q = s.getQueueItems();
    REQUIRE(init_q.size() == 1);
    REQUIRE(s.setQueueCurrent(init_q[0].uid)); // current = t[0] (user)
    s.addToQueue(t[1], "context");
    s.addToQueue(t[2], "play_next"); // 有 current=t[0]，插在 t[0] 后
    s.addToQueue(t[3], "context");

    // 换上下文：旧 context(t[1],t[3]) 整批撤掉，user(t[0])/play_next(t[2]) 保留；新批次插在当前项后的连续 play_next 段(t[2])之后
    REQUIRE(s.addContextBatch({t[4], t[5], t[6]}));
    auto q = s.getQueueItems();
    // 当前 t[0] 后面紧跟着 t[2](play_next)，然后新 context t[4],t[5],t[6]
    std::vector<int64_t> exp{t[0], t[2], t[4], t[5], t[6]};
    CHECK(queueTrackIds(s) == exp);
    for (size_t i = 2; i < 5; ++i) CHECK(q[i].origin == "context");

    // 非法 track_id 使整批回滚，旧 context 保留
    std::string err;
    CHECK_FALSE(s.addContextBatch({t[7], 999999}, &err));
    CHECK_FALSE(err.empty());
    CHECK(queueTrackIds(s) == exp);

    // shuffle：context 行变 shuffle 且 multiset 不变，user/play_next 位置与 origin 不动
    REQUIRE(s.shuffleContextQueue(&err));
    q = s.getQueueItems();
    CHECK((q[0].track_id == t[0] && q[0].origin == "user"));
    CHECK((q[1].track_id == t[2] && q[1].origin == "play_next"));
    std::vector<int64_t> ctx_part{q[2].track_id, q[3].track_id, q[4].track_id};
    for (size_t i = 2; i < 5; ++i) CHECK(q[i].origin == "shuffle");
    std::sort(ctx_part.begin(), ctx_part.end());
    std::vector<int64_t> exp_sorted{t[4], t[5], t[6]};
    std::sort(exp_sorted.begin(), exp_sorted.end());
    CHECK(ctx_part == exp_sorted);

    // unshuffle 非法目标拒绝；合法目标转回 context 或 user
    CHECK_FALSE(s.unshuffleQueue("play_next", &err));
    CHECK(s.unshuffleQueue("user", &err));
    q = s.getQueueItems();
    CHECK(q[0].origin == "user");
    for (size_t i = 2; i < 5; ++i) CHECK(q[i].origin == "user");

    // clearContextQueue 只清 context，不动 user/shuffle
    s.addToQueue(t[8], "context");
    REQUIRE(s.clearContextQueue(&err));
    for (const auto& r : s.getQueueItems()) CHECK(r.origin != "context");

    // addContextBatch({}) 清空 context 与 shuffle
    s.addToQueue(t[9], "context");
    REQUIRE(s.shuffleContextQueue(&err)); // 此时没有 context/shuffle，no-op
    s.addToQueue(t[10], "shuffle");
    REQUIRE(s.addContextBatch({}, &err));
    for (const auto& r : s.getQueueItems()) {
        CHECK(r.origin != "context");
        CHECK(r.origin != "shuffle");
    }
}
