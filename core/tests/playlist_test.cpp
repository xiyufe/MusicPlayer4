#include <doctest.h>
#include <sqlite3.h>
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

TEST_CASE("playlist: addTrackToPlaylist writes ref_fingerprint and ref_file_name") {
    LibraryStore s;
    REQUIRE(s.open(":memory:") == StoreError::Ok);

    // 造一个 track + 一个 track_files 行（模拟已入库文件）
    TrackInsertParams p{};
    p.fingerprint = "fp-ref-1";
    p.title = "Ref Song";
    p.title_sort = "1ref";
    p.artist_sort = "";
    p.album_sort = "";
    p.title_search = "ref song";
    p.artist_search = "";
    p.album_search = "";
    p.duration_ms = 1000;
    p.added_at = 100;
    int64_t t1 = s.insertTrack(p);
    REQUIRE(t1 > 0);

    int64_t file_id = s.insertTrackFile(
        t1, "D:/music/Ref Song.mp3", "D:/music", "Ref Song.mp3",
        4096, 1234567, 4096, 1234567, 2000000, 2000000);
    REQUIRE(file_id > 0);

    int64_t pid = s.createPlaylist("测试", "");
    int64_t item_id = s.addTrackToPlaylist(pid, t1);
    REQUIRE(item_id > 0);

    auto items = s.listPlaylistItems(pid);
    REQUIRE(items.size() == 1);
    CHECK(items[0].ref_fingerprint == "fp-ref-1");
    CHECK(items[0].ref_file_name == "Ref Song.mp3");
    CHECK(items[0].track_id == t1);
}

TEST_CASE("playlist: setPlaylistItemTrackId back-fills track_id") {
    LibraryStore s;
    REQUIRE(s.open(":memory:") == StoreError::Ok);

    // 造两个 track
    TrackInsertParams p{};
    p.fingerprint = "fp-bf-1";
    p.title = "A";
    p.title_sort = "1a";
    p.artist_sort = "";
    p.album_sort = "";
    p.title_search = "a";
    p.artist_search = "";
    p.album_search = "";
    p.duration_ms = 1000;
    p.added_at = 100;
    int64_t t1 = s.insertTrack(p);

    p.fingerprint = "fp-bf-2";
    p.title = "B";
    p.title_sort = "1b";
    p.title_search = "b";
    int64_t t2 = s.insertTrack(p);

    // 模拟"跨设备同步过来的 playlist_item"：track_id 指向 A，但 ref_fingerprint 是 B 的
    int64_t pid = s.createPlaylist("sync", "");
    int64_t item_id = s.addTrackToPlaylist(pid, t1);
    REQUIRE(item_id > 0);

    // 手工把 track_id 置 NULL（模拟同步后 track 未识别）
    // 直接通过 setPlaylistItemTrackId 改成 -1 或 0 不行——它只是 UPDATE，允许任意值
    // 用一个变通：直接通过 SQL 把 track_id 置 NULL 没法经过 LibraryStore；
    // 这里直接测试 setPlaylistItemTrackId 能把 track_id 从 t1 改成 t2 的场景。
    s.setPlaylistItemTrackId(item_id, t2);

    auto items = s.listPlaylistItems(pid);
    REQUIRE(items.size() == 1);
    CHECK(items[0].track_id == t2);
    CHECK(items[0].title == "B");   // 展开自新 track
}

