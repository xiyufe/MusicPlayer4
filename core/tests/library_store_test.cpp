#include <doctest.h>
#include "library/schema.h"
#include "library/library_store.h"
#include "library/path_utils.h"
#include "library/sort_key.h"

#include <algorithm>
#include <ctime>
#include <filesystem>
#include <string>
#include <vector>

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
                          "play_queue", "play_queue_meta",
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

#include <sqlite3.h>

namespace {

bool execRaw(sqlite3* db, const char* sql) {
    char* err = nullptr;
    int rc = sqlite3_exec(db, sql, nullptr, nullptr, &err);
    if (rc != SQLITE_OK) {
        std::fprintf(stderr, "test exec failed: %s | sql=%s\n", err ? err : "", sql);
        sqlite3_free(err);
        return false;
    }
    return true;
}

} // namespace

TEST_CASE("schema v1: consolidated constraints for work_key and play_queue file_name") {
    LibraryStore s;
    REQUIRE(s.open(":memory:") == StoreError::Ok);
    CHECK(s.schemaVersion() == 1);
    CHECK(schema::kLatestVersion == 1);

    sqlite3* raw = nullptr;
    REQUIRE(sqlite3_open(":memory:", &raw) == SQLITE_OK);
    REQUIRE(schema::applyMigrations(raw) == true);
    sqlite3_stmt* stmt = nullptr;
    REQUIRE(sqlite3_prepare_v2(raw, "PRAGMA table_info(tracks);", -1, &stmt, nullptr) == SQLITE_OK);
    bool saw_work_key = false, saw_fingerprint_version = false;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        std::string col = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 1));
        if (col == "work_key") {
            saw_work_key = true;
            CHECK(sqlite3_column_int(stmt, 3) == 1);   // notnull flag
        }
        if (col == "fingerprint_version") saw_fingerprint_version = true;
    }
    sqlite3_finalize(stmt);
    CHECK(saw_work_key);
    CHECK_FALSE(saw_fingerprint_version);

    REQUIRE(sqlite3_prepare_v2(raw, "PRAGMA table_info(play_queue);", -1, &stmt, nullptr) == SQLITE_OK);
    bool saw_file_name = false;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        std::string col = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 1));
        if (col == "file_name") saw_file_name = true;
    }
    sqlite3_finalize(stmt);
    CHECK(saw_file_name);

    REQUIRE(sqlite3_prepare_v2(raw, "PRAGMA table_info(play_history);", -1, &stmt, nullptr) == SQLITE_OK);
    bool saw_history_work_notnull = false;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        std::string col = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 1));
        if (col == "work_key") saw_history_work_notnull = (sqlite3_column_int(stmt, 3) == 1);
    }
    sqlite3_finalize(stmt);
    CHECK(saw_history_work_notnull);

    // tracks.work_key 为空串或 NULL 均被 CHECK / NOT NULL 拒绝
    CHECK_FALSE(execRaw(raw, "INSERT INTO tracks(fingerprint, work_key, title, title_sort, artist_sort, album_sort, title_search, artist_search, album_search, duration_ms, added_at) VALUES ('fp_empty', '', 'x', '', '', '', '', '', '', 1, 1);"));
    CHECK_FALSE(execRaw(raw, "INSERT INTO tracks(fingerprint, work_key, title, title_sort, artist_sort, album_sort, title_search, artist_search, album_search, duration_ms, added_at) VALUES ('fp_null', NULL, 'x', '', '', '', '', '', '', 1, 1);"));
    // play_history.work_key 为 NULL 也被拒绝
    CHECK_FALSE(execRaw(raw, "INSERT INTO play_history(uid, work_key, played_at, played_ms, device_id, counted, updated_at, updated_by) VALUES ('h1', NULL, 1, 1, 'dev', 1, 1, 'local');"));

    // 新库视图 v_stats 直接含 last_played_at
    CHECK(execRaw(raw, "SELECT last_played_at FROM v_stats LIMIT 1;"));
    sqlite3_close(raw);
}

