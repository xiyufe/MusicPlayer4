#include <sqlite3.h>
#include <doctest.h>

#include "library/library_store.h"
#include "library/scanner.h"

#include <ctime>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

using namespace core::library;
namespace fs = std::filesystem;

namespace {

// UTF-8 std::string -> fs::path（走 u8string，避开本地代码页）
fs::path fromUtf8(const std::string& s) {
    auto u8 = std::u8string(
        reinterpret_cast<const char8_t*>(s.data()), s.size());
    return fs::path(u8);
}

// fs::path -> UTF-8 std::string
std::string toUtf8(const fs::path& p) {
    auto u8 = p.u8string();
    return std::string(u8.begin(), u8.end());
}

// 从源码目录拿到测试音频文件（core/tests/data/）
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

TEST_CASE("scanDirectory: empty directory -> zero tracks") {
    LibraryStore s;
    REQUIRE(s.open(":memory:") == StoreError::Ok);

    auto dir = makeTempDir("scan_empty");
    auto stats = scanDirectory(s, toUtf8(dir));

    CHECK(stats.enumerated == 0);
    CHECK(stats.inserted == 0);
    CHECK(s.listAllTracks().empty());

    removeTempDir(dir);
}

TEST_CASE("scanDirectory: one tagged MP3 -> one track") {
    std::string tagged = dataFile("tagged.mp3");
    if (tagged.empty()) {
        MESSAGE("skip: core/tests/data/tagged.mp3 not found");
        return;
    }

    LibraryStore s;
    REQUIRE(s.open(":memory:") == StoreError::Ok);

    auto dir = makeTempDir("scan_one");
    copyFile(tagged, dir / "song.mp3");

    auto stats = scanDirectory(s, toUtf8(dir));

    CHECK(stats.enumerated == 1);
    CHECK(stats.inserted == 1);
    CHECK(stats.failed == 0);

    auto tracks = s.listAllTracks();
    REQUIRE(tracks.size() == 1);
    CHECK(tracks[0].title == "Test Title");
    CHECK(tracks[0].artist_name == "Test Artist");
    CHECK(tracks[0].album_title == "Test Album");
    CHECK(tracks[0].has_local_file == 1);

    removeTempDir(dir);
}

TEST_CASE("scanDirectory: idempotent — second scan sees zero inserted") {
    std::string tagged = dataFile("tagged.mp3");
    if (tagged.empty()) { MESSAGE("skip"); return; }

    LibraryStore s;
    REQUIRE(s.open(":memory:") == StoreError::Ok);

    auto dir = makeTempDir("scan_idem");
    copyFile(tagged, dir / "song.mp3");
    std::string rootUtf8 = toUtf8(dir);

    auto s1 = scanDirectory(s, rootUtf8);
    CHECK(s1.inserted == 1);

    auto s2 = scanDirectory(s, rootUtf8);
    CHECK(s2.enumerated == 1);
    CHECK(s2.inserted == 0);
    // 文件新鲜 → mtime+2000 > fp_verified_at → 可疑 → 重算指纹 → 指纹命中 → linked
    CHECK(s2.linked == 1);
    CHECK(s2.skipped == 0);
    CHECK(s.listAllTracks().size() == 1);

    removeTempDir(dir);
}

TEST_CASE("scanDirectory: deleting a file marks it absent") {
    std::string tagged = dataFile("tagged.mp3");
    if (tagged.empty()) { MESSAGE("skip"); return; }

    LibraryStore s;
    REQUIRE(s.open(":memory:") == StoreError::Ok);

    auto dir = makeTempDir("scan_del");
    auto filePath = dir / "song.mp3";
    copyFile(tagged, filePath);
    std::string rootUtf8 = toUtf8(dir);

    scanDirectory(s, rootUtf8);
    CHECK(s.listAllTracks().size() == 1);
    CHECK(s.listAllTracks()[0].has_local_file == 1);

    fs::remove(filePath);
    scanDirectory(s, rootUtf8);

    auto tracks = s.listAllTracks();
    REQUIRE(tracks.size() == 1);
    CHECK(tracks[0].has_local_file == 0);

    removeTempDir(dir);
}

TEST_CASE("scanDirectory: same content under two paths -> one track, two files") {
    std::string tagged = dataFile("tagged.mp3");
    if (tagged.empty()) { MESSAGE("skip"); return; }

    LibraryStore s;
    REQUIRE(s.open(":memory:") == StoreError::Ok);

    auto dir = makeTempDir("scan_dup");
    copyFile(tagged, dir / "song1.mp3");
    copyFile(tagged, dir / "song2.mp3");
    std::string rootUtf8 = toUtf8(dir);

    auto stats = scanDirectory(s, rootUtf8);
    CHECK(stats.enumerated == 2);
    CHECK(stats.inserted == 1);
    CHECK(stats.linked == 1);

    auto tracks = s.listAllTracks();
    CHECK(tracks.size() == 1);
    CHECK(tracks[0].has_local_file == 1);

    removeTempDir(dir);
}

TEST_CASE("scanDirectory: multi-artist string populates track_artists") {
    std::string multi = dataFile("multi_artist.mp3");
    if (multi.empty()) { MESSAGE("skip: multi_artist.mp3 not found"); return; }

    LibraryStore s;
    REQUIRE(s.open(":memory:") == StoreError::Ok);

    auto dir = makeTempDir("scan_multi");
    copyFile(multi, dir / "song.mp3");
    scanDirectory(s, toUtf8(dir));

    // artists 表应该有 2 行
    auto artists = s.listArtists();
    REQUIRE(artists.size() == 2);

    // 名字和 track_count 正确（每个艺术家都是主艺术家角色，各 1 首）
    bool found_a = false, found_b = false;
    for (const auto& a : artists) {
        if (a.name == "Artist A") { found_a = true; CHECK(a.track_count == 1); }
        if (a.name == "Artist B") { found_b = true; CHECK(a.track_count == 1); }
    }
    CHECK(found_a);
    CHECK(found_b);

    // 搜索"Artist B"应该能找到这首歌（因为 artist_search 包含了全部艺术家）
    auto hits = s.searchTracks("artist b");
    CHECK(hits.size() == 1);
    CHECK(hits[0].title == "Multi Test");

    removeTempDir(dir);
}

TEST_CASE("scanLibrary: multiple roots + excluded subtree") {
    std::string tagged = dataFile("tagged.mp3");
    std::string untagged = dataFile("untagged.mp3");
    std::string flac = dataFile("tagged.flac");
    if (tagged.empty() || untagged.empty() || flac.empty()) {
        MESSAGE("skip: test data missing"); return;
    }

    LibraryStore s;
    REQUIRE(s.open(":memory:") == StoreError::Ok);

    auto base = makeTempDir("scanlib");
    auto rootA = base / "rootA";
    auto rootB = base / "rootB";
    auto excluded = rootA / "excluded";
    fs::create_directories(excluded);
    fs::create_directories(rootB);

    copyFile(tagged,   rootA / "a.mp3");
    copyFile(untagged, excluded / "b.mp3");   // 应被排除
    copyFile(flac,     rootB / "c.flac");

    auto norm = [](const fs::path& p) {
        auto a = fs::absolute(p).lexically_normal();
        auto u8 = a.u8string();
        return std::string(u8.begin(), u8.end());
    };

    s.upsertLibraryFolder(norm(rootA), true);
    s.upsertLibraryFolder(norm(rootB), true);
    s.upsertLibraryFolder(norm(excluded), false);   // 显式排除

    auto stats = scanLibrary(s);
    CHECK(stats.enumerated == 2);      // a.mp3 + c.flac；b.mp3 被排除
    CHECK(stats.inserted == 2);

    auto tracks = s.listAllTracks();
    CHECK(tracks.size() == 2);

    removeTempDir(base);
}

TEST_CASE("scanDirectory: fresh scan recomputes fingerprint (mtime close to scan time)") {
    std::string tagged = dataFile("tagged.mp3");
    if (tagged.empty()) { MESSAGE("skip"); return; }

    LibraryStore s;
    REQUIRE(s.open(":memory:") == StoreError::Ok);

    auto dir = makeTempDir("scan_suspicious");
    copyFile(tagged, dir / "song.mp3");
    std::string rootUtf8 = toUtf8(dir);

    auto s1 = scanDirectory(s, rootUtf8);
    CHECK(s1.inserted == 1);

    // 立即再扫 —— 文件刚被复制，mtime 和 scanStartMs 很近 → 可疑 → 重算指纹
    auto s2 = scanDirectory(s, rootUtf8);
    CHECK(s2.enumerated == 1);
    CHECK(s2.linked == 1);
    CHECK(s2.skipped == 0);

    removeTempDir(dir);
}

TEST_CASE("scanDirectory: non-suspicious file is skipped") {
    std::string tagged = dataFile("tagged.mp3");
    if (tagged.empty()) { MESSAGE("skip"); return; }

    // :memory: 不能从第二个连接访问，这里用文件数据库
    auto dbPathFs = fs::temp_directory_path() / "scanner_test_non_suspicious.db";
    std::error_code ec;
    fs::remove(dbPathFs, ec);
    auto u8db = dbPathFs.u8string();
    std::string dbPath(u8db.begin(), u8db.end());

    LibraryStore s;
    REQUIRE(s.open(dbPath.c_str()) == StoreError::Ok);

    auto dir = makeTempDir("scan_nonsusp");
    copyFile(tagged, dir / "song.mp3");
    std::string rootUtf8 = toUtf8(dir);

    auto s1 = scanDirectory(s, rootUtf8);
    CHECK(s1.inserted == 1);

    // 用 sqlite3 直接 UPDATE fp_verified_at 到很远的未来 → 不再可疑
    {
        sqlite3* db = nullptr;
        REQUIRE(sqlite3_open(dbPath.c_str(), &db) == SQLITE_OK);
        sqlite3_exec(db,
            "UPDATE track_files SET fp_verified_at = "
            "(SELECT MAX(file_mtime) FROM track_files) + 10000;",
            nullptr, nullptr, nullptr);
        sqlite3_close(db);
    }

    auto s2 = scanDirectory(s, rootUtf8);
    CHECK(s2.enumerated == 1);
    CHECK(s2.skipped == 1);
    CHECK(s2.linked == 0);

    removeTempDir(dir);
    fs::remove(dbPathFs, ec);
}

TEST_CASE("scanDirectory: same path reused for another known track") {
    std::string tagged = dataFile("tagged.mp3");
    std::string untagged = dataFile("untagged.mp3");
    if (tagged.empty() || untagged.empty()) { MESSAGE("skip"); return; }

    LibraryStore s;
    REQUIRE(s.open(":memory:") == StoreError::Ok);

    auto dir = makeTempDir("scan_reuse_known");
    auto pathA = dir / "songA.mp3";
    auto pathB = dir / "songB.mp3";
    copyFile(tagged, pathA);
    copyFile(untagged, pathB);
    std::string rootUtf8 = toUtf8(dir);

    // 第一次扫描：A 和 B 各自入库
    auto s1 = scanDirectory(s, rootUtf8);
    CHECK(s1.enumerated == 2);
    CHECK(s1.inserted == 2);
    CHECK(s1.failed == 0);

    // 把 songA 的内容换成 songB 的内容（指纹等于 B 的）
    copyFile(untagged, pathA);

    // 第二次扫描
    auto s2 = scanDirectory(s, rootUtf8);
    CHECK(s2.enumerated == 2);
    CHECK(s2.inserted == 0);
    // 两条都是 linked：songA 走 reassign 挂到 B 的 track；songB 走 markFilePresent
    CHECK(s2.linked == 2);
    CHECK(s2.failed == 0);

    // 库里 2 个 track：A 的 track 已无本地文件，B 的有 2 个（songA + songB）
    auto tracks = s.listAllTracks();
    REQUIRE(tracks.size() == 2);
    int with_file = 0, without_file = 0;
    for (const auto& t : tracks) {
        if (t.has_local_file) ++with_file;
        else ++without_file;
    }
    CHECK(with_file == 1);
    CHECK(without_file == 1);

    removeTempDir(dir);
}

TEST_CASE("scanDirectory: same path reused for brand-new track") {
    std::string tagged = dataFile("tagged.mp3");
    std::string multiGenre = dataFile("multi_genre.mp3");
    if (tagged.empty() || multiGenre.empty()) { MESSAGE("skip"); return; }

    LibraryStore s;
    REQUIRE(s.open(":memory:") == StoreError::Ok);

    auto dir = makeTempDir("scan_reuse_new");
    auto pathA = dir / "song.mp3";
    copyFile(tagged, pathA);
    std::string rootUtf8 = toUtf8(dir);

    // 第一次扫描：1 个 track（title = "Test Title"）
    auto s1 = scanDirectory(s, rootUtf8);
    CHECK(s1.inserted == 1);
    CHECK(s1.failed == 0);

    // 用 multi_genre.mp3 的内容替换 song.mp3 —— 指纹不同、库里没有
    copyFile(multiGenre, pathA);

    // 第二次扫描
    auto s2 = scanDirectory(s, rootUtf8);
    CHECK(s2.enumerated == 1);
    CHECK(s2.inserted == 1);      // 新 track
    CHECK(s2.linked == 0);
    CHECK(s2.failed == 0);

    // 库里 2 个 track：旧的 has_local_file=0，新的 has_local_file=1
    auto tracks = s.listAllTracks();
    REQUIRE(tracks.size() == 2);
    int with_file = 0, without_file = 0;
    int64_t new_track_id = -1;
    for (const auto& t : tracks) {
        if (t.has_local_file) { ++with_file; new_track_id = t.id; }
        else ++without_file;
    }
    CHECK(with_file == 1);
    CHECK(without_file == 1);
    REQUIRE(new_track_id > 0);

    // 新 track 的 file_path 就是 song.mp3（reassign 挂上来的）
    auto detail = s.getTrackById(new_track_id);
    REQUIRE(detail.has_value());
    CHECK(detail->file_path.find("song.mp3") != std::string::npos);
    // 新 track 的元数据来自 multi_genre.mp3 的内容
    CHECK(detail->title == "Multi Genre");
    CHECK(detail->codec == "mp3");
    CHECK(detail->duration_ms > 0);

    removeTempDir(dir);
}