#include <cctype>
#include <doctest.h>

#include "library/library_store.h"
#include "library/scanner.h"
#include "library/path_utils.h"

#include <ctime>
#include <filesystem>
#include <string>

using namespace core::library;
namespace fs = std::filesystem;

namespace {

fs::path fromUtf8(const std::string& s) {
    return fs::path(std::u8string(
        reinterpret_cast<const char8_t*>(s.data()), s.size()));
}

std::string toUtf8(const fs::path& p) {
    auto u8 = p.u8string();
    return std::string(u8.begin(), u8.end());
}

std::string dataFile(const char* name) {
    fs::path p = fs::path("core") / "tests" / "data" / name;
    if (!fs::exists(p)) return "";
    return toUtf8(p);
}

fs::path makeTempDir(const char* stem) {
    auto p = fs::temp_directory_path() / (std::string(stem) + "_" +
        std::to_string(static_cast<long long>(std::time(nullptr))));
    fs::create_directories(p);
    return p;
}

void copyFile(const std::string& src, const fs::path& dst) {
    fs::copy_file(fromUtf8(src), dst, fs::copy_options::overwrite_existing);
}

void removeTempDir(const fs::path& p) {
    std::error_code ec;
    fs::remove_all(p, ec);
}

} // namespace

// 通过公开唯一入口 LibraryScanner::scanLibrary 扫描单根（登记到 library_folders）
ScanStats scanViaLibrary(LibraryStore& s, const std::string& dir) {
    std::string n = normalizePath(dir);
    s.upsertLibraryFolder(n, true);
    return LibraryScanner::scanLibrary(s);
}

TEST_CASE("query: empty library returns empty lists") {
    LibraryStore s;
    REQUIRE(s.open(":memory:") == StoreError::Ok);

    CHECK(s.listAlbums().empty());
    CHECK(s.listArtists().empty());
    CHECK(s.listTracksByAlbum(1).empty());
    CHECK(s.listTracksByArtist(1).empty());
    CHECK(s.searchTracks("test").empty());
    CHECK_FALSE(s.getTrackById(1).has_value());
}

TEST_CASE("query: after scanning tagged.mp3, listAlbums has one album") {
    std::string tagged = dataFile("tagged.mp3");
    if (tagged.empty()) { MESSAGE("skip: tagged.mp3 not found"); return; }

    LibraryStore s;
    REQUIRE(s.open(":memory:") == StoreError::Ok);

    auto dir = makeTempDir("query_album");
    copyFile(tagged, dir / "song.mp3");
    scanViaLibrary(s, toUtf8(dir));

    auto albums = s.listAlbums();
    REQUIRE(albums.size() == 1);
    CHECK(albums[0].title == "Test Album");
    CHECK(albums[0].artist_name == "Test Artist");   // 兜底成主艺术家
    CHECK(albums[0].track_count == 1);

    // 专辑下的曲目
    auto tracks = s.listTracksByAlbum(albums[0].id);
    REQUIRE(tracks.size() == 1);
    CHECK(tracks[0].title == "Test Title");
    CHECK(tracks[0].artist_name == "Test Artist");
    CHECK(tracks[0].album_title == "Test Album");
    CHECK(tracks[0].codec == "mp3");
    CHECK(tracks[0].has_local_file == 1);
    CHECK_FALSE(tracks[0].file_path.empty());

    removeTempDir(dir);
}

TEST_CASE("query: two files -> two albums sorted by sort_name") {
    std::string tagged = dataFile("tagged.mp3");
    std::string untagged = dataFile("untagged.mp3");
    if (tagged.empty() || untagged.empty()) { MESSAGE("skip"); return; }

    LibraryStore s;
    REQUIRE(s.open(":memory:") == StoreError::Ok);

    auto dir = makeTempDir("query_two");
    copyFile(tagged, dir / "song1.mp3");
    copyFile(untagged, dir / "song2.mp3");
    scanViaLibrary(s, toUtf8(dir));

    auto albums = s.listAlbums();
    REQUIRE(albums.size() == 2);

    // 排序："Test Album" (sort_name "1test album") < "未知专辑" (sort_name "2未知专辑")
    CHECK(albums[0].title == "Test Album");
    CHECK(albums[1].title == "未知专辑");
    CHECK(albums[1].artist_name == "未知艺术家");

    removeTempDir(dir);
}

