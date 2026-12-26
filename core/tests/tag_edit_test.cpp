#include "doctest.h"
#include "library_store.h"
#include "metadata.h"
#include "path_utils.h"
#include "scanner.h"
#include "fingerprint.h"
#include "sort_key.h"

#include <sqlite3.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <vector>

using namespace core::library;
namespace fs = std::filesystem;

namespace {

std::string dataFilePath(const std::string& name) {
    for (const char* dir : {"core/tests/data/", "../core/tests/data/"}) {
        fs::path p = pathFromUtf8(std::string(dir) + name);
        if (fs::exists(p)) return pathToUtf8(fs::absolute(p));
    }
    return "";
}

fs::path makeTempDir(const std::string& tag) {
    fs::path p = fs::temp_directory_path() / pathFromUtf8(tag + "_" + std::to_string(
        std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(p);
    return p;
}

std::vector<unsigned char> readBytes(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    return std::vector<unsigned char>((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

ScanStats scanOne(LibraryStore& s, const fs::path& dir) {
    std::string root = normalizePath(pathToUtf8(dir));
    s.upsertLibraryFolder(root, true);
    return LibraryScanner::scanLibrary(s);
}

std::vector<std::tuple<std::string, std::string, int>> readArtistRoles(const std::string& dbPath, int64_t trackId) {
    sqlite3* raw = nullptr;
    std::vector<std::tuple<std::string, std::string, int>> out;
    if (sqlite3_open(dbPath.c_str(), &raw) != SQLITE_OK) {
        if (raw) sqlite3_close(raw);
        return out;
    }
    sqlite3_stmt* st = nullptr;
    const char* sql =
        "SELECT ta.role, ar.name, ta.position FROM track_artists ta "
        "JOIN artists ar ON ar.id = ta.artist_id WHERE ta.track_id = ? "
        "ORDER BY ta.role, ta.position;";
    if (sqlite3_prepare_v2(raw, sql, -1, &st, nullptr) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, trackId);
        while (sqlite3_step(st) == SQLITE_ROW) {
            out.emplace_back(
                std::string(reinterpret_cast<const char*>(sqlite3_column_text(st, 0))),
                std::string(reinterpret_cast<const char*>(sqlite3_column_text(st, 1))),
                sqlite3_column_int(st, 2));
        }
    }
    if (st) sqlite3_finalize(st);
    sqlite3_close(raw);
    return out;
}

int64_t queryTrackFileMtime(const std::string& dbPath, int64_t tfId) {
    sqlite3* raw = nullptr;
    int64_t mtime = -1;
    if (sqlite3_open(dbPath.c_str(), &raw) != SQLITE_OK) {
        if (raw) sqlite3_close(raw);
        return -1;
    }
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(raw, "SELECT file_mtime, file_size, fp_size, fp_mtime, fp_verified_at FROM track_files WHERE id=?;", -1, &st, nullptr) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, tfId);
        if (sqlite3_step(st) == SQLITE_ROW) {
            mtime = sqlite3_column_int64(st, 0);
        }
    }
    if (st) sqlite3_finalize(st);
    sqlite3_close(raw);
    return mtime;
}

std::string queryTrackTextCol(const std::string& dbPath, int64_t trackId, const char* col) {
    sqlite3* raw = nullptr;
    std::string val;
    if (sqlite3_open(dbPath.c_str(), &raw) != SQLITE_OK) { if (raw) sqlite3_close(raw); return val; }
    sqlite3_stmt* st = nullptr;
    std::string sql = std::string("SELECT ") + col + " FROM tracks WHERE id = ?;";
    if (sqlite3_prepare_v2(raw, sql.c_str(), -1, &st, nullptr) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, trackId);
        if (sqlite3_step(st) == SQLITE_ROW) {
            const unsigned char* p = sqlite3_column_text(st, 0);
            if (p) val = reinterpret_cast<const char*>(p);
        }
    }
    if (st) sqlite3_finalize(st);
    sqlite3_close(raw);
    return val;
}

} // namespace

TEST_CASE("tag_edit: edit title/artists/roles/genre/year and sync DB without changing fingerprint") {
    std::string src = dataFilePath("tagged.mp3");
    if (src.empty()) { MESSAGE("skip: tagged.mp3 missing"); return; }

    auto dir = makeTempDir("tag_edit_ok");
    fs::path mp3 = dir / pathFromUtf8("song.mp3");
    std::error_code ec;
    fs::copy_file(pathFromUtf8(src), mp3, fs::copy_options::overwrite_existing, ec);
    REQUIRE_FALSE(ec);

    fs::path dbFile = dir / "lib.db";
    std::string dbPath = pathToUtf8(dbFile);
    int64_t tid = -1, tfId = -1;
    {
        LibraryStore s;
        REQUIRE(s.open(dbPath.c_str()) == StoreError::Ok);
        ScanStats st = scanOne(s, dir);
        REQUIRE(st.inserted == 1);
        auto tracks = s.listAllTracks();
        REQUIRE(tracks.size() == 1);
        tid = tracks[0].id;
        const std::string oldFp = queryTrackTextCol(dbPath, tid, "fingerprint");
        const std::string oldWk = queryTrackTextCol(dbPath, tid, "work_key");
        auto tfr = s.findTrackFileByPath(pathToUtf8(mp3));
        REQUIRE(tfr.has_value());
        tfId = tfr->id;
        const int64_t oldMtime = tfr->file_mtime;
        const int64_t oldDbMtime = queryTrackFileMtime(dbPath, tfId);
        REQUIRE(oldDbMtime == oldMtime);

        TagEditFields f;
        f.title = "New Title 全新";
        f.artists = std::vector<std::string>{"Alpha", "Beta"};
        f.featured_artists = std::vector<std::string>{"GuestX"};
        f.composers = std::vector<std::string>{"Composer C1", "Composer C2"};
        f.remixers = std::vector<std::string>{"Remixer R1"};
        f.genres = std::vector<std::string>{"Rock", "Pop"};
        f.year = 2024;
        f.track_no = 7;

        std::string err;
        REQUIRE(s.editTrackTags(tfId, f, &err));

        auto after = s.getTrackById(tid);
        REQUIRE(after.has_value());
        CHECK(after->title == "New Title 全新");
        CHECK(after->artist_name == "Alpha");          // main 第一位为 primary_artist
        CHECK(after->year == 2024);
        CHECK(after->track_no == 7);
        CHECK(after->genre == "Rock");
        CHECK(queryTrackTextCol(dbPath, tid, "fingerprint") == oldFp); // 不重算指纹
        CHECK(queryTrackTextCol(dbPath, tid, "work_key") == makeWorkKey("Alpha", "New Title 全新", oldFp));
        CHECK(queryTrackTextCol(dbPath, tid, "work_key") != oldWk);

        auto roles = readArtistRoles(dbPath, tid);
        // 检查四个 role 都有人
        std::map<std::string, std::vector<std::string>> byRole;
        for (const auto& [r, n, pos] : roles) { (void)pos; byRole[r].push_back(n); }
        REQUIRE(byRole["main"] == std::vector<std::string>{"Alpha", "Beta"});
        REQUIRE(byRole["featured"] == std::vector<std::string>{"GuestX"});
        REQUIRE(byRole["composer"] == std::vector<std::string>{"Composer C1", "Composer C2"});
        REQUIRE(byRole["remixer"] == std::vector<std::string>{"Remixer R1"});

        // track_files 的 size/mtime/fp_* 已更新为新文件值
        auto tfr2 = s.findTrackFileByPath(pathToUtf8(mp3));
        REQUIRE(tfr2.has_value());
        CHECK(tfr2->file_size == static_cast<int64_t>(fs::file_size(mp3)));
        CHECK(queryTrackFileMtime(dbPath, tfId) == tfr2->file_mtime);

        // 源文件回读标签确认确实写进文件，且客串与作曲/混音没有串 role
        TrackMetadata md;
        REQUIRE(readMetadata(pathToUtf8(mp3), md));
        CHECK(md.title == "New Title 全新");
        REQUIRE(md.artists.size() == 3);
        CHECK(md.artist_is_featured[0] == false);
        CHECK(md.artist_is_featured[2] == true);
        CHECK(md.composers == std::vector<std::string>{"Composer C1", "Composer C2"});
        CHECK(md.remixers == std::vector<std::string>{"Remixer R1"});

        // 只改 title 时其余标签保留不动
        TagEditFields f2;
        f2.title = "Only Title Changed";
        REQUIRE(s.editTrackTagsByPath(pathToUtf8(mp3), f2, &err));
        TrackMetadata md2;
        REQUIRE(readMetadata(pathToUtf8(mp3), md2));
        CHECK(md2.title == "Only Title Changed");
        CHECK(md2.artists == md.artists);
        CHECK(md2.composers == md.composers);
        CHECK(md2.year == 2024);
        CHECK(md2.track_no == 7);
    }

    fs::remove_all(dir, ec);
}

TEST_CASE("tag_edit: failure keeps source file untouched and returns err") {
    std::string src = dataFilePath("tagged.mp3");
    if (src.empty()) { MESSAGE("skip: tagged.mp3 missing"); return; }

    auto dir = makeTempDir("tag_edit_fail");
    fs::path mp3 = dir / pathFromUtf8("song.mp3");
    std::error_code ec;
    fs::copy_file(pathFromUtf8(src), mp3, fs::copy_options::overwrite_existing, ec);
    REQUIRE_FALSE(ec);

    LibraryStore s;
    REQUIRE(s.open(":memory:") == StoreError::Ok);
    REQUIRE(scanOne(s, dir).inserted == 1);
    auto tfr = s.findTrackFileByPath(pathToUtf8(mp3));
    REQUIRE(tfr.has_value());

    TagEditFields f;
    f.title = "Should Not Appear";
    std::string err;

    // 1. 不存在的 track_file_id
    CHECK_FALSE(s.editTrackTags(999999, f, &err));
    CHECK_FALSE(err.empty());
    err.clear();

    // 2. 不存在的 file_path
    CHECK_FALSE(s.editTrackTagsByPath(pathToUtf8(dir / "nope.mp3"), f, &err));
    CHECK_FALSE(err.empty());
    err.clear();

    // 3. 只读源文件 → 替换阶段失败，源文件内容字节级不变，且无残留临时文件
    fs::permissions(mp3, fs::perms::owner_read | fs::perms::group_read | fs::perms::others_read, ec);
    auto beforeBytes = readBytes(mp3);
    CHECK_FALSE(s.editTrackTags(tfr->id, f, &err));
    CHECK_FALSE(err.empty());
    auto afterBytes = readBytes(mp3);
    CHECK(afterBytes == beforeBytes);
    fs::permissions(mp3, fs::perms::owner_read | fs::perms::owner_write, ec);

    int sideFiles = 0;
    for (const auto& entry : fs::directory_iterator(dir)) {
        auto fn = pathToUtf8(entry.path().filename());
        if (fn.find(".tagtmp-") != std::string::npos || fn.find(".tagbak-") != std::string::npos) ++sideFiles;
    }
    CHECK(sideFiles == 0);

    fs::remove_all(dir, ec);
}

namespace {

void execSqlRaw(const std::string& dbPath, const std::string& sql) {
    sqlite3* raw = nullptr;
    REQUIRE(sqlite3_open(dbPath.c_str(), &raw) == SQLITE_OK);
    char* errmsg = nullptr;
    int rc = sqlite3_exec(raw, sql.c_str(), nullptr, nullptr, &errmsg);
    if (rc != SQLITE_OK) {
        std::string m = errmsg ? errmsg : "";
        sqlite3_free(errmsg);
        sqlite3_close(raw);
        FAIL("execSqlRaw failed: " << m << " sql=" << sql);
    }
    sqlite3_close(raw);
}

int64_t queryInt64Sql(const std::string& dbPath, const std::string& sql) {
    sqlite3* raw = nullptr;
    REQUIRE(sqlite3_open(dbPath.c_str(), &raw) == SQLITE_OK);
    sqlite3_stmt* st = nullptr;
    REQUIRE(sqlite3_prepare_v2(raw, sql.c_str(), -1, &st, nullptr) == SQLITE_OK);
    int64_t v = -999999;
    if (sqlite3_step(st) == SQLITE_ROW) v = sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);
    sqlite3_close(raw);
    return v;
}

std::string queryStrSql(const std::string& dbPath, const std::string& sql) {
    sqlite3* raw = nullptr;
    REQUIRE(sqlite3_open(dbPath.c_str(), &raw) == SQLITE_OK);
    sqlite3_stmt* st = nullptr;
    REQUIRE(sqlite3_prepare_v2(raw, sql.c_str(), -1, &st, nullptr) == SQLITE_OK);
    std::string v;
    if (sqlite3_step(st) == SQLITE_ROW) {
        const unsigned char* p = sqlite3_column_text(st, 0);
        if (p) v = reinterpret_cast<const char*>(p);
    }
    sqlite3_finalize(st);
    sqlite3_close(raw);
    return v;
}

} // namespace