TEST_CASE("schema v1: reopen v1 cleanly and reject non-v1 legacy database without touching it") {
    const std::string path = makeTempDbPath("lib_v1_reopen");
    {
        LibraryStore s;
        REQUIRE(s.open(path.c_str()) == StoreError::Ok);
        CHECK(s.schemaVersion() == 1);
    }
    {
        LibraryStore s;
        REQUIRE(s.open(path.c_str()) == StoreError::Ok);
        CHECK(s.schemaVersion() == 1);
    }

    // 模拟旧版（v2–v5）库：schema_version 有非 1 记录，打开应拒绝且保留原数据不删改
    sqlite3* raw = nullptr;
    REQUIRE(sqlite3_open(path.c_str(), &raw) == SQLITE_OK);
    REQUIRE(execRaw(raw, "INSERT INTO artists(name, sort_name) VALUES ('KeepMe', 'KeepMe');"));
    REQUIRE(execRaw(raw, "INSERT INTO schema_version(version, applied_at) VALUES (5, 1);"));
    sqlite3_close(raw);

    {
        LibraryStore s;
        CHECK(s.open(path.c_str()) == StoreError::SqlError);
        CHECK_FALSE(s.isOpen());
    }

    REQUIRE(sqlite3_open(path.c_str(), &raw) == SQLITE_OK);
    sqlite3_stmt* stmt = nullptr;
    REQUIRE(sqlite3_prepare_v2(raw, "SELECT COUNT(*) FROM artists WHERE name='KeepMe';", -1, &stmt, nullptr) == SQLITE_OK);
    REQUIRE(sqlite3_step(stmt) == SQLITE_ROW);
    CHECK(sqlite3_column_int(stmt, 0) == 1);
    sqlite3_finalize(stmt);
    sqlite3_close(raw);

    std::error_code ec;
    fs::remove(fs::path(std::u8string(path.begin(), path.end())), ec);
    fs::remove(fs::path(std::u8string(path.begin(), path.end()) + u8"-wal"), ec);
    fs::remove(fs::path(std::u8string(path.begin(), path.end()) + u8"-shm"), ec);
}

TEST_CASE("path_utils: normalizePath slash/dot/drive/trailing/idempotence and isPathInside") {
    CHECK(normalizePath("") == "");
    const std::string base = normalizePath("C:/Temp/MP_PathNorm");
#ifdef _WIN32
    std::string lower_drive = "c:\\temp\\mp_pathnorm\\sub\\..\\.\\Song.MP3\\";
    CHECK(normalizePathLexical(lower_drive) == "C:/temp/mp_pathnorm/Song.MP3");
    const bool inside_a = isPathInside(normalizePath("c:/temp/mp_pathnorm/"), base);
    const bool inside_b = isPathInside(base, normalizePath("c:/temp/mp_pathnorm/"));
    CHECK(inside_a);
    CHECK(inside_b);
#else
    CHECK(normalizePathLexical("/tmp/mp_pathnorm/sub/.././Song.MP3/") == "/tmp/mp_pathnorm/Song.MP3");
#endif
    CHECK(normalizePath(base + "/sub/../") == base);
    CHECK(normalizePath(normalizePath(base + "/./a/b.mp3")) == normalizePath(base + "/a/b.mp3"));

    const std::string dir = normalizePath("C:/Music/Sub");
    CHECK(isPathInside(normalizePath("C:/Music/Sub/a.mp3"), dir));
    CHECK(isPathInside(dir, dir));
    CHECK_FALSE(isPathInside(normalizePath("C:/Music/SubOther/a.mp3"), dir));
#ifdef _WIN32
    CHECK(isPathInside(normalizePath("c:/music/sub/A.mp3"), normalizePath("C:/MUSIC/SUB")));
#endif


    std::string folder, name;
    splitNormalizedPath("C:/Song.MP3", folder, name);
    CHECK(folder == "C:/");
    CHECK(name == "Song.MP3");
    splitNormalizedPath("C:/Music/Sub/Song.MP3", folder, name);
    CHECK(folder == "C:/Music/Sub");
    CHECK(name == "Song.MP3");
}

