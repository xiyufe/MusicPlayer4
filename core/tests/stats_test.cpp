#include <doctest.h>

#include "library/library_store.h"

using namespace core::library;

namespace {

// 插入一首歌。duration_ms 由参数指定（counted 判断依赖它）
int64_t makeTrack(LibraryStore& s, const char* fp, const char* title,
                  const char* work_key, int64_t duration_ms) {
    TrackInsertParams p{};
    p.fingerprint = fp;
    p.work_key = work_key;
    p.title = title;
    p.title_sort = "1x";
    p.artist_sort = "";
    p.album_sort = "";
    p.title_search = title;
    p.artist_search = "";
    p.album_search = "";
    p.duration_ms = duration_ms;
    p.added_at = 100;
    return s.insertTrack(p);
}

} // namespace

TEST_CASE("rating: get / set / clear") {
    LibraryStore s;
    REQUIRE(s.open(":memory:") == StoreError::Ok);

    // 没打过分 → 0
    CHECK(s.getTrackRating("artist\x1ftitle") == 0);

    // 打 4 星
    s.setTrackRating("artist\x1ftitle", 4);
    CHECK(s.getTrackRating("artist\x1ftitle") == 4);

    // 改 2 星
    s.setTrackRating("artist\x1ftitle", 2);
    CHECK(s.getTrackRating("artist\x1ftitle") == 2);

    // 清 0（一次带时间戳的写，不是删行）
    s.setTrackRating("artist\x1ftitle", 0);
    CHECK(s.getTrackRating("artist\x1ftitle") == 0);

    // 不同 work_key 独立
    s.setTrackRating("other\x1fsong", 5);
    CHECK(s.getTrackRating("artist\x1ftitle") == 0);
    CHECK(s.getTrackRating("other\x1fsong") == 5);

    // 越界静默忽略
    s.setTrackRating("bad\x1fkey", 6);
    CHECK(s.getTrackRating("bad\x1fkey") == 0);
    s.setTrackRating("bad\x1fkey", -1);
    CHECK(s.getTrackRating("bad\x1fkey") == 0);

    // 空 work_key 忽略
    s.setTrackRating("", 3);
    CHECK(s.getTrackRating("") == 0);
}

TEST_CASE("recordPlay: writes history + upserts stats") {
    LibraryStore s;
    REQUIRE(s.open(":memory:") == StoreError::Ok);

    int64_t t1 = makeTrack(s, "fp-1", "Song 1", "Artist\x1fSong 1", 200000);
    REQUIRE(t1 > 0);

    // 听过一半以上 → counted = 1
    s.recordPlay(t1, 150000);

    auto h = s.listPlayHistory();
    REQUIRE(h.size() == 1);
    CHECK(h[0].work_key == "Artist\x1fSong 1");
    CHECK(h[0].played_ms == 150000);
    CHECK(h[0].counted == 1);
    CHECK(h[0].title_snapshot == "Song 1");
    CHECK(h[0].device_id == "local");

    auto top = s.getTopPlayed();
    REQUIRE(top.size() == 1);
    CHECK(top[0].stats_key == "Artist\x1fSong 1");
    CHECK(top[0].play_count == 1);
    CHECK(top[0].total_played_ms == 150000);

    auto sum = s.getStatsSummary();
    CHECK(sum.total_plays == 1);
    CHECK(sum.total_played_ms == 150000);
    CHECK(sum.total_tracks == 1);
}

TEST_CASE("recordPlay: below 50% does not increment play_count but counts duration") {
    LibraryStore s;
    REQUIRE(s.open(":memory:") == StoreError::Ok);

    int64_t t1 = makeTrack(s, "fp-half", "Song", "A\x1fS", 200000);
    s.recordPlay(t1, 90000);   // 45%，不到一半

    auto h = s.listPlayHistory();
    REQUIRE(h.size() == 1);
    CHECK(h[0].counted == 0);

    auto top = s.getTopPlayed();
    CHECK(top.empty());   // play_count = 0，不进排行

    auto sum = s.getStatsSummary();
    CHECK(sum.total_plays == 0);
    CHECK(sum.total_played_ms == 90000);   // 时长还是算了
    CHECK(sum.total_tracks == 1);          // 曲目算（虽然 play_count 0）
}

