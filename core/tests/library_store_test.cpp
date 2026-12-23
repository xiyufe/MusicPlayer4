#include <doctest.h>
#include "library/schema.h"
#include "library/library_store.h"

#include <ctime>
#include <filesystem>
#include <string>

using namespace core::library;
namespace fs = std::filesystem;

namespace {

std::string makeTempDbPath(const char* stem) {
    auto dir = fs::temp_directory_path();
    auto name = std::string(stem) + "_" + std::to_string(std::time(nullptr)) + ".db";
    auto p = dir / name;
    auto u8 = p.u8string();   // C++20 返回 std::u8string
    return std::string(u8.begin(), u8.end());
}

} // namespace

TEST_CASE("open :memory: creates latest schema") {
    LibraryStore s;
    CHECK(s.open(":memory:") == StoreError::Ok);
    CHECK(s.isOpen());
    CHECK(s.schemaVersion() == schema::kLatestVersion);

    for (const char* t : {"artists", "genres", "albums", "tracks",
                          "track_files", "track_artists", "track_genres",
                          "library_folders", "schema_version",
                          "playlists", "playlist_items",
                          "play_queue", "play_queue_sources", "play_queue_meta",
                          "track_ratings", "play_history", "play_stats"}) {
        INFO("table should exist: " << t);
        CHECK(s.hasTable(t));
    }
}

TEST_CASE("close then isOpen is false") {
    LibraryStore s;
    CHECK(s.open(":memory:") == StoreError::Ok);
    s.close();
    CHECK_FALSE(s.isOpen());
    CHECK(s.schemaVersion() == -1);
}

TEST_CASE("reopen same file does not re-migrate") {
    std::string path = makeTempDbPath("lib_reopen");

    {
        LibraryStore s;
        CHECK(s.open(path.c_str()) == StoreError::Ok);
        CHECK(s.schemaVersion() == schema::kLatestVersion);
    }
    {
        LibraryStore s;
        CHECK(s.open(path.c_str()) == StoreError::Ok);
        CHECK(s.schemaVersion() == schema::kLatestVersion);   // 不重复迁移，版本仍是 1
        CHECK(s.hasTable("tracks"));
    }

    std::error_code ec;
    fs::remove(fs::path(std::u8string(path.begin(), path.end())), ec);
}

TEST_CASE("open twice on same instance closes previous") {
    LibraryStore s;
    CHECK(s.open(":memory:") == StoreError::Ok);
    CHECK(s.schemaVersion() == schema::kLatestVersion);
    CHECK(s.open(":memory:") == StoreError::Ok);
    CHECK(s.schemaVersion() == schema::kLatestVersion);
}

TEST_CASE("open nonexistent directory fails cleanly") {
    LibraryStore s;
    // 用一个几乎肯定不存在的父目录
    auto rc = s.open("Z:/definitely/not/existing/dir/lib.db");
    CHECK(rc == StoreError::OpenFailed);
    CHECK_FALSE(s.isOpen());
}

TEST_CASE("artist insert / find / findOrCreate / count") {
    LibraryStore s;
    REQUIRE(s.open(":memory:") == StoreError::Ok);

    // 空表
    CHECK(s.countArtists() == 0);
    CHECK_FALSE(s.findArtistByName("Beatles").has_value());

    // 直接插入
    int64_t id1 = s.insertArtist("Beatles", "1Beatles");
    CHECK(id1 > 0);
    CHECK(s.countArtists() == 1);

    // 查找命中
    auto found = s.findArtistByName("Beatles");
    REQUIRE(found.has_value());
    CHECK(found->id == id1);
    CHECK(found->name == "Beatles");
    CHECK(found->sort_name == "1Beatles");

    // 查不到
    CHECK_FALSE(s.findArtistByName("Nobody").has_value());

    // findOrCreate 命中（同 name）——返回已有 id，不产生新行
    int64_t id2 = s.findOrCreateArtist("Beatles", "1Beatles");
    CHECK(id2 == id1);
    CHECK(s.countArtists() == 1);

    // findOrCreate 未命中——插入新行
    int64_t id3 = s.findOrCreateArtist("Queen", "1Queen");
    CHECK(id3 > 0);
    CHECK(id3 != id1);
    CHECK(s.countArtists() == 2);
}

TEST_CASE("genre findOrCreate dedups by normalized_name") {
    LibraryStore s;
    REQUIRE(s.open(":memory:") == StoreError::Ok);

    CHECK(s.countGenres() == 0);

    // 首次创建
    int64_t id1 = s.findOrCreateGenre("Rock", "1Rock", "rock");
    CHECK(id1 > 0);
    CHECK(s.countGenres() == 1);

    // 相同 normalized、不同大小写/间距 —— 命中同一行，不新增
    int64_t id2 = s.findOrCreateGenre("ROCK", "1ROCK", "rock");
    CHECK(id2 == id1);
    CHECK(s.countGenres() == 1);

    // 不同 normalized —— 新增行
    int64_t id3 = s.findOrCreateGenre("Jazz", "1Jazz", "jazz");
    CHECK(id3 > 0);
    CHECK(id3 != id1);
    CHECK(s.countGenres() == 2);

    // 保留首次写入的原始 name（不是被后来的 "ROCK" 覆盖）
    auto g = s.findGenreByNormalized("rock");
    REQUIRE(g.has_value());
    CHECK(g->id == id1);
    CHECK(g->name == "Rock");
    CHECK(g->sort_name == "1Rock");
    CHECK(g->normalized_name == "rock");

    // 查不到
    CHECK_FALSE(s.findGenreByNormalized("nope").has_value());
}

TEST_CASE("CRUD on closed store returns error sentinel") {
    LibraryStore s;
    // 未 open
    CHECK(s.insertArtist("X", "1X") == -1);
    CHECK(s.findOrCreateArtist("X", "1X") == -1);
    CHECK(s.countArtists() == -1);
    CHECK_FALSE(s.findArtistByName("X").has_value());
    CHECK(s.findOrCreateGenre("X", "1X", "x") == -1);
    CHECK(s.countGenres() == -1);
    CHECK_FALSE(s.findGenreByNormalized("x").has_value());
}