TEST_CASE("library_store: track_files and library_folders paths normalized uniformly") {
    LibraryStore s;
    REQUIRE(s.open(":memory:") == StoreError::Ok);

    TrackInsertParams p;
    p.fingerprint = "fp-path-1";
    p.title = "PathSong";
    p.title_sort = "PathSong";
    p.artist_sort = "";
    p.album_sort = "";
    p.title_search = "pathsong";
    p.artist_search = "";
    p.album_search = "";
    p.duration_ms = 1000;
    p.added_at = 1000;
    int64_t tid = s.insertTrack(p);
    REQUIRE(tid > 0);

    const std::string raw_dir = normalizePath("C:/MusicPathTest/SubDir");
#ifdef _WIN32
    std::string messy = raw_dir;
    std::replace(messy.begin(), messy.end(), '/', '\\');
    messy += "\\..\\SubDir\\.\\Track01.mp3\\";
#else
    std::string messy = raw_dir + "/../SubDir/./Track01.mp3/";
#endif
    int64_t fid = s.insertTrackFile(tid, messy, "wrong/folder", "wrong.mp3",
                                    123, 456, 123, 456, 789, 1000);
    REQUIRE(fid > 0);

    const std::string expected_path = normalizePath(raw_dir + "/Track01.mp3");
    auto row = s.findTrackFileByPath(messy);
    REQUIRE(row.has_value());
    CHECK(row->file_path == expected_path);
    CHECK(row->id == fid);
#ifdef _WIN32
    // Windows 下大小写变体查询也命中同一行
    std::string upper_case = expected_path;
    for (auto& ch : upper_case) if (ch >= 'a' && ch <= 'z') ch = static_cast<char>(ch - 'a' + 'A');
    auto row2 = s.findTrackFileByPath(upper_case);
    REQUIRE(row2.has_value());
    CHECK(row2->id == fid);
#endif

    // library_folders：upsert/remove 用不同分隔符与盘符写法命中同一行
#ifdef _WIN32
    std::string folder_alt = raw_dir;
    std::replace(folder_alt.begin(), folder_alt.end(), '/', '\\');
    folder_alt = folder_alt + "\\";
    if (!folder_alt.empty() && folder_alt[1] == ':') folder_alt[0] = static_cast<char>(folder_alt[0] + 32);
    s.upsertLibraryFolder(folder_alt, true);
    auto folders = s.listLibraryFolders();
    REQUIRE(folders.size() == 1);
    CHECK(folders[0].path == raw_dir);
    CHECK(folders[0].checked == 1);

    s.upsertLibraryFolder(raw_dir, false);
    folders = s.listLibraryFolders();
    REQUIRE(folders.size() == 1);
    CHECK(folders[0].checked == 0);

    s.removeLibraryFolder(folder_alt);
    CHECK(s.listLibraryFolders().empty());
#endif
}

namespace {

bool hasLocal(LibraryStore& s, int64_t id) {
    for (const auto& t : s.listAllTracks()) if (t.id == id) return t.has_local_file == 1;
    return false;
}

TrackInsertParams makeBasicTrack(const std::string& fp, const std::string& title) {
    TrackInsertParams p;
    p.fingerprint = fp;
    p.work_key = "wk:" + fp;
    p.title = title;
    p.duration_ms = 10000;
    p.title_sort = p.artist_sort = p.album_sort = title;
    p.title_search = p.artist_search = p.album_search = title;
    p.added_at = 100;
    return p;
}

} // namespace

