#pragma once
#include <cstdint>

namespace core {

// playFile 的返回值
enum class PlayResult : int {
    Ok             = 0,   // 正常播完或被 stop() 打断
    InvalidArg     = 1,   // 路径为 nullptr 或空串
    DeviceInitFail = 2,   // ma_device_init / ma_pcm_rb_init 失败
    DeviceStartFail = 3,  // ma_device_start 失败
    DecodeFail     = 4,   // 解码失败（open / stream / codec / swr 错误）
    AlreadyPlaying = 5,   // 已有播放实例，拒绝重入
};

PlayResult playFile(const char* utf8Path);

void stop();

void pause();
void resume();

void seek(uint64_t positionMs);

uint64_t getPositionMs();

uint64_t getDurationMs();

bool isPlaying();

}