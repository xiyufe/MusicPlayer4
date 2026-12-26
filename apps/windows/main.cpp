#include "core.h"
#include "library_store.h"
#include "scanner.h"
#include "library/path_utils.h"

#include <filesystem>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#include <shellapi.h>
#include <conio.h>
#endif

namespace {

#ifdef _WIN32
std::vector<std::string> getUtf8Args() {
    int argc = 0;
    LPWSTR* argvW = CommandLineToArgvW(GetCommandLineW(), &argc);
    std::vector<std::string> out;
    if (!argvW) return out;
    out.reserve(static_cast<size_t>(argc));
    for (int i = 0; i < argc; ++i) {
        int len = WideCharToMultiByte(CP_UTF8, 0, argvW[i], -1,
                                      nullptr, 0, nullptr, nullptr);
        if (len > 0) {
            std::string s(static_cast<size_t>(len - 1), '\0');
            WideCharToMultiByte(CP_UTF8, 0, argvW[i], -1,
                                s.data(), len, nullptr, nullptr);
            out.push_back(std::move(s));
        }
    }
    LocalFree(argvW);
    return out;
}
#else
std::vector<std::string> getUtf8Args(int argc, char** argv) {
    std::vector<std::string> out;
    out.reserve(static_cast<size_t>(argc));
    for (int i = 0; i < argc; ++i) out.emplace_back(argv[i]);
    return out;
}
#endif

void printUsage() {
    std::printf(
        "MusicPlayer3 — 本地音乐播放器\n"
        "\n"
        "用法：\n"
        "  MusicPlayer3 <audiofile>                         播放文件\n"
        "  MusicPlayer3 --scan <dir>                        扫描目录入库\n"
        "  MusicPlayer3 --list                              列出曲库所有曲目\n"
        "  MusicPlayer3 --albums                            列出专辑\n"
        "  MusicPlayer3 --artists                           列出艺术家\n"
        "  MusicPlayer3 --search <kw>                       搜索曲目\n"
        "  MusicPlayer3 --add-folder <dir> [--unchecked]    添加曲库根目录 / 显式取消勾选\n"
        "  MusicPlayer3 --remove-folder <dir>               删除曲库根目录\n"
        "  MusicPlayer3 --folders                           列出曲库根目录\n"
        "  MusicPlayer3 --scan-library                      扫描所有勾选的曲库根目录\n"
        "  MusicPlayer3 --playlists                         列出播放列表\n"
        "  MusicPlayer3 --playlist-create <name> [desc]     创建播放列表\n"
        "  MusicPlayer3 --playlist-delete <id>              删除播放列表\n"
        "  MusicPlayer3 --playlist-rename <id> <name>       改名\n"
        "  MusicPlayer3 --playlist-show <id>                列出播放列表条目\n"
        "  MusicPlayer3 --playlist-add <pid> <track_id>     往末尾追加曲目\n"
        "  MusicPlayer3 --playlist-remove-item <item_id>    移除条目\n"
        "  MusicPlayer3 --queue                             查看播放队列\n"
        "  MusicPlayer3 --queue-add <track_id> [origin]     加入队列尾（origin 默认 user）\n"
        "  MusicPlayer3 --queue-remove <uid>                移除条目（uid 从 --queue 输出复制）\n"
        "  MusicPlayer3 --queue-clear                       清空队列\n"
        "  MusicPlayer3 --queue-current <uid> <pos_ms>      设置当前播放位置\n"
        "  MusicPlayer3 --rate <track_id> <0-5>             设置评分\n"
        "  MusicPlayer3 --rating <track_id>                 查询评分\n"
        "  MusicPlayer3 --record-play <track_id> <ms>       记录一次播放\n"
        "  MusicPlayer3 --history [limit]                   播放历史\n"
        "  MusicPlayer3 --top-played [limit]                播放次数排行\n"
        "  MusicPlayer3 --stats                             统计摘要\n"
        "  MusicPlayer3 --reconcile [playlist_id]            从 ref_fingerprint 解析缺失的 track_id\n"
        "  MusicPlayer3 --play-track <track_id> 播放曲库里的曲目并记录历史\n"
        "  MusicPlayer3 --play-queue [start_uid]             自动播放整个队列\n"
        "\n"
        "选项：\n"
        "  --db <path>                                      指定数据库文件（默认 musicplayer3.db）\n"
    );
}

std::string formatDuration(int64_t ms) {
    if (ms <= 0) return "0:00";
    int64_t s = ms / 1000;
    int64_t m = s / 60;
    s %= 60;
    int64_t h = m / 60;
    m %= 60;
    char buf[32];
    if (h > 0) {
        std::snprintf(buf, sizeof(buf), "%lld:%02lld:%02lld",
                      static_cast<long long>(h),
                      static_cast<long long>(m),
                      static_cast<long long>(s));
    } else {
        std::snprintf(buf, sizeof(buf), "%lld:%02lld",
                      static_cast<long long>(m),
                      static_cast<long long>(s));
    }
    return buf;
}

// UTF-8 路径 -> 归一化绝对路径（UTF-8 输出）
std::string normalizePath(const std::string& utf8) {
    std::error_code ec;
    auto p = std::filesystem::absolute(
        std::filesystem::path(std::u8string(
            reinterpret_cast<const char8_t*>(utf8.data()), utf8.size())),
        ec);
    if (ec) return utf8;
    p = p.lexically_normal();
    auto u8 = p.u8string();
    return std::string(u8.begin(), u8.end());
}

// 回调用——设置 finished 标志
void playFinishedCallback(const core::PlaybackFinishedInfo* /*info*/, void* userData) {
    static_cast<std::atomic<bool>*>(userData)->store(true, std::memory_order_release);
}

int64_t wallNowMs() {
    return static_cast<int64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count());
}