TEST_CASE("tag_edit: work_key change migrates rating & stats (merge conflicts), history keeps old key") {
    std::string src = dataFilePath("tagged.mp3");
    if (src.empty()) { MESSAGE("skip"); return; }

    // 子场景 1：目标 key 无冲突，直接迁移
    {
        auto dir = makeTempDir("tag_wk_simple");
        auto mp3 = dir / "a.mp3";
        fs::copy_file(pathFromUtf8(src), mp3);
        const std::string dbPath = pathToUtf8(dir / "s1.db");
        LibraryStore s;
        REQUIRE(s.open(dbPath.c_str()) == StoreError::Ok);
        REQUIRE(scanOne(s, dir).failed == 0);
        std::string err;
        auto tf = s.findTrackFileByPath(pathToUtf8(mp3));
        REQUIRE(tf.has_value());
        int64_t tid = tf->track_id;
        const std::string oldWk = queryTrackTextCol(dbPath, tid, "work_key");

        REQUIRE(s.recordPlay(tid, 1700000000000LL, 5000, &err));
        REQUIRE(s.recordPlay(tid, 1700000001000LL, 3000, &err));
        REQUIRE(s.setTrackRating(oldWk, 4, &err));

        TagEditFields f;
        f.title = "SimpleNewTitle";
        f.artists = std::vector<std::string>{"SimpleNewArtist"};
        REQUIRE(s.editTrackTags(tf->id, f, &err));

        const std::string newWk = makeWorkKey("SimpleNewArtist", "SimpleNewTitle", "");
        CHECK(queryTrackTextCol(dbPath, tid, "work_key") == newWk);
        CHECK(s.getTrackRating(oldWk) == 0);
        CHECK(s.getTrackRating(newWk) == 4);
        auto top = s.getTopPlayed(10, &err);
        REQUIRE(top.size() == 1);
        CHECK(top[0].stats_key == newWk);
        CHECK(top[0].play_count == 2);
        CHECK(top[0].total_played_ms == 8000);

        // play_history 保留旧 work_key 快照
        auto hist = s.listPlayHistory(10, 0, &err);
        CHECK(hist.size() == 2);
        for (const auto& h : hist) CHECK(h.work_key == oldWk);
        std::error_code ec;
        s.close();
        fs::remove_all(dir, ec);
    }

    // 子场景 2：目标 work_key 已有评分与统计 → 评分取 updated_at 较新者，播放次数/时长相加合并
    {
        auto dir = makeTempDir("tag_wk_merge");
        auto mp3 = dir / "a.mp3";
        fs::copy_file(pathFromUtf8(src), mp3);
        const std::string dbPath = pathToUtf8(dir / "s2.db");
        LibraryStore s;
        REQUIRE(s.open(dbPath.c_str()) == StoreError::Ok);
        REQUIRE(scanOne(s, dir).failed == 0);
        std::string err;
        auto tf = s.findTrackFileByPath(pathToUtf8(mp3));
        REQUIRE(tf.has_value());
        int64_t tid = tf->track_id;
        const std::string oldWk = queryTrackTextCol(dbPath, tid, "work_key");
        const std::string newWk = makeWorkKey("MergeArtist", "MergeTitle", "");

        REQUIRE(s.recordPlay(tid, 1700000000000LL, 5000, &err)); // old: pc=1, ms=5000

        TrackInsertParams p;
        p.fingerprint = "fp_preexisting_target_track";
        p.work_key = newWk;
        p.title = "MergeTitle";
        p.title_sort = "MergeTitle";
        p.artist_sort = "";
        p.album_sort = "";
        p.title_search = "mergetitle";
        p.duration_ms = 20000;
        p.added_at = 1700000000000LL;
        int64_t otherTid = s.insertTrack(p, &err);
        REQUIRE(otherTid > 0);
        REQUIRE(s.recordPlay(otherTid, 1700000002000LL, 2000, &err)); // target: pc=1, ms=2000

        // 制造冲突评分：old=4星(updated_at=2000)，target=1星(updated_at=1000) → 4星赢
        execSqlRaw(dbPath, "INSERT INTO track_ratings(work_key, rating, updated_at, updated_by) VALUES ('"
                           + oldWk + "', 4, 2000, 'local'), ('" + newWk + "', 1, 1000, 'local');");

        TagEditFields f;
        f.title = "MergeTitle";
        f.artists = std::vector<std::string>{"MergeArtist"};
        REQUIRE(s.editTrackTags(tf->id, f, &err));

        CHECK(s.getTrackRating(oldWk) == 0);
        CHECK(s.getTrackRating(newWk) == 4);
        CHECK(queryInt64Sql(dbPath, "SELECT COUNT(*) FROM track_ratings WHERE work_key = '" + oldWk + "';") == 0);

        auto top = s.getTopPlayed(10, &err);
        REQUIRE(top.size() == 1);   // 两个曲目合并到同一个 stats_key，v_stats 聚合成一行
        CHECK(top[0].stats_key == newWk);
        // otherTid 播放 2000ms 计入 total_played_ms 但 counted=0，故合并后 play_count=1、total_ms=7000；
        // 关键验证：同 device_id 的两条 play_stats 行通过 UPSERT 真正合并成了 1 行而不是残留 2 行。
        CHECK(top[0].play_count == 1);
        CHECK(queryInt64Sql(dbPath, "SELECT COUNT(*) FROM play_stats WHERE stats_key = '" + newWk + "';") == 1);
        CHECK(top[0].total_played_ms == 7000); // 5000 + 2000
        CHECK(queryInt64Sql(dbPath, "SELECT COUNT(*) FROM play_stats WHERE stats_key = '" + oldWk + "';") == 0);
        std::error_code ec;
        s.close();
        fs::remove_all(dir, ec);
    }
}

