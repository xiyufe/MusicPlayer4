#include <doctest.h>
#include <ctime>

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
    REQUIRE(s.recordPlay(t1, 1700000000000LL, 150000));

    auto h = s.listPlayHistory();
    REQUIRE(h.size() == 1);
    CHECK(h[0].work_key == "Artist\x1fSong 1");
    CHECK(h[0].played_ms == 150000);
    CHECK(h[0].played_at == 1700000000000LL);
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
    CHECK(s.recordPlay(t1, 1700000001000LL, 90000));   // 45%，不到一半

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

    CHECK(s.recordPlay(t1, 1700000010000LL, 60000));   // counted
    CHECK(s.recordPlay(t1, 1700000020000LL, 40000));   // 不到一半
    CHECK(s.recordPlay(t1, 1700000030000LL, 70000));   // counted

    auto top = s.getTopPlayed();
    REQUIRE(top.size() == 1);
    CHECK(top[0].play_count == 2);          // 2 次 counted
    CHECK(top[0].total_played_ms == 170000); // 都算

    auto h = s.listPlayHistory();
    CHECK(h.size() == 3);
}

TEST_CASE("recordPlay: bad inputs return false with err; unknown work counts stats but excluded from top") {
    LibraryStore s;
    REQUIRE(s.open(":memory:") == StoreError::Ok);
    int64_t t1 = makeTrack(s, "fp-bad", "01", "", 100000);  // 空 work_key -> 兜底 未知\x1ffp-bad
    int64_t t2 = makeTrack(s, "fp-bad2", "Song2", "A\x1fB", 100000);

    std::string err;
    CHECK_FALSE(s.recordPlay(999999, 1700000000000LL, 50000, &err));
    CHECK_FALSE(err.empty());
    err.clear();
    CHECK_FALSE(s.recordPlay(t2, 1700000000000LL, 0, &err));
    CHECK_FALSE(err.empty());
    err.clear();
    CHECK_FALSE(s.recordPlay(t2, 1700000000000LL, -10, &err));
    CHECK_FALSE(err.empty());
    err.clear();
    CHECK_FALSE(s.recordPlay(t2, 0, 50000, &err));   // played_at_ms 非法
    CHECK_FALSE(err.empty());
    CHECK(s.listPlayHistory().empty());

    err = "stale";
    CHECK(s.recordPlay(t1, 1700000100000LL, 50000, &err));   // 未知作品正常记录
    CHECK(err.empty());
    CHECK(s.recordPlay(t2, 1700000200000LL, 80000, &err));   // 已知作品听 80%
    auto h = s.listPlayHistory();
    REQUIRE(h.size() == 2);
    CHECK(h[0].played_at == 1700000200000LL);   // played_at 精确等于传入起播时刻
    CHECK(h[1].played_at == 1700000100000LL);
    CHECK(h[1].work_key == std::string("未知\x1f") + "fp-bad");

    // 排行：未知作品即使听够 50% 也不进 getTopPlayed；已知作品进排行
    auto top = s.getTopPlayed();
    REQUIRE(top.size() == 1);
    CHECK(top[0].stats_key == std::string("A\x1fB"));

    // 汇总：未知作品的总次数/总时长/总曲数都算
    auto sum = s.getStatsSummary();
    CHECK(sum.total_plays == 2);
    CHECK(sum.total_played_ms == 130000);
    CHECK(sum.total_tracks == 2);
}

