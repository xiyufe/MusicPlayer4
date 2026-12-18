#include "core.h"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <string>
#include <thread>

#ifdef _WIN32
#include <windows.h>
#include <shellapi.h>
#include <conio.h>

static std::string getUtf8Arg(int index) {
    int argc = 0;
    LPWSTR* argvW = CommandLineToArgvW(GetCommandLineW(), &argc);
    std::string result;
    if (argvW && index < argc) {
        int len = WideCharToMultiByte(CP_UTF8, 0, argvW[index], -1,
                                      nullptr, 0, nullptr, nullptr);
        if (len > 0) {
            result.resize(len - 1);
            WideCharToMultiByte(CP_UTF8, 0, argvW[index], -1,
                                result.data(), len, nullptr, nullptr);
        }
    }
    if (argvW) LocalFree(argvW);
    return result;
}
#endif

int main(int argc, char** argv) {
#ifdef _WIN32
    (void)argc; (void)argv;
    std::string path = getUtf8Arg(1);
#else
    std::string path = argc >= 2 ? argv[1] : "";
#endif
    if (path.empty()) {
        std::printf("Usage: MusicPlayer3 <audiofile>\n");
        return 1;
    }

    std::thread player([path]() {
        core::playFile(path.c_str());
    });

    std::printf("Space = pause/resume, Left/Right = seek -/+ 5s, q = quit\n");
    std::fflush(stdout);

    bool wasActive = false;
    while (true) {
        auto dur = core::getDurationMs();
        if (dur > 0) wasActive = true;
        if (wasActive && dur == 0) break;  // 播放结束，g_activeState 已清空

        auto pos = core::getPositionMs();
        if (dur > 0) {
            std::printf("\r%llu / %llu ms (%.1f%%)   ",
                        (unsigned long long)pos, (unsigned long long)dur,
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
                // Windows 箭头键是两字节序列
                int c2 = _getch();
                if (c2 == 0x4B) {        // 左箭头
                    auto pos = core::getPositionMs();
                    core::seek(pos > 5000 ? pos - 5000 : 0);
                } else if (c2 == 0x4D) { // 右箭头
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