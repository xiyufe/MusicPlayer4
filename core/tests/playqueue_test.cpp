#include <doctest.h>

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

TEST_CASE("queue: add to queue appends with origin and steps order_key") {
    LibraryStore s;
    REQUIRE(s.open(":memory:") == StoreError::Ok);
    int64_t t1 = makeTrack(s, "fp-q1", "Song 1");
    int64_t t2 = makeTrack(s, "fp-q2", "Song 2");

    auto id1 = s.addToQueue(t1, "user");
    auto id2 = s.addToQueue(t2, "play_next");
    CHECK(id1 > 0);
    CHECK(id2 > 0);

    auto items = s.getQueueItems();
    REQUIRE(items.size() == 2);
    CHECK(items[0].track_id == t1);
    CHECK(items[0].origin == "user");
    CHECK(items[0].order_key == 65536);
    CHECK(items[1].track_id == t2);
    CHECK(items[1].origin == "play_next");
    CHECK(items[1].order_key == 131072);

    // 标题从 tracks 展开
    CHECK(items[0].title == "Song 1");
    CHECK(items[1].title == "Song 2");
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