int runPlay(const std::string& path) {
    std::atomic<bool> finished{false};
    auto rc = core::playFileAsync(path.c_str(), &playFinishedCallback, &finished);
    if (rc != core::PlayResult::Ok) {
        std::fprintf(stderr, "playFileAsync failed: %d\n", static_cast<int>(rc));
        return 1;
    }

    std::printf("Space = pause/resume, Left/Right = seek -/+ 5s, q = quit\n");
    std::fflush(stdout);

    while (!finished.load(std::memory_order_acquire)) {
        auto dur = core::getDurationMs();
        auto pos = core::getPositionMs();
        if (dur > 0) {
            std::printf("\r%llu / %llu ms (%.1f%%)   ",
                        static_cast<unsigned long long>(pos),
                        static_cast<unsigned long long>(dur),
                        dur > 0 ? pos * 100.0 / dur : 0.0);
            std::fflush(stdout);
        }

#ifdef _WIN32
        if (_kbhit()) {
            int c = _getch();
            if (c == ' ') {
                if (core::isPlaying()) core::pause();
                else core::resume();
            } else if (c == 'q' || c == 'Q') {
                core::stop();
            } else if (c == 0 || c == 0xE0) {
                int c2 = _getch();
                if (c2 == 0x4B) {
                    auto pos = core::getPositionMs();
                    core::seek(pos > 5000 ? pos - 5000 : 0);
                } else if (c2 == 0x4D) {
                    core::seek(core::getPositionMs() + 5000);
                }
            }
        }
#endif
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    std::printf("\n");
    return 0;
}

bool openStore(core::library::LibraryStore& store, const std::string& dbPath) {
    auto err = store.open(dbPath.c_str());
    if (err != core::library::StoreError::Ok) {
        std::fprintf(stderr, "无法打开数据库 %s：%s\n",
                     dbPath.c_str(),
                     core::library::toString(err).c_str());
        return false;
    }
    return true;
}

int runScan(const std::string& dbPath, const std::string& dir) {
    core::library::LibraryStore store;
    if (!openStore(store, dbPath)) return 2;

    std::string norm = core::library::normalizePath(dir);
    std::printf("登记曲库根并执行全库扫描（scanDirectory 已移除）：%s\n", norm.c_str());
    if (!store.upsertLibraryFolder(norm, true)) {
        std::fprintf(stderr, "登记曲库目录失败\n");
        return 1;
    }
    auto stats = core::library::LibraryScanner::scanLibrary(store);
    if (stats.cancelled) std::printf("扫描被取消\n");
    std::printf("完成。\n");
    std::printf("  发现文件：%d\n", stats.enumerated);
    std::printf("  新建曲目：%d\n", stats.inserted);
    std::printf("  关联文件：%d\n", stats.linked);
    std::printf("  未变化：  %d\n", stats.skipped);
    std::printf("  失败：    %d\n", stats.failed);
    return 0;
}

int runList(const std::string& dbPath) {
    core::library::LibraryStore store;
    if (!openStore(store, dbPath)) return 2;

    auto tracks = store.listAllTracks();
    std::printf("曲目（%zu）：\n", tracks.size());
    for (size_t i = 0; i < tracks.size(); ++i) {
        const auto& t = tracks[i];
        std::printf("  id=%lld  %s — %s [%s] (%s)",
                    static_cast<long long>(t.id),
                    t.title.c_str(),
                    t.artist_name.c_str(),
                    t.album_title.c_str(),
                    formatDuration(t.duration_ms).c_str());
        if (!t.has_local_file) std::printf("  [缺失]");
        std::printf("\n");
    }
    return 0;
}

int runAlbums(const std::string& dbPath) {
    core::library::LibraryStore store;
    if (!openStore(store, dbPath)) return 2;

    auto albums = store.listAlbums();
    std::printf("专辑（%zu）：\n", albums.size());
    for (size_t i = 0; i < albums.size(); ++i) {
        const auto& a = albums[i];
        std::printf("  %3zu. %s — %s",
                    i + 1, a.title.c_str(), a.artist_name.c_str());
        if (a.year > 0) std::printf(" (%d)", a.year);
        std::printf("  [%d 首]\n", a.track_count);
    }
    return 0;
}

int runArtists(const std::string& dbPath) {
    core::library::LibraryStore store;
    if (!openStore(store, dbPath)) return 2;

    auto artists = store.listArtists();
    std::printf("艺术家（%zu）：\n", artists.size());
    for (size_t i = 0; i < artists.size(); ++i) {
        const auto& a = artists[i];
        std::printf("  %3zu. %s  [%d 首曲目, %d 张专辑]\n",
                    i + 1, a.name.c_str(), a.track_count, a.album_count);
    }
    return 0;
}

int runSearch(const std::string& dbPath, const std::string& kw) {
    core::library::LibraryStore store;
    if (!openStore(store, dbPath)) return 2;

    auto hits = store.searchTracks(kw);
    std::printf("搜索 \"%s\"（%zu 条结果）：\n", kw.c_str(), hits.size());
    for (size_t i = 0; i < hits.size(); ++i) {
        const auto& t = hits[i];
        std::printf("  id=%lld  %s — %s [%s] (%s)",
                    static_cast<long long>(t.id),
                    t.title.c_str(),
                    t.artist_name.c_str(),
                    t.album_title.c_str(),
                    formatDuration(t.duration_ms).c_str());
    }
    return 0;
}

int runPlayTrack(const std::string& dbPath, int64_t track_id) {
    core::library::LibraryStore store;
    if (!openStore(store, dbPath)) return 2;

    auto track = store.getTrackById(track_id);
    if (!track) {
        std::fprintf(stderr, "track %lld 不存在\n", static_cast<long long>(track_id));
        return 3;
    }

    std::printf("播放：%s — %s\n",
                track->title.c_str(), track->artist_name.c_str());

    const int64_t playStartMs = wallNowMs();
    auto info = core::playFile(track->file_path.c_str());

    if (info.result == core::PlayResult::Ok || info.result == core::PlayResult::Stopped) {
        store.recordPlay(track_id, playStartMs, info.played_ms);
        std::printf("已记录播放：played_ms=%lld\n",
                    static_cast<long long>(info.played_ms));
    } else {
        std::fprintf(stderr, "播放失败：result=%d\n", static_cast<int>(info.result));
        return 4;
    }
    return 0;
}

int runPlayQueue(const std::string& dbPath, const std::string& start_uid) {
    core::library::LibraryStore store;
    if (!openStore(store, dbPath)) return 2;

    auto items = store.getQueueItems();
    if (items.empty()) {
        std::fprintf(stderr, "play queue is empty\n");
        return 3;
    }

    // 找起始索引：优先用显式传的 uid，其次用 queue current
    size_t startIdx = 0;
    if (!start_uid.empty()) {
        bool found = false;
        for (size_t i = 0; i < items.size(); ++i) {
            if (items[i].uid == start_uid) {
                startIdx = i;
                found = true;
                break;
            }
        }
        if (!found) {
            std::fprintf(stderr, "uid %s not found in queue\n", start_uid.c_str());
            return 3;
        }
    } else {
        auto cur = store.getQueueCurrent();
        if (!cur.uid.empty()) {
            for (size_t i = 0; i < items.size(); ++i) {
                if (items[i].uid == cur.uid) {
                    startIdx = i;
                    break;
                }
            }
        }
    }

    for (size_t i = startIdx; i < items.size(); ++i) {
        const auto& item = items[i];

        if (item.track_id < 0 || item.file_path.empty()) {
            std::fprintf(stderr, "skipping missing track: uid=%s\n",
                         item.uid.c_str());
            continue;
        }

        store.setQueueCurrent(item.uid, 0);
        std::printf("播放 [%zu/%zu]：%s — %s (%s)\n",
                    i + 1, items.size(),
                    item.title.c_str(),
                    item.artist_name.c_str(),
                    formatDuration(item.duration_ms).c_str());
        std::fflush(stdout);

        const int64_t playStartMs = wallNowMs();
        auto info = core::playFile(item.file_path.c_str());

        store.recordPlay(item.track_id, playStartMs, info.played_ms);

        if (info.result == core::PlayResult::DecodeFail) {
            std::printf("  解码失败，跳过\n");
            continue;
        }
        if (info.result != core::PlayResult::Ok) {
            std::printf("停止：result=%d (played_ms=%lld)\n",
                        static_cast<int>(info.result),
                        static_cast<long long>(info.played_ms));
            break;
        }
    }

    store.clearQueueCurrent();
    return 0;
}

int runPlaylists(const std::string& dbPath) {
    core::library::LibraryStore store;
    if (!openStore(store, dbPath)) return 2;

    auto pls = store.listPlaylists();
    std::printf("播放列表（%zu）：\n", pls.size());
    for (const auto& p : pls) {
        std::printf("  id=%lld  %s  [%d 首]",
                    static_cast<long long>(p.id),
                    p.name.c_str(), p.item_count);
        if (!p.description.empty()) {
            std::printf("  — %s", p.description.c_str());
        }
        std::printf("\n");
    }
    return 0;
}

int runPlaylistCreate(const std::string& dbPath, const std::string& name,
                      const std::string& desc) {
    core::library::LibraryStore store;
    if (!openStore(store, dbPath)) return 2;
    int64_t id = store.createPlaylist(name, desc);
    if (id < 0) {
        std::fprintf(stderr, "创建失败\n");
        return 3;
    }
    std::printf("已创建播放列表：id=%lld  %s\n",
                static_cast<long long>(id), name.c_str());
    return 0;
}

int runPlaylistDelete(const std::string& dbPath, int64_t id) {
    core::library::LibraryStore store;
    if (!openStore(store, dbPath)) return 2;
    store.deletePlaylist(id);
    std::printf("已删除播放列表：id=%lld\n", static_cast<long long>(id));
    return 0;
}

int runPlaylistRename(const std::string& dbPath, int64_t id, const std::string& name) {
    core::library::LibraryStore store;
    if (!openStore(store, dbPath)) return 2;
    store.renamePlaylist(id, name);
    std::printf("已改名：id=%lld -> %s\n",
                static_cast<long long>(id), name.c_str());
    return 0;
}

int runPlaylistShow(const std::string& dbPath, int64_t id) {
    core::library::LibraryStore store;
    if (!openStore(store, dbPath)) return 2;

    auto items = store.listPlaylistItems(id);
    std::printf("播放列表 id=%lld 的条目（%zu）：\n",
                static_cast<long long>(id), items.size());
    for (size_t i = 0; i < items.size(); ++i) {
        const auto& it = items[i];
        std::printf("  %3zu. item_id=%lld  ", i + 1,
                    static_cast<long long>(it.id));
        if (it.track_id < 0) {
            std::printf("[缺失] %s", it.ref_file_name.c_str());
        } else {
            std::printf("%s — %s [%s] (%s)",
                        it.title.c_str(),
                        it.artist_name.c_str(),
                        it.album_title.c_str(),
                        formatDuration(it.duration_ms).c_str());
            if (!it.has_local_file) std::printf("  [缺文件]");
        }
        std::printf("\n");
    }
    return 0;
}

int runPlaylistAdd(const std::string& dbPath, int64_t playlist_id, int64_t track_id) {
    core::library::LibraryStore store;
    if (!openStore(store, dbPath)) return 2;
    int64_t item_id = store.addTrackToPlaylist(playlist_id, track_id);
    if (item_id < 0) {
        std::fprintf(stderr, "添加失败（playlist=%lld, track=%lld）\n",
                     static_cast<long long>(playlist_id),
                     static_cast<long long>(track_id));
        return 3;
    }
    std::printf("已添加：item_id=%lld\n", static_cast<long long>(item_id));
    return 0;
}

int runPlaylistRemoveItem(const std::string& dbPath, int64_t item_id) {
    core::library::LibraryStore store;
    if (!openStore(store, dbPath)) return 2;
    store.removePlaylistItem(item_id);
    std::printf("已移除 item_id=%lld\n", static_cast<long long>(item_id));
    return 0;
}

int runReconcile(const std::string& dbPath, int64_t playlist_id) {
    core::library::LibraryStore store;
    if (!openStore(store, dbPath)) return 2;

    core::library::ReconcileStats stats;
    if (playlist_id < 0) {
        stats = store.reconcileAllPlaylistItems();
        std::printf("resolve 所有播放列表：\n");
    } else {
        stats = store.reconcilePlaylistItems(playlist_id);
        std::printf("resolve 播放列表 %lld：\n", static_cast<long long>(playlist_id));
    }
    std::printf("  扫描：%d 条\n", stats.scanned);
    std::printf("  解析成功：%d 条\n", stats.resolved);
    std::printf("  仍未解析：%d 条\n", stats.unresolved);
    return 0;
}

int runQueue(const std::string& dbPath) {
    core::library::LibraryStore store;
    if (!openStore(store, dbPath)) return 2;

    auto items = store.getQueueItems();
    auto cur = store.getQueueCurrent();

    std::printf("播放队列（%zu 条）：\n", items.size());
    for (size_t i = 0; i < items.size(); ++i) {
        const auto& q = items[i];
        bool isCurrent = (!cur.uid.empty() && cur.uid == q.uid);
        std::printf("  %s %2zu. uid=%s  [%s]  ",
                    isCurrent ? ">" : " ",
                    i + 1,
                    q.uid.c_str(),
                    q.origin.c_str());
        if (q.track_id < 0) {
            std::printf("[文件缺失]");
            if (!q.file_name.empty()) std::printf(" %s", q.file_name.c_str());
        } else {
            std::printf("%s — %s [%s] (%s)",
                        q.title.c_str(),
                        q.artist_name.c_str(),
                        q.album_title.c_str(),
                        formatDuration(q.duration_ms).c_str());
            if (!q.has_local_file) std::printf("  [缺文件]");
        }
        if (isCurrent) std::printf("  @%lldms", static_cast<long long>(cur.position_ms));
        std::printf("\n");
    }
    return 0;
}

int runQueueAdd(const std::string& dbPath, int64_t track_id,
                const std::string& origin) {
    core::library::LibraryStore store;
    if (!openStore(store, dbPath)) return 2;
    int64_t id = store.addToQueue(track_id, origin);
    if (id < 0) {
        std::fprintf(stderr, "加入队列失败\n");
        return 3;
    }
    std::printf("已加入队列：queue_id=%lld\n", static_cast<long long>(id));
    return 0;
}

int runQueueRemove(const std::string& dbPath, const std::string& uid) {
    core::library::LibraryStore store;
    if (!openStore(store, dbPath)) return 2;
    store.removeFromQueue(uid);
    std::printf("已移除队列条目：%s\n", uid.c_str());
    return 0;
}

int runQueueClear(const std::string& dbPath) {
    core::library::LibraryStore store;
    if (!openStore(store, dbPath)) return 2;
    store.clearQueue();
    std::printf("已清空队列\n");
    return 0;
}

int runQueueSetCurrent(const std::string& dbPath, const std::string& uid,
                       int64_t pos_ms) {
    core::library::LibraryStore store;
    if (!openStore(store, dbPath)) return 2;
    store.setQueueCurrent(uid, pos_ms);
    std::printf("已设置 current：uid=%s  position=%lldms\n",
                uid.c_str(), static_cast<long long>(pos_ms));
    return 0;
}

int runSetRating(const std::string& dbPath, int64_t track_id, int rating) {
    core::library::LibraryStore store;
    if (!openStore(store, dbPath)) return 2;
    auto track = store.getTrackById(track_id);
    if (!track) {
        std::fprintf(stderr, "track %lld 不存在\n", static_cast<long long>(track_id));
        return 3;
    }
    store.setTrackRating(track->work_key, rating);
    std::printf("已设置评分：%s — %s  = %d 星\n",
                track->title.c_str(), track->artist_name.c_str(), rating);
    return 0;
}

int runGetRating(const std::string& dbPath, int64_t track_id) {
    core::library::LibraryStore store;
    if (!openStore(store, dbPath)) return 2;
    auto track = store.getTrackById(track_id);
    if (!track) {
        std::fprintf(stderr, "track %lld 不存在\n", static_cast<long long>(track_id));
        return 3;
    }
    int rating = store.getTrackRating(track->work_key);
    std::printf("评分：%s — %s  = %d 星\n",
                track->title.c_str(), track->artist_name.c_str(), rating);
    return 0;
}

int runRecordPlay(const std::string& dbPath, int64_t track_id, int64_t played_ms) {
    core::library::LibraryStore store;
    if (!openStore(store, dbPath)) return 2;
    // 手动补记没有真实起播时刻，用当前时刻减去播放时长近似开始时间
    if (!store.recordPlay(track_id, wallNowMs() - played_ms, played_ms)) {
        std::fprintf(stderr, "记录播放失败\n");
        return 4;
    }
    std::printf("已记录：track=%lld, played_ms=%lld\n",
                static_cast<long long>(track_id),
                static_cast<long long>(played_ms));
    return 0;
}

int runHistory(const std::string& dbPath, int limit) {
    core::library::LibraryStore store;
    if (!openStore(store, dbPath)) return 2;
    auto h = store.listPlayHistory(limit);
    std::printf("播放历史（最近 %zu 条）：\n", h.size());
    for (size_t i = 0; i < h.size(); ++i) {
        const auto& r = h[i];
        std::printf("  %2zu. %s — %s  (%s)%s\n",
                    i + 1,
                    r.title_snapshot.c_str(),
                    r.artist_snapshot.c_str(),
                    formatDuration(r.played_ms).c_str(),
                    r.counted ? " [counted]" : "");
    }
    return 0;
}

int runTopPlayed(const std::string& dbPath, int limit) {
    core::library::LibraryStore store;
    if (!openStore(store, dbPath)) return 2;
    auto top = store.getTopPlayed(limit);
    std::printf("播放次数排行（Top %zu）：\n", top.size());
    for (size_t i = 0; i < top.size(); ++i) {
        const auto& r = top[i];
        // stats_key 的格式是 "artist\x1ftitle"，显示时替换分隔符
        std::string display = r.stats_key;
        for (auto& c : display) {
            if (c == '\x1f') { display = display.substr(0, display.find('\x1f')) + " — " + display.substr(display.find('\x1f') + 1); break; }
        }
        std::printf("  %2zu. %s  [%lld 次, %s]\n",
                    i + 1,
                    display.c_str(),
                    static_cast<long long>(r.play_count),
                    formatDuration(r.total_played_ms).c_str());
    }
    return 0;
}

int runStats(const std::string& dbPath) {
    core::library::LibraryStore store;
    if (!openStore(store, dbPath)) return 2;
    auto sum = store.getStatsSummary();
    std::printf("曲库统计：\n");
    std::printf("  总播放次数：%lld\n", static_cast<long long>(sum.total_plays));
    std::printf("  总收听时长：%s\n", formatDuration(sum.total_played_ms).c_str());
    std::printf("  总曲目数：  %lld\n", static_cast<long long>(sum.total_tracks));
    return 0;
}

int runAddFolder(const std::string& dbPath, const std::string& path, bool checked) {
    core::library::LibraryStore store;
    if (!openStore(store, dbPath)) return 2;
    std::string norm = normalizePath(path);
    store.upsertLibraryFolder(norm, checked);
    std::printf("已%s：%s\n", checked ? "勾选" : "取消勾选", norm.c_str());
    return 0;
}

int runRemoveFolder(const std::string& dbPath, const std::string& path) {
    core::library::LibraryStore store;
    if (!openStore(store, dbPath)) return 2;
    std::string norm = normalizePath(path);
    store.removeLibraryFolder(norm);
    std::printf("已删除：%s\n", norm.c_str());
    return 0;
}

int runFolders(const std::string& dbPath) {
    core::library::LibraryStore store;
    if (!openStore(store, dbPath)) return 2;
    auto folders = store.listLibraryFolders();
    std::printf("曲库文件夹（%zu）：\n", folders.size());
    for (const auto& f : folders) {
        std::printf("  [%s] %s\n", f.checked ? "✓" : " ", f.path.c_str());
    }
    return 0;
}

int runScanLibrary(const std::string& dbPath) {
    core::library::LibraryStore store;
    if (!openStore(store, dbPath)) return 2;

    std::printf("扫描曲库...\n");
    auto stats = core::library::LibraryScanner::scanLibrary(store);
    std::printf("完成。\n");
    std::printf("  发现文件：%d\n", stats.enumerated);
    std::printf("  新建曲目：%d\n", stats.inserted);
    std::printf("  关联文件：%d\n", stats.linked);
    std::printf("  未变化：  %d\n", stats.skipped);
    std::printf("  失败：    %d\n", stats.failed);
    return 0;
}



} // namespace