TEST_CASE("tag_edit: changed fingerprint updates tracks in place and syncs ref_fingerprint only") {
    std::string src = dataFilePath("tagged.mp3");
    if (src.empty()) { MESSAGE("skip"); return; }

    auto dir = makeTempDir("tag_fp_inplace");
    auto mp3 = dir / "a.mp3";
    fs::copy_file(pathFromUtf8(src), mp3);
    const std::string mp3Utf8 = pathToUtf8(mp3);
    const std::string dbPath = pathToUtf8(dir / "fp.db");
    LibraryStore s;
    REQUIRE(s.open(dbPath.c_str()) == StoreError::Ok);
    REQUIRE(scanOne(s, dir).failed == 0);
    std::string err;
    auto tf = s.findTrackFileByPath(mp3Utf8);
    REQUIRE(tf.has_value());
    const int64_t tid = tf->track_id;

    int64_t plId = s.createPlaylist("pl", "", &err);
    REQUIRE(plId > 0);
    REQUIRE(s.addTrackToPlaylist(plId, tid, &err) > 0);
    REQUIRE(s.addToQueue(tid, "user", &err) > 0);

    // 模拟旧库里存的指纹是过期值、ref_fingerprint 也是旧值
    execSqlRaw(dbPath, "UPDATE tracks SET fingerprint = 'stale_legacy_fp' WHERE id = " + std::to_string(tid) + ";");
    execSqlRaw(dbPath, "UPDATE playlist_items SET ref_fingerprint = 'stale_legacy_fp', updated_at = 77777 WHERE track_id = " + std::to_string(tid) + ";");
    execSqlRaw(dbPath, "UPDATE playlists SET updated_at = 88888 WHERE id = " + std::to_string(plId) + ";");

    TagEditFields f;
    f.title = "FingerprintRefreshTitle";
    REQUIRE(s.editTrackTags(tf->id, f, &err));

    auto fpNow = computeFingerprint(mp3Utf8).hash;
    REQUIRE_FALSE(fpNow.empty());
    CHECK(queryTrackTextCol(dbPath, tid, "fingerprint") == fpNow);
    CHECK(queryTrackTextCol(dbPath, tid, "fingerprint") != "stale_legacy_fp");

    // ref_fingerprint 同步了新指纹，但 updated_at 和 playlists.updated_at 保持不动
    CHECK(queryStrSql(dbPath, "SELECT ref_fingerprint FROM playlist_items WHERE playlist_id = " + std::to_string(plId) + ";") == fpNow);
    CHECK(queryInt64Sql(dbPath, "SELECT updated_at FROM playlist_items WHERE playlist_id = " + std::to_string(plId) + ";") == 77777);
    CHECK(queryInt64Sql(dbPath, "SELECT updated_at FROM playlists WHERE id = " + std::to_string(plId) + ";") == 88888);

    // 播放队列 track_id 不变，无需改行
    auto q = s.getQueueItems();
    REQUIRE(q.size() == 1);
    CHECK(q[0].track_id == tid);
    std::error_code ec;
    s.close();
    fs::remove_all(dir, ec);
}