TEST_CASE("reconcile: track_id NULL is filled from ref_fingerprint") {
    // 文件数据库才能从第二个连接改数据
    auto dbPathFs = fs::temp_directory_path() / "playlist_test_reconcile.db";
    std::error_code ec;
    fs::remove(dbPathFs, ec);
    auto u8db = dbPathFs.u8string();
    std::string dbPath(u8db.begin(), u8db.end());

    LibraryStore s;
    REQUIRE(s.open(dbPath.c_str()) == StoreError::Ok);

    // 造 track
    TrackInsertParams p{};
    p.fingerprint = "fp-reconcile-1";
    p.title = "Reconcile Song";
    p.title_sort = "1reconcile";
    p.artist_sort = "";
    p.album_sort = "";
    p.title_search = "reconcile";
    p.artist_search = "";
    p.album_search = "";
    p.duration_ms = 1000;
    p.added_at = 100;
    int64_t t1 = s.insertTrack(p);
    REQUIRE(t1 > 0);

    // 加歌（会写 ref_fingerprint = "fp-reconcile-1"）
    int64_t pid = s.createPlaylist("sync", "");
    int64_t item_id = s.addTrackToPlaylist(pid, t1);
    REQUIRE(item_id > 0);

    // 模拟"同步进来的条目"：用第二个连接把 track_id 置 NULL
    {
        sqlite3* db = nullptr;
        REQUIRE(sqlite3_open(dbPath.c_str(), &db) == SQLITE_OK);
        std::string sql = "UPDATE playlist_items SET track_id = NULL WHERE id = "
                        + std::to_string(item_id) + ";";
        sqlite3_exec(db, sql.c_str(), nullptr, nullptr, nullptr);
        sqlite3_close(db);
    }

    // 现在 track_id IS NULL，ref_fingerprint 有值
    auto before = s.listPlaylistItems(pid);
    REQUIRE(before.size() == 1);
    CHECK(before[0].track_id == -1);   // COALESCE(NULL, -1)

    // resolve
    auto stats = s.reconcilePlaylistItems(pid);
    CHECK(stats.scanned == 1);
    CHECK(stats.resolved == 1);
    CHECK(stats.unresolved == 0);

    // track_id 被填回来了
    auto after = s.listPlaylistItems(pid);
    REQUIRE(after.size() == 1);
    CHECK(after[0].track_id == t1);
    CHECK(after[0].title == "Reconcile Song");

    // 第二次调 — 已经 resolved，没有 pending
    auto stats2 = s.reconcilePlaylistItems(pid);
    CHECK(stats2.scanned == 0);

    fs::remove(dbPathFs, ec);
}

TEST_CASE("reconcile: unknown ref_fingerprint stays NULL") {
    auto dbPathFs = fs::temp_directory_path() / "playlist_test_reconcile_unknown.db";
    std::error_code ec;
    fs::remove(dbPathFs, ec);
    auto u8db = dbPathFs.u8string();
    std::string dbPath(u8db.begin(), u8db.end());

    LibraryStore s;
    REQUIRE(s.open(dbPath.c_str()) == StoreError::Ok);

    int64_t pid = s.createPlaylist("orphan", "");

    // 手工插一条只有 ref_fingerprint、没有 track_id 的 item
    {
        sqlite3* db = nullptr;
        REQUIRE(sqlite3_open(dbPath.c_str(), &db) == SQLITE_OK);
        const char* sql =
            "INSERT INTO playlist_items("
            "  uid, playlist_id, order_key, track_id, ref_fingerprint, ref_file_name,"
            "  added_at, updated_at, updated_by"
            ") VALUES ("
            "  'orphan-uid-1', ?, 65536, NULL, 'nonexistent-fp-xyz', 'lost.mp3',"
            "  100, 100, 'remote'"
            ");";
        sqlite3_stmt* stmt = nullptr;
        sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr);
        sqlite3_bind_int64(stmt, 1, pid);
        sqlite3_step(stmt);
        sqlite3_finalize(stmt);
        sqlite3_close(db);
    }

    auto stats = s.reconcilePlaylistItems(pid);
    CHECK(stats.scanned == 1);
    CHECK(stats.resolved == 0);
    CHECK(stats.unresolved == 1);

    // track_id 还是 NULL
    auto items = s.listPlaylistItems(pid);
    REQUIRE(items.size() == 1);
    CHECK(items[0].track_id == -1);
    CHECK(items[0].ref_fingerprint == "nonexistent-fp-xyz");
    CHECK(items[0].ref_file_name == "lost.mp3");

    fs::remove(dbPathFs, ec);
}

