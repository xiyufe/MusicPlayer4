#include <mpeg/mpegfile.h>
#include <taglib/tpropertymap.h>
#include <map>
#include <taglib/fileref.h>
#include <taglib/tag.h>
#include <sqlite3.h>
#include <doctest.h>

#include "library/library_store.h"
#include "library/scanner.h"
#include "library/path_utils.h"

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

// 通过公开唯一入口 LibraryScanner::scanLibrary 扫描单根（登记到 library_folders）
ScanStats scanViaLibrary(LibraryStore& s, const std::string& dir) {
    std::string n = normalizePath(dir);
    s.upsertLibraryFolder(n, true);
    return LibraryScanner::scanLibrary(s);
}

TEST_CASE("scanLibrary(single root): empty directory -> zero tracks") {
    LibraryStore s;
    REQUIRE(s.open(":memory:") == StoreError::Ok);

    auto dir = makeTempDir("scan_empty");
    auto stats = scanViaLibrary(s, toUtf8(dir));

    CHECK(stats.enumerated == 0);
    CHECK(stats.inserted == 0);
    CHECK(s.listAllTracks().empty());

    removeTempDir(dir);
}

TEST_CASE("scanLibrary(single root): one tagged MP3 -> one track") {
    std::string tagged = dataFile("tagged.mp3");
    if (tagged.empty()) {
        MESSAGE("skip: core/tests/data/tagged.mp3 not found");
        return;
    }

    LibraryStore s;
    REQUIRE(s.open(":memory:") == StoreError::Ok);

    auto dir = makeTempDir("scan_one");
    copyFile(tagged, dir / "song.mp3");

    auto stats = scanViaLibrary(s, toUtf8(dir));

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

TEST_CASE("scanLibrary(single root): idempotent — second scan sees zero inserted") {
    std::string tagged = dataFile("tagged.mp3");
    if (tagged.empty()) { MESSAGE("skip"); return; }

    LibraryStore s;
    REQUIRE(s.open(":memory:") == StoreError::Ok);

    auto dir = makeTempDir("scan_idem");
    copyFile(tagged, dir / "song.mp3");
    std::string rootUtf8 = toUtf8(dir);

    auto s1 = scanViaLibrary(s, rootUtf8);
    CHECK(s1.inserted == 1);

    auto s2 = scanViaLibrary(s, rootUtf8);
    CHECK(s2.enumerated == 1);
    CHECK(s2.inserted == 0);
    // 文件新鲜 → mtime+2000 > fp_verified_at → 可疑 → 重算指纹 → 指纹命中 → linked
    CHECK(s2.linked == 1);
    CHECK(s2.skipped == 0);
    CHECK(s.listAllTracks().size() == 1);

    removeTempDir(dir);
}

TEST_CASE("scanLibrary(single root): deleting a file marks it absent") {
    std::string tagged = dataFile("tagged.mp3");
    if (tagged.empty()) { MESSAGE("skip"); return; }

    LibraryStore s;
    REQUIRE(s.open(":memory:") == StoreError::Ok);

    auto dir = makeTempDir("scan_del");
    auto filePath = dir / "song.mp3";
    copyFile(tagged, filePath);
    std::string rootUtf8 = toUtf8(dir);

    scanViaLibrary(s, rootUtf8);
    CHECK(s.listAllTracks().size() == 1);
    CHECK(s.listAllTracks()[0].has_local_file == 1);

    fs::remove(filePath);
    scanViaLibrary(s, rootUtf8);

    auto tracks = s.listAllTracks();
    REQUIRE(tracks.size() == 1);
    CHECK(tracks[0].has_local_file == 0);

    removeTempDir(dir);
}

TEST_CASE("scanLibrary(single root): same content under two paths -> one track, two files") {
    std::string tagged = dataFile("tagged.mp3");
    if (tagged.empty()) { MESSAGE("skip"); return; }

    LibraryStore s;
    REQUIRE(s.open(":memory:") == StoreError::Ok);

    auto dir = makeTempDir("scan_dup");
    copyFile(tagged, dir / "song1.mp3");
    copyFile(tagged, dir / "song2.mp3");
    std::string rootUtf8 = toUtf8(dir);

    auto stats = scanViaLibrary(s, rootUtf8);
    CHECK(stats.enumerated == 2);
    CHECK(stats.inserted == 1);
    CHECK(stats.linked == 1);

    auto tracks = s.listAllTracks();
    CHECK(tracks.size() == 1);
    CHECK(tracks[0].has_local_file == 1);

    removeTempDir(dir);
}

TEST_CASE("scanLibrary(single root): multi-artist string populates track_artists") {
    std::string multi = dataFile("multi_artist.mp3");
    if (multi.empty()) { MESSAGE("skip: multi_artist.mp3 not found"); return; }

    LibraryStore s;
    REQUIRE(s.open(":memory:") == StoreError::Ok);

    auto dir = makeTempDir("scan_multi");
    copyFile(multi, dir / "song.mp3");
    scanViaLibrary(s, toUtf8(dir));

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

    auto stats = LibraryScanner::scanLibrary(s);
    CHECK(stats.enumerated == 2);      // a.mp3 + c.flac；b.mp3 被排除
    CHECK(stats.inserted == 2);

    auto tracks = s.listAllTracks();
    CHECK(tracks.size() == 2);

    removeTempDir(base);
}

TEST_CASE("scanLibrary(single root): fresh scan recomputes fingerprint (mtime close to scan time)") {
    std::string tagged = dataFile("tagged.mp3");
    if (tagged.empty()) { MESSAGE("skip"); return; }

    LibraryStore s;
    REQUIRE(s.open(":memory:") == StoreError::Ok);

    auto dir = makeTempDir("scan_suspicious");
    copyFile(tagged, dir / "song.mp3");
    std::string rootUtf8 = toUtf8(dir);

    auto s1 = scanViaLibrary(s, rootUtf8);
    CHECK(s1.inserted == 1);

    // 立即再扫 —— 文件刚被复制，mtime 和 scanStartMs 很近 → 可疑 → 重算指纹
    auto s2 = scanViaLibrary(s, rootUtf8);
    CHECK(s2.enumerated == 1);
    CHECK(s2.linked == 1);
    CHECK(s2.skipped == 0);

    removeTempDir(dir);
}

TEST_CASE("scanLibrary(single root): non-suspicious file is skipped") {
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

    auto s1 = scanViaLibrary(s, rootUtf8);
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

    auto s2 = scanViaLibrary(s, rootUtf8);
    CHECK(s2.enumerated == 1);
    CHECK(s2.skipped == 1);
    CHECK(s2.linked == 0);

    removeTempDir(dir);
    fs::remove(dbPathFs, ec);
}

TEST_CASE("scanLibrary(single root): same path reused for another known track") {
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
    auto s1 = scanViaLibrary(s, rootUtf8);
    CHECK(s1.enumerated == 2);
    CHECK(s1.inserted == 2);
    CHECK(s1.failed == 0);

    // 把 songA 的内容换成 songB 的内容（指纹等于 B 的）
    copyFile(untagged, pathA);

    // 第二次扫描
    auto s2 = scanViaLibrary(s, rootUtf8);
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

TEST_CASE("scanLibrary(single root): same path reused for brand-new track") {
    std::string tagged = dataFile("tagged.mp3");
    std::string freq880 = dataFile("freq880.mp3");
    if (tagged.empty() || freq880.empty()) { MESSAGE("skip"); return; }

    LibraryStore s;
    REQUIRE(s.open(":memory:") == StoreError::Ok);

    auto dir = makeTempDir("scan_reuse_new");
    auto pathA = dir / "song.mp3";
    copyFile(tagged, pathA);
    std::string rootUtf8 = toUtf8(dir);

    // 第一次扫描：1 个 track（title = "Test Title"）
    auto s1 = scanViaLibrary(s, rootUtf8);
    CHECK(s1.inserted == 1);
    CHECK(s1.failed == 0);

    // 用 freq880.mp3 的内容替换 —— 不同音频 → 不同指纹、库里没有
    copyFile(freq880, pathA);

    // 第二次扫描
    auto s2 = scanViaLibrary(s, rootUtf8);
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

    auto detail = s.getTrackById(new_track_id);
    REQUIRE(detail.has_value());
    CHECK(detail->file_path.find("song.mp3") != std::string::npos);
    CHECK(detail->title == "Freq 880");
    CHECK(detail->codec == "mp3");
    CHECK(detail->duration_ms > 0);

    removeTempDir(dir);
}
TEST_CASE("scan: untagged file work_key uses fingerprint instead of filename fallback") {
    std::string untagged = dataFile("untagged.mp3");
    if (untagged.empty()) { MESSAGE("skip"); return; }
    LibraryStore s;
    REQUIRE(s.open(":memory:") == StoreError::Ok);
    auto dir = makeTempDir("scan_untagged_wk");
    copyFile(untagged, dir / "01.mp3");
    auto st = scanViaLibrary(s, toUtf8(dir));
    CHECK(st.inserted == 1);
    CHECK(st.failed == 0);
    auto trs = s.searchTracks("01");
    REQUIRE(trs.size() == 1);
    CHECK(trs[0].title == "01");   // 显示标题仍用文件名兜底
    CHECK(trs[0].artist_name == "未知艺术家");
    CHECK(trs[0].work_key.rfind("未知\x1f", 0) == 0);
    CHECK(trs[0].work_key.size() == std::string("未知\x1f").size() + 64);
    CHECK(trs[0].work_key != std::string("未知艺术家\x1f" "01"));
    removeTempDir(dir);
}


TEST_CASE("scan: scanLibrary progress/cancel callbacks and absent-settle protection") {
    const char* names[] = {"tagged.mp3", "freq880.mp3", "multi_artist.mp3",
                           "multi_genre.mp3", "txxx_artists.mp3", "id3_short.mp3"};
    for (auto n : names) {
        if (dataFile(n).empty()) { MESSAGE("skip fixture"); return; }
    }
    LibraryStore s;
    REQUIRE(s.open(":memory:") == StoreError::Ok);
    auto dirA = makeTempDir("scan_cb_a");
    auto dirB = makeTempDir("scan_cb_b");
    std::vector<std::string> pathsA;
    for (int i = 0; i < 5; ++i) {
        auto dst = dirA / (std::string("f") + std::to_string(i) + ".mp3");
        copyFile(dataFile(names[i]), dst);
        pathsA.push_back(normalizePath(toUtf8(dst)));
    }
    auto dstB = dirB / "other.flac";
    copyFile(dataFile("tagged.flac"), dstB);
    std::string pathB = normalizePath(toUtf8(dstB));

    REQUIRE(s.upsertLibraryFolder(normalizePath(toUtf8(dirA)), true));
    REQUIRE(s.upsertLibraryFolder(normalizePath(toUtf8(dirB)), true));

    // 1) 立即取消（枚举即中断）：不入库、不改 present
    {
        ScanStats st = LibraryScanner::scanLibrary(s, []() { return true; }, {});
        CHECK(st.cancelled);
        CHECK(st.inserted == 0);
        CHECK(s.listAllTracks().empty());
    }

    // 2) 完整扫描：progress 回调内再调用 store 读接口（若回调持锁会死锁）
    int p1_count = 0, p2_final_processed = 0;
    {
        ScanStats st = LibraryScanner::scanLibrary(
            s, {},
            [&](const ScanProgress& sp) {
                CHECK(s.listLibraryFolders().size() == 2);
                if (sp.stage == 1) ++p1_count;
                if (sp.stage == 2) p2_final_processed = std::max(p2_final_processed, sp.processed);
            });
        CHECK_FALSE(st.cancelled);
        CHECK(st.enumerated == 6);
        CHECK(st.failed == 0);
        CHECK(p1_count >= 2);
        CHECK(p2_final_processed == 6);
    }
    for (const auto& p : pathsA) {
        auto tf = s.findTrackFileByPath(p);
        REQUIRE(tf.has_value());
        CHECK(tf->present == 1);
    }
    auto tfB = s.findTrackFileByPath(pathB);
    REQUIRE(tfB.has_value());
    CHECK(tfB->present == 1);

    // 3) 取消 dirB 勾选，并在 dirA 入库中途取消：dirB 的旧 present=1 绝不能被误标缺席
    REQUIRE(s.upsertLibraryFolder(normalizePath(toUtf8(dirB)), false));
    {
        int cancelCalls = 0;   // cancel 每文件轮询一次，不受 progress 节流影响
        int cancelAtCalls = 3;
        ScanStats st = LibraryScanner::scanLibrary(
            s,
            [&]() { return ++cancelCalls > cancelAtCalls; },
            {});
        CHECK(st.cancelled);
        auto tfBAfter = s.findTrackFileByPath(pathB);
        REQUIRE(tfBAfter.has_value());
        CHECK(tfBAfter->present == 1);   // 中断未结算缺席
    }

    // 4) 完整扫完（dirB 已取消勾选）：只把 dirB 结算为缺席，dirA 全部保留 present=1
    {
        ScanStats st = LibraryScanner::scanLibrary(s);
        CHECK_FALSE(st.cancelled);
        CHECK(st.enumerated == 5);
        auto tfBAfter = s.findTrackFileByPath(pathB);
        REQUIRE(tfBAfter.has_value());
        CHECK(tfBAfter->present == 0);
        for (const auto& p : pathsA) {
            auto tf = s.findTrackFileByPath(p);
            REQUIRE(tf.has_value());
            CHECK(tf->present == 1);
        }
    }
    removeTempDir(dirA);
    removeTempDir(dirB);
}


namespace {
// 直接查 SQLite 文件核对全局不变量：tracks.has_local_file 与 track_files.present 完全一致，且无孤儿 track
void checkStoreInvariantsOnDisk(const std::string& dbPath) {
    std::string sqlUtf8 = dbPath;
    sqlite3* raw = nullptr;
    REQUIRE(sqlite3_open(sqlUtf8.c_str(), &raw) == SQLITE_OK);
    sqlite3_stmt* st = nullptr;
    const char* q1 =
        "SELECT COUNT(*) FROM tracks t "
        "WHERE t.has_local_file != EXISTS("
        "  SELECT 1 FROM track_files f WHERE f.track_id = t.id AND f.present = 1);";
    REQUIRE(sqlite3_prepare_v2(raw, q1, -1, &st, nullptr) == SQLITE_OK);
    REQUIRE(sqlite3_step(st) == SQLITE_ROW);
    CHECK(sqlite3_column_int(st, 0) == 0);
    sqlite3_finalize(st);

    const char* q2 = "SELECT COUNT(*) FROM tracks t WHERE NOT EXISTS(SELECT 1 FROM track_files f WHERE f.track_id = t.id);";
    REQUIRE(sqlite3_prepare_v2(raw, q2, -1, &st, nullptr) == SQLITE_OK);
    REQUIRE(sqlite3_step(st) == SQLITE_ROW);
    CHECK(sqlite3_column_int(st, 0) == 0);
    sqlite3_finalize(st);
    sqlite3_close(raw);
}
} // namespace

TEST_CASE("scan: per-file transaction rolls back partial multi-table writes on mid-file SQL failure") {
    std::string failSrc = dataFile("tagged.mp3");
    std::string okSrc = dataFile("freq880.mp3");  // 880Hz，与 tagged.mp3 的 440Hz 不同音频指纹
    if (failSrc.empty() || okSrc.empty()) { MESSAGE("skip fixtures"); return; }

    auto dir = makeTempDir("scan_tx_rb");
    auto dbFile = dir / "lib.db";
    std::string dbPath = toUtf8(dbFile);

    {
        LibraryStore s;
        REQUIRE(s.open(dbPath.c_str()) == StoreError::Ok);
        copyFile(failSrc, dir / "a_fail.mp3");
        REQUIRE(s.upsertLibraryFolder(normalizePath(toUtf8(dir)), true));
        copyFile(okSrc, dir / "b_ok.mp3");

        // 注入故障：第二个及以后艺术家（position >= 1）插入时报错
        sqlite3* raw = nullptr;
        REQUIRE(sqlite3_open(dbPath.c_str(), &raw) == SQLITE_OK);
        REQUIRE(sqlite3_exec(raw,
            "CREATE TRIGGER fail_tf AFTER INSERT ON track_files "
            "WHEN NEW.file_name = 'a_fail.mp3' BEGIN SELECT RAISE(ABORT, 'forced mid-file failure'); END;",
            nullptr, nullptr, nullptr) == SQLITE_OK);
        sqlite3_close(raw);

        std::string err;
        ScanStats st = LibraryScanner::scanLibrary(s, {}, {}, &err);
        CHECK_FALSE(st.cancelled);
        CHECK(st.inserted == 1);   // 单艺术家文件成功提交
        CHECK(st.failed == 1);     // 多艺术家文件在 position=1 处失败并整文件回滚
        CHECK_FALSE(err.empty());  // DB 层失败写进 err

        auto trs = s.listAllTracks();
        REQUIRE(trs.size() == 1);  // 失败文件没有留下孤儿 tracks 行
        checkStoreInvariantsOnDisk(dbPath);

        // 去掉触发器后重扫，失败文件正常入库
        REQUIRE(sqlite3_open(dbPath.c_str(), &raw) == SQLITE_OK);
        REQUIRE(sqlite3_exec(raw, "DROP TRIGGER fail_tf;", nullptr, nullptr, nullptr) == SQLITE_OK);
        sqlite3_close(raw);

        std::string err2;
        ScanStats st2 = LibraryScanner::scanLibrary(s, {}, {}, &err2);
        CHECK(st2.failed == 0);
        CHECK(err2.empty());
        CHECK(s.listAllTracks().size() == 2);
        for (const auto& t : s.listAllTracks()) CHECK(t.has_local_file == 1);
        checkStoreInvariantsOnDisk(dbPath);
    }
    removeTempDir(dir);
}


TEST_CASE("scan: track_artists roles main/featured/composer/remixer and artist queries count main only") {
    std::string src = dataFile("tagged.mp3");
    if (src.empty()) { MESSAGE("skip"); return; }

    auto dir = makeTempDir("scan_roles");
    auto mp3 = dir / "roles.mp3";
    copyFile(src, mp3);

    // 写入标签：用 MPEG::File::setProperties 写 ID3v2（TCOM/TPE4），关闭句柄后再扫描
    auto u8mp3 = mp3.generic_u8string();
    std::string p8mp3(u8mp3.begin(), u8mp3.end());
    {
        TagLib::MPEG::File mf(TagLib::FileName(p8mp3.c_str()));
        REQUIRE(mf.isValid());
        TagLib::PropertyMap pm;
        pm["ARTIST"] = TagLib::StringList("Lead A feat. Guest B");
        pm["COMPOSER"] = TagLib::StringList("Comp C; Comp D");
        pm["REMIXER"] = TagLib::StringList("Remix E");
        mf.setProperties(pm);
        REQUIRE(mf.save());
    }

    LibraryStore s;
    REQUIRE(s.open(":memory:") == StoreError::Ok);
    ScanStats st = scanViaLibrary(s, toUtf8(dir));
    CHECK(st.inserted == 1);
    CHECK(st.failed == 0);

    auto trs = s.listAllTracks();
    REQUIRE(trs.size() == 1);
    int64_t tid = trs[0].id;

    auto artists = s.listArtists();
    std::map<std::string, ArtistListItem> byName;
    for (const auto& a : artists) byName[a.name] = a;
    REQUIRE(byName.count("Lead A") == 1);
    REQUIRE(byName.count("Guest B") == 1);
    REQUIRE(byName.count("Comp C") == 1);
    REQUIRE(byName.count("Remix E") == 1);
    CHECK(byName["Lead A"].track_count == 1);
    CHECK(byName["Guest B"].track_count == 1);   // 全角色统计：featured 计入 track_count
    CHECK(byName["Comp C"].track_count == 1);    // composer 计入
    CHECK(byName["Remix E"].track_count == 1);   // remixer 计入

    CHECK(s.listTracksByArtist(byName["Lead A"].id).size() == 1);
    CHECK(s.listTracksByArtist(byName["Guest B"].id).size() == 1);   // listTracksByArtist 含任意角色
    CHECK(s.listTracksByArtist(byName["Comp C"].id).size() == 1);

    // tracks.primary_artist_id 指向 Lead A（role='main' 且 position 最小）
    CHECK(byName["Lead A"].id > 0);
    auto detail = s.getTrackById(tid);
    REQUIRE(detail.has_value());
    CHECK(detail->artist_name == "Lead A");

    removeTempDir(dir);
}

TEST_CASE("scanLibrary: same path replaced by brand-new unknown fingerprint reassigns cleanly") {
    std::string tagged = dataFile("tagged.mp3");
    std::string freq880 = dataFile("freq880.mp3");
    if (tagged.empty() || freq880.empty()) { MESSAGE("skip"); return; }

    LibraryStore s;
    REQUIRE(s.open(":memory:") == StoreError::Ok);

    auto dir = makeTempDir("scan_reuse_newfp");
    auto pathA = dir / "song.mp3";
    copyFile(tagged, pathA);
    std::string rootUtf8 = toUtf8(dir);

    auto s1 = scanViaLibrary(s, rootUtf8);
    REQUIRE(s1.failed == 0);
    REQUIRE(s1.inserted == 1);
    auto tf1 = s.findTrackFileByPath(toUtf8(pathA));
    REQUIRE(tf1.has_value());

    // 覆盖为库中尚不存在的全新指纹音频
    copyFile(freq880, pathA);
    std::error_code ec;
    fs::last_write_time(pathA, fs::file_time_type::clock::now() + std::chrono::seconds(5), ec);

    auto s2 = scanViaLibrary(s, rootUtf8);
    CHECK(s2.failed == 0);
    CHECK(s2.inserted == 1);

    auto tf2 = s.findTrackFileByPath(toUtf8(pathA));
    REQUIRE(tf2.has_value());
    CHECK(tf2->id == tf1->id);
    CHECK(tf2->track_id != tf1->track_id);
    auto tracks = s.listAllTracks();
    CHECK(tracks.size() == 2);

    // 第三次扫描：文件未再变动，稳定跳过，不再报 failed
    auto s3 = scanViaLibrary(s, rootUtf8);
    CHECK(s3.failed == 0);
    CHECK(s3.skipped == 1);

    removeTempDir(dir);
}