TEST_CASE("query: searchTracks matches title/artist/album") {
    std::string tagged = dataFile("tagged.mp3");
    if (tagged.empty()) { MESSAGE("skip"); return; }

    LibraryStore s;
    REQUIRE(s.open(":memory:") == StoreError::Ok);

    auto dir = makeTempDir("query_search");
    copyFile(tagged, dir / "song.mp3");
    scanViaLibrary(s, toUtf8(dir));

    // 三个 search 字段都含 "test"
    auto hits = s.searchTracks("test");
    CHECK(hits.size() == 1);
    CHECK(hits[0].title == "Test Title");

    // 大写 keyword 也命中（内部转小写）
    CHECK(s.searchTracks("TEST").size() == 1);

    // 只 title 匹配
    CHECK(s.searchTracks("title").size() == 1);

    // 只 album 匹配
    CHECK(s.searchTracks("album").size() == 1);

    // 无匹配
    CHECK(s.searchTracks("xyzzy").empty());

    // 空 keyword → 空结果
    CHECK(s.searchTracks("").empty());

    removeTempDir(dir);
}

TEST_CASE("query: listArtists and listTracksByArtist") {
    std::string tagged = dataFile("tagged.mp3");
    if (tagged.empty()) { MESSAGE("skip"); return; }

    LibraryStore s;
    REQUIRE(s.open(":memory:") == StoreError::Ok);

    auto dir = makeTempDir("query_artist");
    copyFile(tagged, dir / "song.mp3");
    scanViaLibrary(s, toUtf8(dir));

    auto artists = s.listArtists();
    REQUIRE(artists.size() == 1);
    CHECK(artists[0].name == "Test Artist");
    CHECK(artists[0].track_count == 1);
    CHECK(artists[0].album_count == 1);   // album_artist 兜底到主艺术家

    auto tracks = s.listTracksByArtist(artists[0].id);
    REQUIRE(tracks.size() == 1);
    CHECK(tracks[0].title == "Test Title");

    removeTempDir(dir);
}

TEST_CASE("query: getTrackById returns matching row or nullopt") {
    std::string tagged = dataFile("tagged.mp3");
    if (tagged.empty()) { MESSAGE("skip"); return; }

    LibraryStore s;
    REQUIRE(s.open(":memory:") == StoreError::Ok);

    auto dir = makeTempDir("query_byid");
    copyFile(tagged, dir / "song.mp3");
    scanViaLibrary(s, toUtf8(dir));

    auto all = s.listAllTracks();
    REQUIRE(all.size() == 1);

    auto track = s.getTrackById(all[0].id);
    REQUIRE(track.has_value());
    CHECK(track->title == "Test Title");
    CHECK(track->has_local_file == 1);

    CHECK_FALSE(s.getTrackById(999999).has_value());

    removeTempDir(dir);
}

TEST_CASE("query: listTracksByArtist works for collaborating artists") {
    std::string multi = dataFile("multi_artist.mp3");
    if (multi.empty()) { MESSAGE("skip: multi_artist.mp3 not found"); return; }

    LibraryStore s;
    REQUIRE(s.open(":memory:") == StoreError::Ok);

    auto dir = makeTempDir("query_multi");
    copyFile(multi, dir / "song.mp3");
    scanViaLibrary(s, toUtf8(dir));

    auto artists = s.listArtists();
    REQUIRE(artists.size() == 2);

    // 每个艺术家都能通过 listTracksByArtist 查到这首歌
    for (const auto& a : artists) {
        auto tracks = s.listTracksByArtist(a.id);
        CHECK(tracks.size() == 1);
        CHECK(tracks[0].title == "Multi Test");
    }

    removeTempDir(dir);
}