int main(int argc, char** argv) {
#ifdef _WIN32
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCP(CP_UTF8);
    auto args = getUtf8Args();
#else
    auto args = getUtf8Args(argc, argv);
#endif

    // 先剥离 --db <path>
    std::string dbPath = "musicplayer3.db";
    std::vector<std::string> rest;
    for (size_t i = 1; i < args.size(); ++i) {
        if (args[i] == "--db" && i + 1 < args.size()) {
            dbPath = args[i + 1];
            ++i;
        } else {
            rest.push_back(args[i]);
        }
    }

    if (rest.empty()) {
        printUsage();
        return 1;
    }

    const std::string& cmd = rest[0];

    if (cmd == "--scan") {
        if (rest.size() < 2) {
            std::fprintf(stderr, "用法：MusicPlayer3 --scan <dir>\n");
            return 1;
        }
        return runScan(dbPath, rest[1]);
    }
    if (cmd == "--playlists")        return runPlaylists(dbPath);
    if (cmd == "--playlist-create") {
        if (rest.size() < 2) { std::fprintf(stderr, "用法：--playlist-create <name> [desc]\n"); return 1; }
        std::string desc = (rest.size() >= 3) ? rest[2] : "";
        return runPlaylistCreate(dbPath, rest[1], desc);
    }
    if (cmd == "--playlist-delete") {
        if (rest.size() < 2) { std::fprintf(stderr, "用法：--playlist-delete <id>\n"); return 1; }
        return runPlaylistDelete(dbPath, std::stoll(rest[1]));
    }
    if (cmd == "--playlist-rename") {
        if (rest.size() < 3) { std::fprintf(stderr, "用法：--playlist-rename <id> <name>\n"); return 1; }
        return runPlaylistRename(dbPath, std::stoll(rest[1]), rest[2]);
    }
    if (cmd == "--playlist-show") {
        if (rest.size() < 2) { std::fprintf(stderr, "用法：--playlist-show <id>\n"); return 1; }
        return runPlaylistShow(dbPath, std::stoll(rest[1]));
    }
    if (cmd == "--playlist-add") {
        if (rest.size() < 3) { std::fprintf(stderr, "用法：--playlist-add <pid> <track_id>\n"); return 1; }
        return runPlaylistAdd(dbPath, std::stoll(rest[1]), std::stoll(rest[2]));
    }
    if (cmd == "--playlist-remove-item") {
        if (rest.size() < 2) { std::fprintf(stderr, "用法：--playlist-remove-item <item_id>\n"); return 1; }
        return runPlaylistRemoveItem(dbPath, std::stoll(rest[1]));
    }
    if (cmd == "--reconcile") {
        int64_t pid = (rest.size() >= 2) ? std::stoll(rest[1]) : -1;
        return runReconcile(dbPath, pid);
    }
    if (cmd == "--reconcile") {
        int64_t pid = (rest.size() >= 2) ? std::stoll(rest[1]) : -1;
        return runReconcile(dbPath, pid);
    }
    if (cmd == "--queue")        return runQueue(dbPath);
    if (cmd == "--queue-add") {
        if (rest.size() < 2) { std::fprintf(stderr, "用法：--queue-add <track_id> [origin]\n"); return 1; }
        std::string origin = (rest.size() >= 3) ? rest[2] : "user";
        return runQueueAdd(dbPath, std::stoll(rest[1]), origin);
    }
    if (cmd == "--queue-remove") {
        if (rest.size() < 2) { std::fprintf(stderr, "用法：--queue-remove <uid>\n"); return 1; }
        return runQueueRemove(dbPath, rest[1]);
    }
    if (cmd == "--queue-clear")  return runQueueClear(dbPath);
    if (cmd == "--queue-current") {
        if (rest.size() < 3) { std::fprintf(stderr, "用法：--queue-current <uid> <pos_ms>\n"); return 1; }
        return runQueueSetCurrent(dbPath, rest[1], std::stoll(rest[2]));
    }
    if (cmd == "--rate") {
        if (rest.size() < 3) { std::fprintf(stderr, "用法：--rate <track_id> <0-5>\n"); return 1; }
        return runSetRating(dbPath, std::stoll(rest[1]), std::stoi(rest[2]));
    }
    if (cmd == "--rating") {
        if (rest.size() < 2) { std::fprintf(stderr, "用法：--rating <track_id>\n"); return 1; }
        return runGetRating(dbPath, std::stoll(rest[1]));
    }
    if (cmd == "--record-play") {
        if (rest.size() < 3) { std::fprintf(stderr, "用法：--record-play <track_id> <ms>\n"); return 1; }
        return runRecordPlay(dbPath, std::stoll(rest[1]), std::stoll(rest[2]));
    }
    if (cmd == "--history") {
        int limit = (rest.size() >= 2) ? std::stoi(rest[1]) : 100;
        return runHistory(dbPath, limit);
    }
    if (cmd == "--top-played") {
        int limit = (rest.size() >= 2) ? std::stoi(rest[1]) : 20;
        return runTopPlayed(dbPath, limit);
    }
    if (cmd == "--stats") return runStats(dbPath);
    if (cmd == "--list")    return runList(dbPath);
    if (cmd == "--albums")  return runAlbums(dbPath);
    if (cmd == "--artists") return runArtists(dbPath);
    if (cmd == "--search") {
        if (rest.size() < 2) {
            std::fprintf(stderr, "用法：MusicPlayer3 --search <keyword>\n");
            return 1;
        }
        return runSearch(dbPath, rest[1]);
    }
    if (cmd == "--play-track") {
        if (rest.size() < 2) { std::fprintf(stderr, "用法：--play-track <track_id>\n"); return 1; }
        return runPlayTrack(dbPath, std::stoll(rest[1]));
    }
    if (cmd == "--play-queue") {
        std::string startUid = (rest.size() >= 2) ? rest[1] : "";
        return runPlayQueue(dbPath, startUid);
    }
    if (cmd == "--add-folder") {
        if (rest.size() < 2) {
            std::fprintf(stderr, "用法：MusicPlayer3 --add-folder <dir> [--unchecked]\n");
            return 1;
        }
        bool checked = true;
        if (rest.size() >= 3 && rest[2] == "--unchecked") checked = false;
        return runAddFolder(dbPath, rest[1], checked);
    }
    if (cmd == "--remove-folder") {
        if (rest.size() < 2) {
            std::fprintf(stderr, "用法：MusicPlayer3 --remove-folder <dir>\n");
            return 1;
        }
        return runRemoveFolder(dbPath, rest[1]);
    }
    if (cmd == "--folders")      return runFolders(dbPath);
    if (cmd == "--scan-library") return runScanLibrary(dbPath);

    if (cmd == "--help" || cmd == "-h") {
        printUsage();
        return 0;
    }

    // 否则当作音频文件路径，播放
    return runPlay(rest[0]);
}