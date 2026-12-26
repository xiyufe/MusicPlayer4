#include "doctest.h"
#include "smart_playlist.h"
#include "library_store.h"
#include "sort_key.h"
#include <filesystem>

#include <string>
#include <vector>

using namespace core::library;

namespace {

bool okComp(const std::string& json, CompiledSmartQuery& c) {
    std::string err;
    bool ok = compileSmartQuery(json, c, &err);
    INFO("json=" << json << " err=" << err);
    return ok;
}

bool badComp(const std::string& json) {
    CompiledSmartQuery c;
    std::string err;
    bool ok = compileSmartQuery(json, c, &err);
    return !ok && !err.empty() && c.whereSql.empty();
}

} // namespace

TEST_CASE("smart compiler: basic fields/operators whitelist and param binding") {
    CompiledSmartQuery c;
    // 文档 §1.15 原例（允许加 version:1）
    std::string docExample = R"({
      "version": 1,
      "all": [
        { "field": "genre",       "op": "is",      "value": "Rock" },
        { "field": "duration_ms", "op": "greater", "value": 180000 },
        { "any": [
            { "field": "play_count",   "op": "less", "value": 3 },
            { "field": "last_played",  "op": "before_days", "value": 90 }
        ]}
      ]
    })";
    REQUIRE(okComp(docExample, c));
    CHECK(c.needsStatsJoin);
    CHECK_FALSE(c.needsRatingJoin);
    CHECK(c.whereSql.find("Rock") == std::string::npos);   // 用户值绝不拼进 SQL
    CHECK(c.whereSql.find("180000") == std::string::npos);
    CHECK(c.params.size() == 4);
    CHECK(c.params[0].s.find("rock") != std::string::npos); // genre normalized_name
    CHECK(c.params[1].i == 180000);
    CHECK(c.params[2].i == 3);

    // 全部 16 个字段的代表算子合法
    const char* good[] = {
        R"({"field":"title","op":"is","value":"abc"})",
        R"({"field":"title","op":"contains","value":"abc"})",
        R"({"field":"title","op":"starts","value":"abc"})",
        R"({"field":"artist","op":"is","value":"A"})",
        R"({"field":"artist","op":"contains","value":"A"})",
        R"({"field":"album","op":"is","value":"AL"})",
        R"({"field":"album","op":"contains","value":"AL"})",
        R"({"field":"genre","op":"contains","value":"rock"})",
        R"({"field":"year","op":"is","value":2000})",
        R"({"field":"year","op":"greater","value":1990})",
        R"({"field":"year","op":"less","value":2020})",
        R"({"field":"year","op":"between","value":[2000,2010]})",
        R"({"field":"duration_ms","op":"greater","value":1000})",
        R"({"field":"duration_ms","op":"less","value":900000})",
        R"({"field":"duration_ms","op":"between","value":[1,2]})",
        R"({"field":"bitrate","op":"greater","value":128000})",
        R"({"field":"sample_rate","op":"is","value":44100})",
        R"({"field":"codec","op":"is","value":"flac"})",
        R"({"field":"channels","op":"is","value":2})",
        R"({"field":"added_at","op":"within_days","value":7})",
        R"({"field":"added_at","op":"before_days","value":30})",
        R"({"field":"last_played","op":"within_days","value":7})",
        R"({"field":"last_played","op":"never","value":null})",
        R"({"field":"total_played_ms","op":"between","value":[0,1000]})",
        R"({"field":"rating","op":"is","value":5})",
        R"({"field":"is_missing","op":"is","value":true})"
    };
    for (const char* j : good) {
        REQUIRE(okComp(j, c));
        CHECK(c.params.size() <= 2);
    }

    // LIKE 通配符在智能列表值中也转义
    REQUIRE(okComp(R"({"field":"title","op":"contains","value":"100%_\\"})", c));
    REQUIRE(c.params.size() == 1);
    CHECK(c.params[0].s == "%100\\%\\_\\\\%");
}