TEST_CASE("tag_edit: new fingerprint colliding with another track rolls back and restores file bytes") {
    std::string src = dataFilePath("tagged.mp3");
    if (src.empty()) { MESSAGE("skip"); return; }

    auto dir = makeTempDir("tag_fp_collide");
    auto mp3 = dir / "a.mp3";
    fs::copy_file(pathFromUtf8(src), mp3);
    const std::string mp3Utf8 = pathToUtf8(mp3);
    const std::string dbPath = pathToUtf8(dir / "col.db");
    LibraryStore s;
    REQUIRE(s.open(dbPath.c_str()) == StoreError::Ok);
    REQUIRE(scanOne(s, dir).failed == 0);
    std::string err;
    auto tf = s.findTrackFileByPath(mp3Utf8);
    REQUIRE(tf.has_value());
    const int64_t tid = tf->track_id;

    // MP3 剥标签后指纹与标题无关：先腾出真实指纹再插一条占位的 track，制造“新指纹被别人占用”
    const std::string realHash = computeFingerprint(mp3Utf8).hash;
    execSqlRaw(dbPath, "UPDATE tracks SET fingerprint = 'stale_old_fp' WHERE id = " + std::to_string(tid) + ";");

    TrackInsertParams p;
    p.fingerprint = realHash;
    p.work_key = "占用者\x1f曲目";
    p.title = "占用者曲目";
    p.title_sort = "p";
    p.artist_sort = "p";
    p.album_sort = "";
    p.title_search = "p";
    p.duration_ms = 10000;
    p.added_at = 100;
    REQUIRE(s.insertTrack(p, &err) > 0);

    const auto bytesBefore = readBytes(mp3);
    TagEditFields f;
    f.title = "CollideTrigger";
    bool ok = s.editTrackTags(tf->id, f, &err);
    CHECK_FALSE(ok);
    CHECK_FALSE(err.empty());
    CHECK(readBytes(mp3) == bytesBefore);   // 原文件已逐字节恢复
    CHECK(queryTrackTextCol(dbPath, tid, "fingerprint") == "stale_old_fp");
    CHECK(queryInt64Sql(dbPath, "SELECT COUNT(*) FROM tracks;") == 2);
    std::error_code ec;
    s.close();
    fs::remove_all(dir, ec);
}
