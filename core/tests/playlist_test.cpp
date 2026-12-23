#include <doctest.h>

#include "library/library_store.h"
#include "library/scanner.h"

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

TEST_CASE("playlist: create / list / rename / delete") {
    LibraryStore s;
    REQUIRE(s.open(":memory:") == StoreError::Ok);

    CHECK(s.listPlaylists().empty());

    // 空名字不允许
    CHECK(s.createPlaylist("", "desc") == -1);

    int64_t id = s.createPlaylist("我的收藏", "一些歌");
    CHECK(id > 0);

    auto pls = s.listPlaylists();
    REQUIRE(pls.size() == 1);
    CHECK(pls[0].id == id);
    CHECK(pls[0].name == "我的收藏");
    CHECK(pls[0].description == "一些歌");
    CHECK(pls[0].kind == "manual");
    CHECK(pls[0].item_count == 0);
    CHECK(pls[0].uid.size() > 0);

    // 改名
    s.renamePlaylist(id, "改名后的播放列表");
    pls = s.listPlaylists();
    REQUIRE(pls.size() == 1);
    CHECK(pls[0].name == "改名后的播放列表");

    // 软删除
    s.deletePlaylist(id);
    CHECK(s.listPlaylists().empty());

    // 重复删除幂等
    s.deletePlaylist(id);
    CHECK(s.listPlaylists().empty());
}

TEST_CASE("playlist: add tracks -> order_key steps by 65536") {
    LibraryStore s;
    REQUIRE(s.open(":memory:") == StoreError::Ok);

    int64_t pid = s.createPlaylist("test", "");
    REQUIRE(pid > 0);

    // 需要真实的 tracks 行（外键约束）
    TrackInsertParams p{};
    p.fingerprint = "fp-fake-1";
    p.title = "Song 1";
    p.title_sort = "1song 1";
    p.artist_sort = "1artist";
    p.album_sort = "1album";
    p.title_search = "song 1";
    p.artist_search = "";
    p.album_search = "";
    p.duration_ms = 1000;
    p.added_at = 100;
    int64_t t1 = s.insertTrack(p);
    REQUIRE(t1 > 0);

    p.fingerprint = "fp-fake-2";
    p.title = "Song 2";
    p.title_sort = "1song 2";
    p.title_search = "song 2";
    int64_t t2 = s.insertTrack(p);
    REQUIRE(t2 > 0);

    CHECK(s.addTrackToPlaylist(pid, t1) > 0);
    CHECK(s.addTrackToPlaylist(pid, t2) > 0);

    auto items = s.listPlaylistItems(pid);
    REQUIRE(items.size() == 2);
    CHECK(items[0].track_id == t1);
    CHECK(items[1].track_id == t2);
    CHECK(items[0].order_key == 65536);
    CHECK(items[1].order_key == 131072);

    // 名字展开自 tracks
    CHECK(items[0].title == "Song 1");
    CHECK(items[1].title == "Song 2");

    // item_count 也对了
    auto pls = s.listPlaylists();
    REQUIRE(pls.size() == 1);
    CHECK(pls[0].item_count == 2);
}

TEST_CASE("playlist: remove item (soft delete)") {
    LibraryStore s;
    REQUIRE(s.open(":memory:") == StoreError::Ok);

    int64_t pid = s.createPlaylist("p", "");
    TrackInsertParams p{};
    p.fingerprint = "fp-rm-1";
    p.title = "Song";
    p.title_sort = "1song";
    p.artist_sort = "";
    p.album_sort = "";
    p.title_search = "song";
    p.artist_search = "";
    p.album_search = "";
    p.duration_ms = 1000;
    p.added_at = 100;
    int64_t t1 = s.insertTrack(p);

    int64_t item1 = s.addTrackToPlaylist(pid, t1);
    REQUIRE(item1 > 0);

    // 同一播放列表里重复添加失败
    CHECK(s.addTrackToPlaylist(pid, t1) == -1);

    auto items = s.listPlaylistItems(pid);
    REQUIRE(items.size() == 1);
    CHECK(items[0].id == item1);

    // 移除
    s.removePlaylistItem(item1);
    CHECK(s.listPlaylistItems(pid).empty());

    // 移除后可以重新添加（软删除不参与唯一性）
    int64_t item2 = s.addTrackToPlaylist(pid, t1);
    CHECK(item2 > 0);
    CHECK(item2 != item1);   // 新的 item，新的 id 和 uid

    items = s.listPlaylistItems(pid);
    REQUIRE(items.size() == 1);
    CHECK(items[0].id == item2);
}

TEST_CASE("playlist: deleting playlist cascades to items") {
    LibraryStore s;
    REQUIRE(s.open(":memory:") == StoreError::Ok);

    int64_t pid = s.createPlaylist("p", "");
    TrackInsertParams p{};
    p.fingerprint = "fp-cascade";
    p.title = "Song";
    p.title_sort = "1song";
    p.artist_sort = "";
    p.album_sort = "";
    p.title_search = "song";
    p.artist_search = "";
    p.album_search = "";
    p.duration_ms = 1000;
    p.added_at = 100;
    int64_t t1 = s.insertTrack(p);
    s.addTrackToPlaylist(pid, t1);

    REQUIRE(s.listPlaylistItems(pid).size() == 1);

    s.deletePlaylist(pid);

    // 播放列表不在了，条目也查不到了
    CHECK(s.listPlaylists().empty());
    CHECK(s.listPlaylistItems(pid).empty());
}

TEST_CASE("playlist: adding nonexistent track fails cleanly") {
    LibraryStore s;
    REQUIRE(s.open(":memory:") == StoreError::Ok);
    int64_t pid = s.createPlaylist("p", "");

    // 999999 不存在 —— 外键约束会拒绝
    CHECK(s.addTrackToPlaylist(pid, 999999) == -1);
    CHECK(s.listPlaylistItems(pid).empty());
}

TEST_CASE("playlist: same track allowed in different playlists") {
    LibraryStore s;
    REQUIRE(s.open(":memory:") == StoreError::Ok);

    int64_t p1 = s.createPlaylist("p1", "");
    int64_t p2 = s.createPlaylist("p2", "");

    TrackInsertParams p{};
    p.fingerprint = "fp-cross";
    p.title = "Song";
    p.title_sort = "1song";
    p.artist_sort = "";
    p.album_sort = "";
    p.title_search = "song";
    p.artist_search = "";
    p.album_search = "";
    p.duration_ms = 1000;
    p.added_at = 100;
    int64_t t1 = s.insertTrack(p);

    // 两个播放列表都能加
    CHECK(s.addTrackToPlaylist(p1, t1) > 0);
    CHECK(s.addTrackToPlaylist(p2, t1) > 0);

    CHECK(s.listPlaylistItems(p1).size() == 1);
    CHECK(s.listPlaylistItems(p2).size() == 1);
}