TEST_CASE("smart compiler: rejects unknown fields/ops/keys, bad values, wrong types") {
    CHECK(badComp(R"({"field":"nonexistent","op":"is","value":1})"));
    CHECK(badComp(R"({"field":"title'; DROP TABLE tracks--","op":"is","value":1})"));
    CHECK(badComp(R"({"field":"duration_ms","op":"is","value":100})"));        // duration_ms 不允许 is
    CHECK(badComp(R"({"field":"codec","op":"contains","value":"mp"})"));       // codec 只允许 is
    CHECK(badComp(R"({"field":"is_missing","op":"is","value":1})"));           // 布尔字段必须 bool
    CHECK(badComp(R"({"field":"year","op":"is","value":"2000"})"));            // 整数字段不收字符串
    CHECK(badComp(R"({"field":"year","op":"is","value":2000.5})"));            // 非整数拒绝
    CHECK(badComp(R"({"field":"year","op":"between","value":[2000]})"));       // between 必须恰好 2 元数组
    CHECK(badComp(R"({"field":"added_at","op":"within_days","value":-1})"));   // 负数天数拒绝
    CHECK(badComp(R"({"field":"title","op":"is"})"));                          // 缺 value
    CHECK(badComp(R"({"field":"title","op":"is","value":"a","extra":1})"));    // 叶子未知字段拒绝
    CHECK(badComp(R"({"all":[],"not":{"field":"year","op":"is","value":1}})")); // 多逻辑键
    CHECK(badComp(R"({"all":[]})"));                                           // 空数组拒绝
    CHECK(badComp(R"({"any":[]})"));
    CHECK(badComp(R"({"not":42})"));
    CHECK(badComp(R"({"version":2,"all":[{"field":"year","op":"is","value":2000}]})")); // 不支持版本拒绝
    CHECK(badComp(R"({"version":"1","all":[{"field":"year","op":"is","value":2000}]})"));
    CHECK(badComp(R"({"all":[{"field":"year","op":"is","value":2000}],"version":1,"foo":1})"));
    CHECK(badComp(R"({"all":[{"field":"year","op":"is","value":2000}],"all":[{"field":"year","op":"is","value":2001}]})")); // 重复键
    CHECK(badComp("[{\"field\":\"year\",\"op\":\"is\",\"value\":2000}] trailing"));
    CHECK(badComp("{\"all\":[{\"field\":\"year\",\"op\":\"is\",\"value\":01}]}")); // JSON 前导零非法
}

TEST_CASE("smart compiler: injection values stay bound params and never in SQL") {
    CompiledSmartQuery c;
    const std::string payload = "Rock'); DROP TABLE tracks; --";
    std::string json = "{\"field\":\"codec\",\"op\":\"is\",\"value\":\"" + payload + "\"}";
    REQUIRE(okComp(json, c));
    CHECK(c.whereSql.find("DROP TABLE") == std::string::npos);
    REQUIRE(c.params.size() == 1);
    std::string low = payload;
    for (auto& ch : low) if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch + 32);
    CHECK(c.params[0].s == low); // codec 归一化为小写比较
}

TEST_CASE("smart compiler: depth 8 limit and 64 leaf limit") {
    // 根 all 下套 7 层 not 再挂叶子 = 深度 9（根=1，7 个 not 各占 1 层，叶子深度=9）→ 拒绝
    auto nest = [](int notCount) -> std::string {
        std::string s = R"({"field":"year","op":"is","value":2000})";
        for (int i = 0; i < notCount; ++i) s = "{\"not\":" + s + "}";
        return s;
    };
    CompiledSmartQuery c;
    // 单独 7 个 not + 叶子 = 8 层 → 通过
    CHECK(okComp(nest(7), c));
    // 8 个 not + 叶子 = 9 层 → 拒绝
    CHECK(badComp(nest(8)));

    // 64 个叶子合法，65 个拒绝
    std::string many = "{\"all\":[";
    for (int i = 0; i < 64; ++i) {
        if (i) many += ",";
        many += R"({"field":"channels","op":"is","value":2})";
    }
    many += "]}";
    CHECK(okComp(many, c));
    CHECK(c.params.size() == 64);

    std::string many65 = "{\"all\":[";
    for (int i = 0; i < 65; ++i) {
        if (i) many65 += ",";
        many65 += R"({"field":"channels","op":"is","value":2})";
    }
    many65 += "]}";
    CHECK(badComp(many65));
}

namespace {
std::string lowerAscii(std::string s) {
    for (auto& c : s) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return s;
}

int64_t makeSmartTestTrack(LibraryStore& st, const std::string& fp, const std::string& title,
                           const std::string& artistName, int year, int64_t addedAt,
                           const std::string& genreName, int64_t& outWorkKeyId) {
    (void)outWorkKeyId;
    std::string err;
    int64_t arId = st.findOrCreateArtist(artistName, makeSortKey(artistName), &err);
    TrackInsertParams p;
    p.fingerprint = fp;
    p.work_key = makeWorkKey(artistName, title, fp);
    p.primary_artist_id = arId;
    p.title = title;
    p.year = year;
    p.duration_ms = 200000;
    p.bitrate = 192000;
    p.codec = "mp3";
    p.channels = 2;
    p.sample_rate = 44100;
    p.added_at = addedAt;
    p.genre = genreName;
    p.title_sort = makeSortKey(title);
    p.artist_sort = makeSortKey(artistName);
    p.album_sort = "0";
    p.title_search = lowerAscii(title);
    p.artist_search = lowerAscii(artistName);
    p.album_search = "";
    int64_t tid = st.insertTrack(p, &err);
    if (tid < 0) return -1;
    if (!genreName.empty()) {
        int64_t gid = st.findOrCreateGenre(genreName, makeSortKey(genreName), normalizeName(genreName), &err);
        st.insertTrackGenre(tid, gid, 0, &err);
        if (genreName == "Rock") {
            int64_t gid2 = st.findOrCreateGenre("Indie", makeSortKey("Indie"), normalizeName("Indie"), &err);
            st.insertTrackGenre(tid, gid2, 1, &err);
        }
    }
    return tid;
}
} // namespace

TEST_CASE("smart playlist DB integration: compiled queries, joins, v_stats and CRUD") {
    LibraryStore s;
    REQUIRE(s.open(":memory:") == StoreError::Ok);
    std::string err;

    const int64_t nowMs = static_cast<int64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count());
    const int64_t day = 86400000LL;

    int64_t dummy = 0;
    // t1：老歌 Alpha Rock（2001，加入于 100 天前，genre Rock+Indie 两个，最近 2 天前播放过 1 次）
    int64_t t1 = makeSmartTestTrack(s, "fp-sm-1", "Alpha Rock", "Band A", 2001, nowMs - 100 * day, "Rock", dummy);
    // t2：新歌 Beta Pop（2024，加入于 2 天前，从未播放）
    int64_t t2 = makeSmartTestTrack(s, "fp-sm-2", "Beta Pop", "Singer B", 2024, nowMs - 2 * day, "Pop", dummy);
    // t3：中曲 Gamma Jazz（2015，加入于 50 天前，从未播放，5 星评分）
    int64_t t3 = makeSmartTestTrack(s, "fp-sm-3", "Gamma Jazz", "Band C", 2015, nowMs - 50 * day, "Jazz", dummy);
    REQUIRE(t1 > 0);
    REQUIRE(t2 > 0);
    REQUIRE(t3 > 0);

    auto wkOf = [](LibraryStore& st, int64_t tid, const std::string& title, const std::string& artist, const std::string& fp) {
        (void)st; (void)tid;
        return makeWorkKey(artist, title, fp);
    };
    std::string wk1 = wkOf(s, t1, "Alpha Rock", "Band A", "fp-sm-1");
    std::string wk3 = wkOf(s, t3, "Gamma Jazz", "Band C", "fp-sm-3");
    REQUIRE(s.recordPlay(t1, nowMs - 2 * day, 200000, &err));
    REQUIRE(s.setTrackRating(wk3, 5, &err));
    CHECK(s.getTrackRating(wk1, &err) == 0);

    // track_files：t1/t2 present=1，t3 被结算为缺席（is_missing=true）
    auto addTf = [&](int64_t tid, const std::string& folder, const std::string& fname) {
        int64_t fid = s.insertTrackFile(tid, folder + "/" + fname, folder, fname,
                                        1000, 100, 1000, 100, 100, nowMs, &err);
        REQUIRE(fid > 0);
    };
    addTf(t1, "D:/music", "a.mp3");
    addTf(t2, "D:/music", "b.mp3");
    addTf(t3, "D:/music", "c.mp3");
    REQUIRE(s.settleAbsentFiles({"D:/music/a.mp3", "D:/music/b.mp3"}, &err));

    // 1. genre is Rock：EXISTS 半连接，t1 挂了两个 genre 也只出一次
    auto rGenre = s.querySmartTracks(R"({"field":"genre","op":"is","value":"Rock"})", -1, 0, &err);
    REQUIRE(rGenre.size() == 1);
    CHECK(rGenre[0].id == t1);

    // 2. play_count is 0：从未播放过的 t2、t3（COALESCE 生效）
    auto rPc0 = s.querySmartTracks(R"({"field":"play_count","op":"is","value":0})", -1, 0, &err);
    CHECK(rPc0.size() == 2);

    // 3. last_played never 与 within_days / before_days
    auto rNever = s.querySmartTracks(R"({"field":"last_played","op":"never","value":null})", -1, 0, &err);
    CHECK(rNever.size() == 2);
    auto rRecentPlay = s.querySmartTracks(R"({"field":"last_played","op":"within_days","value":7})", -1, 0, &err);
    REQUIRE(rRecentPlay.size() == 1);
    CHECK(rRecentPlay[0].id == t1);
    auto rOldBefore = s.querySmartTracks(R"({"field":"last_played","op":"before_days","value":30})", -1, 0, &err);
    CHECK(rOldBefore.empty()); // t1 是 2 天前播的；从未播放的因 IS NOT NULL 不算

    // 4. added_at within_days / before_days
    auto rAdd7 = s.querySmartTracks(R"({"field":"added_at","op":"within_days","value":7})", -1, 0, &err);
    REQUIRE(rAdd7.size() == 1);
    CHECK(rAdd7[0].id == t2);
    auto rAdd90 = s.querySmartTracks(R"({"field":"added_at","op":"before_days","value":90})", -1, 0, &err);
    REQUIRE(rAdd90.size() == 1);
    CHECK(rAdd90[0].id == t1);

    // 5. rating 与 is_missing
    auto rRate5 = s.querySmartTracks(R"({"field":"rating","op":"is","value":5})", -1, 0, &err);
    REQUIRE(rRate5.size() == 1); CHECK(rRate5[0].id == t3);
    auto rRate0 = s.querySmartTracks(R"({"field":"rating","op":"is","value":0})", -1, 0, &err);
    CHECK(rRate0.size() == 2);
    auto rMiss = s.querySmartTracks(R"({"field":"is_missing","op":"is","value":true})", -1, 0, &err);
    REQUIRE(rMiss.size() == 1); CHECK(rMiss[0].id == t3);
    auto rNotMiss = s.querySmartTracks(R"({"field":"is_missing","op":"is","value":false})", -1, 0, &err);
    CHECK(rNotMiss.size() == 2);

    // 6. 文本大小写与注入安全
    auto rTitle = s.querySmartTracks(R"({"field":"title","op":"contains","value":"aLpHa"})", -1, 0, &err);
    REQUIRE(rTitle.size() == 1); CHECK(rTitle[0].id == t1);
    auto rInject = s.querySmartTracks(R"({"field":"title","op":"is","value":"' OR 1=1 --"})", -1, 0, &err);
    CHECK(rInject.empty());
    CHECK(s.listAllTracks().size() == 3); // tracks 表安然无恙

    // 7. 分页（limit/offset）
    auto rPage = s.querySmartTracks(R"({"all":[{"field":"year","op":"greater","value":1990}]})", 1, 1, &err);
    CHECK(rPage.size() == 1);

    // 8. CRUD：创建、查询、更新查询（合法生效、非法保留旧查询）、非法不入库
    int64_t pid = s.createSmartPlaylist("Rock & Recent", R"({"all":[{"field":"genre","op":"is","value":"Rock"},{"field":"added_at","op":"before_days","value":90}]})", "", &err);
    REQUIRE(pid > 0);
    auto pls = s.listPlaylists(&err);
    bool foundSmart = false;
    for (const auto& pl : pls) if (pl.id == pid && pl.kind == "smart") foundSmart = true;
    CHECK(foundSmart);

    auto qPid = s.querySmartPlaylist(pid, -1, 0, &err);
    REQUIRE(qPid.size() == 1); CHECK(qPid[0].id == t1);

    REQUIRE(s.setSmartPlaylistQuery(pid, R"({"field":"rating","op":"is","value":5})", &err));
    auto qPid2 = s.querySmartPlaylist(pid, -1, 0, &err);
    REQUIRE(qPid2.size() == 1); CHECK(qPid2[0].id == t3);

    CHECK_FALSE(s.setSmartPlaylistQuery(pid, R"({"field":"hacked","op":"is","value":1})", &err));
    CHECK_FALSE(err.empty()); err.clear();
    auto qPid3 = s.querySmartPlaylist(pid, -1, 0, &err);
    REQUIRE(qPid3.size() == 1); CHECK(qPid3[0].id == t3); // 旧查询仍生效

    CHECK(s.createSmartPlaylist("BadSmart", R"({"field":"nope","op":"is","value":1})", "", &err) == -1);
    CHECK_FALSE(err.empty()); err.clear();
    CHECK(s.listPlaylists(&err).size() == 1); // 失败的智能列表未入库

    int64_t manualPid = s.createPlaylist("Manual", "", &err);
    REQUIRE(manualPid > 0);
    CHECK(s.querySmartPlaylist(manualPid, -1, 0, &err).empty());
    CHECK_FALSE(err.empty()); err.clear();
    CHECK(s.querySmartPlaylist(99999, -1, 0, &err).empty());
    CHECK_FALSE(err.empty()); err.clear();
}