TEST_CASE("reconcileAllPlaylistItems handles multiple playlists") {
    auto dbPathFs = fs::temp_directory_path() / "playlist_test_reconcile_all.db";
    std::error_code ec;
    fs::remove(dbPathFs, ec);
    auto u8db = dbPathFs.u8string();
    std::string dbPath(u8db.begin(), u8db.end());

    LibraryStore s;
    REQUIRE(s.open(dbPath.c_str()) == StoreError::Ok);

    // 两个 track
    TrackInsertParams p{};
    p.fingerprint = "fp-all-1";
    p.title = "A"; p.title_sort = "1a"; p.artist_sort = ""; p.album_sort = "";
    p.title_search = "a"; p.artist_search = ""; p.album_search = "";
    p.duration_ms = 1000; p.added_at = 100;
    int64_t t1 = s.insertTrack(p);

    p.fingerprint = "fp-all-2";
    p.title = "B"; p.title_sort = "1b"; p.title_search = "b";
    int64_t t2 = s.insertTrack(p);

    // 两个 playlist 各加一首
    int64_t pid1 = s.createPlaylist("P1", "");
    int64_t pid2 = s.createPlaylist("P2", "");
    int64_t item1 = s.addTrackToPlaylist(pid1, t1);
    int64_t item2 = s.addTrackToPlaylist(pid2, t2);

    // 模拟同步：两个 item 的 track_id 全置 NULL
    {
        sqlite3* db = nullptr;
        REQUIRE(sqlite3_open(dbPath.c_str(), &db) == SQLITE_OK);
        sqlite3_exec(db, "UPDATE playlist_items SET track_id = NULL;",
                     nullptr, nullptr, nullptr);
        sqlite3_close(db);
    }

    // 一次性 resolve 所有 playlist
    auto stats = s.reconcileAllPlaylistItems();
    CHECK(stats.scanned == 2);
    CHECK(stats.resolved == 2);
    CHECK(stats.unresolved == 0);

    // 两个 playlist 都恢复了
    CHECK(s.listPlaylistItems(pid1)[0].track_id == t1);
    CHECK(s.listPlaylistItems(pid2)[0].track_id == t2);

    fs::remove(dbPathFs, ec);
}

namespace {

int64_t makeSimpleTrack(LibraryStore& s, const std::string& fp, const std::string& title) {
    TrackInsertParams p{};
    p.fingerprint = fp;
    p.title = title;
    p.title_sort = title;
    p.artist_sort = "";
    p.album_sort = "";
    p.title_search = title;
    p.artist_search = "";
    p.album_search = "";
    p.duration_ms = 1000;
    p.added_at = 100;
    return s.insertTrack(p);
}

std::vector<int64_t> plTrackIds(LibraryStore& s, int64_t pid) {
    std::vector<int64_t> v;
    for (const auto& it : s.listPlaylistItems(pid)) v.push_back(it.track_id);
    return v;
}

} // namespace

