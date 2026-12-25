#pragma once
// 内部适配器：把纯 C StreamSource 回调包装成 FFmpeg 自定义 AVIOContext。
// 不进公开 core.h。适配器只持有 StreamSource 的一份拷贝用于读写，
// 绝不自行调用 source.close——close 所有权由会话/调用方独占管理，保证恰好释放一次。

#include <atomic>
#include <cstdint>

extern "C" {
#include "libavformat/avformat.h"
}

#include "core.h"

namespace core_detail {

class CallbackAvio {
public:
    // stopFlag 可选：非空时一旦 *stopFlag == true，read 回调立即返回 AVERROR_EXIT 中止阻塞读取。
    explicit CallbackAvio(const core::StreamSource& source,
                          const std::atomic<bool>* stopFlag = nullptr) noexcept;
    ~CallbackAvio();

    CallbackAvio(const CallbackAvio&) = delete;
    CallbackAvio& operator=(const CallbackAvio&) = delete;
    CallbackAvio(CallbackAvio&&) = delete;
    CallbackAvio& operator=(CallbackAvio&&) = delete;

    // 失败（内存分配失败）时返回 nullptr；有效时指针在本对象析构/reset 前一直有效
    AVIOContext* context() const noexcept { return avio_; }
    int64_t position() const noexcept { return pos_; }

    // 释放 AVIOContext 及其内部缓冲区（不调用 source.close）。可重复调用，幂等。
    void reset() noexcept;

private:
    static int read_cb(void* opaque, uint8_t* buf, int size);
    static int64_t seek_cb(void* opaque, int64_t offset, int whence);

    core::StreamSource source_{};
    const std::atomic<bool>* stopFlag_ = nullptr;
    AVIOContext* avio_ = nullptr;
    int64_t pos_ = 0;
};

}  // namespace core_detail