TEST_CASE("store: err out-param distinguishes empty result from SQL failure") {
    LibraryStore closed;
    std::string err = "stale";
    CHECK_FALSE(closed.findArtistByName("nobody", &err).has_value());
    CHECK_FALSE(err.empty());

    err.clear();
    CHECK(closed.listAllTracks(&err).empty());
    CHECK_FALSE(err.empty());
    CHECK(closed.countArtists(&err) == -1);
    CHECK_FALSE(err.empty());
    CHECK(closed.insertTrack(makeBasicTrack("fp1", "A"), &err) == -1);
    CHECK_FALSE(err.empty());

    LibraryStore s;
    REQUIRE(s.open(":memory:") == StoreError::Ok);
    err = "stale";
    CHECK_FALSE(s.findArtistByName("nobody", &err).has_value());
    CHECK(err.empty());
    CHECK_FALSE(s.findTrackByFingerprint("no_fp", &err).has_value());
    CHECK(err.empty());
    CHECK(s.listAllTracks(&err).empty());
    CHECK(err.empty());
    CHECK(s.countArtists(&err) == 0);
    CHECK(err.empty());
}

TEST_CASE("store: write failures return sentinel/false with err and update has_local_file atomically") {
    LibraryStore s;
    REQUIRE(s.open(":memory:") == StoreError::Ok);
    std::string err;

    int64_t a1 = s.findOrCreateArtist("ArtistA", "A", &err);
    REQUIRE(a1 > 0);
    CHECK(s.findOrCreateArtist("ArtistA", "A", &err) == a1);
    CHECK(s.countArtists() == 1);

    int64_t t1 = s.insertTrack(makeBasicTrack("dup_fp", "Song1"), &err);
    REQUIRE(t1 > 0);
    CHECK(s.insertTrack(makeBasicTrack("dup_fp", "Song1-copy"), &err) == -1);
    CHECK_FALSE(err.empty());
    err.clear();
    CHECK(s.listAllTracks(&err).size() == 1);
    CHECK(err.empty());

    CHECK(s.insertTrackArtist(t1, a1, "main", 0, &err));
    CHECK(s.insertTrackArtist(t1, a1, "main", 0, &err));
    CHECK_FALSE(s.insertTrackArtist(t1, 999999, "main", 0, &err));
    CHECK_FALSE(err.empty());
    err.clear();

    int64_t fid = s.insertTrackFile(t1, "D:/music/x.mp3", "", "", 100, 200, -1, -1, -1, 300, &err);
    REQUIRE(fid > 0);
    CHECK(hasLocal(s, t1) == 1);

    CHECK(s.markAllFilesAbsent(&err));
    CHECK(hasLocal(s, t1) == 0);
    CHECK(s.markFilePresent(fid, 100, 200, -1, &err));
    CHECK(hasLocal(s, t1) == 1);

    int64_t t2 = s.insertTrack(makeBasicTrack("fp2", "Song2"), &err);
    REQUIRE(t2 > 0);
    CHECK(hasLocal(s, t2) == 0);
    CHECK(s.reassignTrackFile(fid, t2, 100, 200, -1, &err));
    CHECK(hasLocal(s, t1) == 0);
    CHECK(hasLocal(s, t2) == 1);

    CHECK_FALSE(s.markFilePresent(999999, 1, 1, -1, &err));
    CHECK_FALSE(err.empty());
    err.clear();
    CHECK_FALSE(s.upsertLibraryFolder("", true, &err));
    CHECK_FALSE(err.empty());
}

TEST_CASE("store: insertTrack falls back to unknown key and rejects empty fingerprint") {
    LibraryStore s;
    REQUIRE(s.open(":memory:") == StoreError::Ok);
    std::string err;
    TrackInsertParams p = makeBasicTrack("abcdef0123456789", "NameOnly");
    p.work_key = "";
    p.title = "01";
    int64_t id = s.insertTrack(p, &err);
    REQUIRE(id > 0);
    CHECK(s.listAllTracks().size() == 1);

    TrackInsertParams bad = makeBasicTrack("", "NoFp");
    CHECK(s.insertTrack(bad, &err) == -1);
    CHECK_FALSE(err.empty());
    err.clear();

    TrackInsertParams unknown = makeBasicTrack("anotherfp99", "X");
    unknown.work_key = makeUnknownWorkKey("anotherfp99");
    unknown.title = "01";
    CHECK(s.insertTrack(unknown, &err) > 0);
    CHECK(unknown.work_key != std::string("未知\x1f") + p.fingerprint);
}