TEST_CASE("recordPlay: accumulating same track accumulates stats") {
    LibraryStore s;
    REQUIRE(s.open(":memory:") == StoreError::Ok);
    int64_t t1 = makeTrack(s, "fp-acc", "Song", "A\x1fS", 100000);

    s.recordPlay(t1, 60000);   // counted
    s.recordPlay(t1, 40000);   // 不到一半
    s.recordPlay(t1, 70000);   // counted

    auto top = s.getTopPlayed();
    REQUIRE(top.size() == 1);
    CHECK(top[0].play_count == 2);          // 2 次 counted
    CHECK(top[0].total_played_ms == 170000); // 都算

    auto h = s.listPlayHistory();
    CHECK(h.size() == 3);
}

TEST_CASE("recordPlay: ignores bad inputs") {
    LibraryStore s;
    REQUIRE(s.open(":memory:") == StoreError::Ok);
    int64_t t1 = makeTrack(s, "fp-bad", "Song", "", 100000);  // 空 work_key

    s.recordPlay(t1, 50000);   // 空 work_key → 跳过
    CHECK(s.listPlayHistory().empty());

    s.recordPlay(999999, 50000);   // track 不存在 → 跳过
    CHECK(s.listPlayHistory().empty());

    int64_t t2 = makeTrack(s, "fp-bad2", "Song2", "A\x1fB", 100000);
    s.recordPlay(t2, 0);       // played_ms = 0 → 跳过
    s.recordPlay(t2, -10);     // 负数 → 跳过
    CHECK(s.listPlayHistory().empty());
}

TEST_CASE("recordPlay: multiple tracks and top-played ordering") {
    LibraryStore s;
    REQUIRE(s.open(":memory:") == StoreError::Ok);

    int64_t t1 = makeTrack(s, "fp-a", "A", "Artist\x1fA", 10000);
    int64_t t2 = makeTrack(s, "fp-b", "B", "Artist\x1fB", 10000);
    int64_t t3 = makeTrack(s, "fp-c", "C", "Artist\x1fC", 10000);

    s.recordPlay(t1, 8000);   // counted
    s.recordPlay(t2, 8000);   // counted
    s.recordPlay(t2, 8000);   // counted
    s.recordPlay(t2, 8000);   // counted (B 共 3 次)
    s.recordPlay(t3, 8000);   // counted
    s.recordPlay(t3, 8000);   // counted (C 共 2 次)
    // A 共 1 次，B 3，C 2 → B > C > A

    auto top = s.getTopPlayed();
    REQUIRE(top.size() == 3);
    CHECK(top[0].stats_key == "Artist\x1fB");
    CHECK(top[0].play_count == 3);
    CHECK(top[1].stats_key == "Artist\x1fC");
    CHECK(top[1].play_count == 2);
    CHECK(top[2].stats_key == "Artist\x1fA");
    CHECK(top[2].play_count == 1);

    auto sum = s.getStatsSummary();
    CHECK(sum.total_plays == 6);
    CHECK(sum.total_played_ms == 48000);
    CHECK(sum.total_tracks == 3);
}

TEST_CASE("playHistory pagination") {
    LibraryStore s;
    REQUIRE(s.open(":memory:") == StoreError::Ok);
    int64_t t1 = makeTrack(s, "fp-p", "Song", "A\x1fP", 10000);

    for (int i = 0; i < 15; ++i) s.recordPlay(t1, 5000);

    auto p1 = s.listPlayHistory(10, 0);
    CHECK(p1.size() == 10);

    auto p2 = s.listPlayHistory(10, 10);
    CHECK(p2.size() == 5);

    auto p3 = s.listPlayHistory(10, 20);
    CHECK(p3.empty());
}