TEST_CASE("query: all artist roles count toward track_count and listTracksByArtist") {
    std::string tagged = dataFile("tagged.mp3");
    if (tagged.empty()) { MESSAGE("skip: tagged.mp3 not found"); return; }

    LibraryStore s;
    REQUIRE(s.open(":memory:") == StoreError::Ok);

    auto dir = makeTempDir("query_feat");
    copyFile(tagged, dir / "song.mp3");
    scanViaLibrary(s, toUtf8(dir));

    // 拿这首曲目的 id 和原主艺术家
    auto tracks = s.listAllTracks();
    REQUIRE(tracks.size() == 1);
    int64_t track_id = tracks[0].id;

    // 造一个 featured 艺术家，挂在同一首 track 上
    int64_t feat_id = s.findOrCreateArtist("Feat Artist", "1feat artist");
    REQUIRE(feat_id > 0);
    s.insertTrackArtist(track_id, feat_id, "featured", 0);

    // listArtists 里 feat 的 track_count = 1（统计全部角色，与 listTracksByArtist 一致）
    auto artists = s.listArtists();
    bool found_feat = false;
    for (const auto& a : artists) {
        if (a.id == feat_id) {
            found_feat = true;
            CHECK(a.track_count == 1);
        }
    }
    CHECK(found_feat);

    // listTracksByArtist(feat) 能查到这首歌
    auto feat_tracks = s.listTracksByArtist(feat_id);
    REQUIRE(feat_tracks.size() == 1);
    CHECK(feat_tracks[0].id == track_id);
    CHECK(feat_tracks[0].title == "Test Title");

    removeTempDir(dir);
}

TEST_CASE("query: err out-param separates empty results from SQL errors") {
    LibraryStore s;
    std::string err;
    CHECK(s.listAlbums(&err).empty());
    CHECK_FALSE(err.empty());

    REQUIRE(s.open(":memory:") == StoreError::Ok);
    err = "old";
    CHECK(s.searchTracks("no_such_keyword_zzz", 10, &err).empty());
    CHECK(err.empty());
    CHECK(s.listTracksByAlbum(123456, &err).empty());
    CHECK(err.empty());
    CHECK_FALSE(s.getTrackById(123456, &err).has_value());
    CHECK(err.empty());
}


TEST_CASE("query: searchTracks escapes LIKE wildcards and backslash") {
    LibraryStore s;
    REQUIRE(s.open(":memory:") == StoreError::Ok);

    auto ins = [&](const char* title) {
        TrackInsertParams p;
        p.fingerprint = std::string("fp-esc-") + title;
        p.title = title;
        p.title_sort = title;
        p.artist_sort = "a";
        p.album_sort = "";
        p.title_search = title;
        p.artist_search = "a";
        p.album_search = "";
        p.duration_ms = 1000;
        p.added_at = 1;
        for (auto& c : p.title_search) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return s.insertTrack(p);
    };
    REQUIRE(ins("100% 纯音乐") > 0);
    REQUIRE(ins("1000 纯音乐") > 0);
    REQUIRE(ins("a_b song") > 0);
    REQUIRE(ins("aXb song") > 0);
    REQUIRE(ins("back\\slash track") > 0);
    REQUIRE(ins("ordinary track") > 0);

    auto r1 = s.searchTracks("100%");
    REQUIRE(r1.size() == 1);
    CHECK(r1[0].title == "100% 纯音乐");

    auto r2 = s.searchTracks("a_b");
    REQUIRE(r2.size() == 1);
    CHECK(r2[0].title == "a_b song");

    auto r3 = s.searchTracks("back\\s");
    REQUIRE(r3.size() == 1);
    CHECK(r3[0].title == "back\\slash track");

    // 单独的 "%" / "_" 只匹配字面含该字符的条目，不当作通配符
    auto rp = s.searchTracks("%");
    REQUIRE(rp.size() == 1);
    CHECK(rp[0].title == "100% 纯音乐");
    auto ru = s.searchTracks("_");
    REQUIRE(ru.size() == 1);
    CHECK(ru[0].title == "a_b song");
    // 普通前缀仍正常模糊匹配
    CHECK(s.searchTracks("纯音乐").size() == 2);
}
