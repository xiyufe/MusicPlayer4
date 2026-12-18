#pragma once
#include <cstdint>

namespace core {

// 播放一个 UTF-8 编码的本地文件，阻塞到播完或被 stop() 打断
// 返回 0 成功，非 0 失败
int playFile(const char* utf8Path);

// 请求停止当前播放（线程安全，可在任意线程调用）
void stop();

// 暂停 / 恢复（线程安全）
void pause();
void resume();

// 跳转到指定毫秒位置（线程安全，异步执行）
void seek(uint64_t positionMs);

// 已播放毫秒数（近似，含设备缓冲延迟）
uint64_t getPositionMs();

// 曲目总时长毫秒数；尚未解析出时返回 0
uint64_t getDurationMs();

// 当前是否处于"正在播放"状态（暂停或已播完时为 false）
bool isPlaying();

}