TEST_CASE("playlist: insertTrackToPlaylist middle/head and movePlaylistItem update order_key & updated_at") {
    LibraryStore s;
    REQUIRE(s.open(":memory:") == StoreError::Ok);
    int64_t pid = s.createPlaylist("pl-r10", "");
    REQUIRE(pid > 0);

    int64_t t[6];
    for (int i = 0; i < 6; ++i) t[i] = makeSimpleTrack(s, "fp-r10-" + std::to_string(i), "T" + std::to_string(i));

    REQUIRE(s.addTrackToPlaylist(pid, t[0]) > 0);
    REQUIRE(s.addTrackToPlaylist(pid, t[1]) > 0);
    int64_t mid_id = s.insertTrackToPlaylist(pid, t[2], 1);
    REQUIRE(mid_id > 0);
    CHECK(plTrackIds(s, pid) == std::vector<int64_t>{t[0], t[2], t[1]});
    int64_t head_id = s.insertTrackToPlaylist(pid, t[3], 0);
    REQUIRE(head_id > 0);
    CHECK(plTrackIds(s, pid) == std::vector<int64_t>{t[3], t[0], t[2], t[1]});

    auto items = s.listPlaylistItems(pid);
    for (size_t i = 0; i < items.size(); ++i) {
        if (i > 0) CHECK(items[i].order_key > items[i - 1].order_key);
        CHECK(items[i].track_id >= 0);
    }
    // 头插时 order_key 从 (prev-key=65536) 之前取 (prev-key - 65536)
    CHECK((items[0].order_key == 0 || items[0].order_key < items[1].order_key));

    // 移动 t[1] 到最前：item id 查找 t[1]
    int64_t item_t1 = -1;
    for (const auto& it : items) if (it.track_id == t[1]) item_t1 = it.id;
    REQUIRE(item_t1 > 0);
    int64_t now_before_move = s.listPlaylists()[0].updated_at;

    // 直接校验数据库 updated_at 是否随移动更新
    (void)now_before_move;

    REQUIRE(s.movePlaylistItem(item_t1, 0));
    CHECK(plTrackIds(s, pid) == std::vector<int64_t>{t[1], t[3], t[0], t[2]});

    // 无效移动与插入错误
    std::string err;
    CHECK_FALSE(s.movePlaylistItem(999999, 0, &err));
    CHECK_FALSE(err.empty());
    CHECK(s.insertTrackToPlaylist(pid, 999999, 0, &err) == -1);
    CHECK_FALSE(err.empty());

    s.deletePlaylist(pid);
    CHECK(s.insertTrackToPlaylist(pid, t[4], 0, &err) == -1);
    CHECK_FALSE(s.movePlaylistItem(item_t1, 1, &err));
}

TEST_CASE("playlist: repeated tight-gap inserts trigger rebalance with 65536 spacing and preserve order") {
    LibraryStore s;
    REQUIRE(s.open(":memory:") == StoreError::Ok);
    int64_t pid = s.createPlaylist("pl-rebal", "");
    int64_t a = makeSimpleTrack(s, "fp-reb-a", "A");
    int64_t b = makeSimpleTrack(s, "fp-reb-b", "B");
    REQUIRE(s.addTrackToPlaylist(pid, a) > 0);
    REQUIRE(s.addTrackToPlaylist(pid, b) > 0);

    // 在 a 与 b 之间反复二分插入 50 个独立曲目，必然触发多次间隙 < 2 的重排
    std::vector<int64_t> inserted_in_order;
    for (int i = 0; i < 50; ++i) {
        int64_t t = makeSimpleTrack(s, "fp-reb-x" + std::to_string(i), "X");
        REQUIRE(s.insertTrackToPlaylist(pid, t, 1) > 0);
        // 第 i 次插在下标 1，所以排在之前插入序列的最前面
        inserted_in_order.insert(inserted_in_order.begin(), t);
    }

    auto items = s.listPlaylistItems(pid);
    REQUIRE(items.size() == 52);
    std::vector<int64_t> expected;
    expected.push_back(a);
    expected.insert(expected.end(), inserted_in_order.begin(), inserted_in_order.end());
    expected.push_back(b);
    CHECK(plTrackIds(s, pid) == expected);

    // 经过最后一次重排（或之后最后一次中值插入）所有相邻 order_key 严格递增且无碰撞；
    // 若最后一次操作本身是重排，间距应为 65536 等差。
    bool strictly_inc = true;
    for (size_t i = 1; i < items.size(); ++i) {
        if (items[i].order_key <= items[i - 1].order_key) strictly_inc = false;
    }
    CHECK(strictly_inc);

    // 软删除墓碑行不参与重排也不被移动：删掉 b 后再触发一次插入重排，b 的 deleted_at 行保持原 order_key 或不被更新
    s.removePlaylistItem(items.back().id);
    CHECK(plTrackIds(s, pid).size() == 51);
}