TEST_CASE("recordPlay: multiple tracks and top-played ordering") {
    LibraryStore s;
    REQUIRE(s.open(":memory:") == StoreError::Ok);

    int64_t t1 = makeTrack(s, "fp-a", "A", "Artist\x1fA", 10000);
    int64_t t2 = makeTrack(s, "fp-b", "B", "Artist\x1fB", 10000);
    int64_t t3 = makeTrack(s, "fp-c", "C", "Artist\x1fC", 10000);

    s.recordPlay(t1, 1700000000000LL, 8000);   // counted
    s.recordPlay(t2, 1700000001000LL, 8000);   // counted
    s.recordPlay(t2, 1700000002000LL, 8000);   // counted
    s.recordPlay(t2, 1700000003000LL, 8000);   // counted (B 共 3 次)
    s.recordPlay(t3, 1700000004000LL, 8000);   // counted
    s.recordPlay(t3, 1700000005000LL, 8000);   // counted (C 共 2 次)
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

    for (int i = 0; i < 15; ++i) CHECK(s.recordPlay(t1, 1700000000000LL + i * 1000, 5000));

    auto p1 = s.listPlayHistory(10, 0);
    CHECK(p1.size() == 10);

    auto p2 = s.listPlayHistory(10, 10);
    CHECK(p2.size() == 5);

    auto p3 = s.listPlayHistory(10, 20);
    CHECK(p3.empty());
}
TEST_CASE("calendar: local_day registration, queryPlayCalendar and listPlayHistoryByDay") {
    LibraryStore s;
    REQUIRE(s.open(":memory:") == StoreError::Ok);
    int64_t t1 = makeTrack(s, "fp-cal", "CalSong", "A\x1fC", 10000);

    // 构造本地时间 2026-03-15 23:50（跨午夜 20 分钟后到 2026-03-16 00:10）
    std::tm base{};
    base.tm_year = 2026 - 1900; base.tm_mon = 2; base.tm_mday = 15;
    base.tm_hour = 23; base.tm_min = 50; base.tm_isdst = -1;
    const int64_t day1Late = static_cast<int64_t>(std::mktime(&base)) * 1000;
    const int64_t day2Early = day1Late + 20 * 60 * 1000;

    int64_t d2From = 0, d2To = 0;
    REQUIRE(localDayRangeMs("2026-03-16", d2From, d2To));
    const int64_t day2Noon = (d2From + d2To) / 2;

    CHECK(localDayOf(day1Late) == "2026-03-15");
    CHECK(localDayOf(day2Early) == "2026-03-16");
    CHECK(localDayOf(day2Noon) == "2026-03-16");

    REQUIRE(s.recordPlay(t1, day1Late, 30000));
    REQUIRE(s.recordPlay(t1, day2Early, 60000));   // counted
    REQUIRE(s.recordPlay(t1, day2Noon, 120000));   // counted

    std::string err;
    auto cal = s.queryPlayCalendar(day1Late - 1000, d2To, &err);
    REQUIRE(cal.size() == 2);
    CHECK(err.empty());
    CHECK(cal[0].day == "2026-03-15");
    CHECK(cal[0].plays == 1);
    CHECK(cal[0].total_played_ms == 30000);
    CHECK(cal[1].day == "2026-03-16");
    CHECK(cal[1].plays == 2);
    CHECK(cal[1].total_played_ms == 180000);

    // 范围裁剪左闭右开：只到 2026-03-16 00:00 就只剩第一天
    int64_t d1From = 0, d1To = 0;
    REQUIRE(localDayRangeMs("2026-03-15", d1From, d1To));
    CHECK(d1To == d2From);
    auto only1 = s.queryPlayCalendar(d1From, d1To, &err);
    REQUIRE(only1.size() == 1);
    CHECK(only1[0].day == "2026-03-15");

    // 空区间不报错返回空
    CHECK(s.queryPlayCalendar(d2From, d2From, &err).empty());
    CHECK(err.empty());

    // 当天明细按 played_at DESC
    auto rows = s.listPlayHistoryByDay("2026-03-16", -1, 0, &err);
    REQUIRE(rows.size() == 2);
    CHECK(err.empty());
    CHECK(rows[0].played_at == day2Noon);
    CHECK(rows[1].played_at == day2Early);

    auto paged = s.listPlayHistoryByDay("2026-03-16", 1, 1, &err);
    REQUIRE(paged.size() == 1);
    CHECK(paged[0].played_at == day2Early);

    // 非法日期返回 false/空 vector 并写 err
    int64_t x = 0, y = 0;
    CHECK_FALSE(localDayRangeMs("2026-02-31", x, y));
    CHECK_FALSE(localDayRangeMs("2026-13-01", x, y));
    CHECK(s.listPlayHistoryByDay("not-a-date", -1, 0, &err).empty());
    CHECK_FALSE(err.empty());
}


TEST_CASE("query: playlist/stats leftover methods report SQL errors via err") {
    LibraryStore s;  // 未 open
    std::string err;

    CHECK(s.createPlaylist("x", "", &err) == -1);
    CHECK_FALSE(err.empty()); err.clear();

    CHECK_FALSE(s.deletePlaylist(1, &err));
    CHECK_FALSE(err.empty()); err.clear();

    CHECK_FALSE(s.renamePlaylist(1, "new", &err));
    CHECK_FALSE(err.empty()); err.clear();
    // 空名按契约仍是合法 no-op（但 db 未打开仍报错）
    CHECK_FALSE(s.renamePlaylist(1, "", &err));
    CHECK_FALSE(err.empty()); err.clear();

    CHECK(s.listPlaylists(&err).empty());
    CHECK_FALSE(err.empty()); err.clear();
    CHECK(s.listPlaylistItems(1, &err).empty());
    CHECK_FALSE(err.empty()); err.clear();
    CHECK_FALSE(s.removePlaylistItem(1, &err));
    CHECK_FALSE(err.empty()); err.clear();
    CHECK_FALSE(s.setPlaylistItemTrackId(1, 1, &err));
    CHECK_FALSE(err.empty()); err.clear();

    CHECK(s.getTrackRating("wk", &err) == 0);
    CHECK_FALSE(err.empty()); err.clear();
    CHECK_FALSE(s.setTrackRating("wk", 3, &err));
    CHECK_FALSE(err.empty()); err.clear();
    CHECK(s.listPlayHistory(10, 0, &err).empty());
    CHECK_FALSE(err.empty()); err.clear();
    CHECK(s.getTopPlayed(10, &err).empty());
    CHECK_FALSE(err.empty()); err.clear();
    CHECK(s.getStatsSummary(&err).total_tracks == 0);
    CHECK_FALSE(err.empty()); err.clear();

    // 打开正常库后参数校验与空结果不报错
    REQUIRE(s.open(":memory:") == StoreError::Ok);
    CHECK(s.renamePlaylist(123, "", &err));
    CHECK(err.empty());
    CHECK_FALSE(s.setTrackRating("wk", 6, &err));
    CHECK_FALSE(err.empty()); err.clear();
    CHECK(s.listPlayHistory(0, 0, &err).empty());
    CHECK(err.empty());
    CHECK(s.getTrackRating("", &err) == 0);
    CHECK(err.empty());
}
