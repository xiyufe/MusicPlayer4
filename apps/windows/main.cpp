#include "core.h"
#include "library_store.h"
#include "scanner.h"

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
        "\n"
        "选项：\n"
        "  --db <path>                        指定数据库文件（默认 musicplayer3.db）\n"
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

int runPlay(const std::string& path) {
    std::thread player([path]() {
        core::playFile(path.c_str());
    });

    std::printf("Space = pause/resume, Left/Right = seek -/+ 5s, q = quit\n");
    std::fflush(stdout);

    bool wasActive = false;
    while (true) {
        auto dur = core::getDurationMs();
        if (dur > 0) wasActive = true;
        if (wasActive && dur == 0) break;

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
                break;
            } else if (c == 0 || c == 0xE0) {
                int c2 = _getch();
                if (c2 == 0x4B) {          // 左箭头
                    auto pos = core::getPositionMs();
                    core::seek(pos > 5000 ? pos - 5000 : 0);
                } else if (c2 == 0x4D) {   // 右箭头
                    core::seek(core::getPositionMs() + 5000);
                }
            }
        }
#endif
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    player.join();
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

    std::printf("扫描：%s\n", dir.c_str());
    auto stats = core::library::scanDirectory(store, dir);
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
        std::printf("  %3zu. %s — %s [%s] (%s)",
                    i + 1,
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
        std::printf("  %3zu. %s — %s [%s] (%s)\n",
                    i + 1,
                    t.title.c_str(),
                    t.artist_name.c_str(),
                    t.album_title.c_str(),
                    formatDuration(t.duration_ms).c_str());
    }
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
    auto stats = core::library::scanLibrary(store);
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