#include "stream_avio.h"

extern "C" {
#include "libavutil/mem.h"
}

#include <algorithm>
#include <cerrno>
#include <cstdio>

namespace core_detail {

namespace {
constexpr int kAvioBufferSize = 32 * 1024;  // 32KB 缓冲，减少跨回调边界的 read 调用频次
}  // namespace

CallbackAvio::CallbackAvio(const core::StreamSource& source,
                           const std::atomic<bool>* stopFlag) noexcept
    : source_(source), stopFlag_(stopFlag) {
    auto* rawBuf = static_cast<unsigned char*>(av_malloc(kAvioBufferSize));
    if (!rawBuf) return;

    avio_ = avio_alloc_context(rawBuf, kAvioBufferSize,
                               0,  // write_flag = 0：只读流
                               this,
                               &CallbackAvio::read_cb,
                               nullptr,  // 不支持写
                               &CallbackAvio::seek_cb);
    if (!avio_) {
        av_free(rawBuf);
        return;
    }
    // avio_alloc_context 默认 seekable 未必符合自定义流：必须显式按是否有 seek 回调设置，
    // 否则 demuxer（如 WAV）会把流当不可 seek 管道，导致无法定位或读取卡死。
    avio_->seekable = (source_.seek != nullptr) ? AVIO_SEEKABLE_NORMAL : 0;
}

CallbackAvio::~CallbackAvio() {
    reset();
}

void CallbackAvio::reset() noexcept {
    if (!avio_) return;
    // avio_alloc_context 的调用方拥有 buffer 所有权：必须自己释放 buffer，再释放 AVIOContext 结构体。
    // 注意不要在 avformat_close_input 之前把 avio_ 指针悬空，应由上层先关 fmt 再调本函数。
    av_freep(&avio_->buffer);
    avio_context_free(&avio_);
    avio_ = nullptr;
    pos_ = 0;
}

int CallbackAvio::read_cb(void* opaque, uint8_t* buf, int size) {
    auto* self = static_cast<CallbackAvio*>(opaque);
    if (!self || !self->source_.read || size <= 0) return AVERROR(EINVAL);
    if (self->stopFlag_ && self->stopFlag_->load(std::memory_order_acquire)) {
        return AVERROR_EXIT;
    }

    int64_t n = 0;
    try {
        n = self->source_.read(self->source_.opaque, buf, static_cast<int64_t>(size));
    } catch (...) {
        // C 回调不得让 C++ 异常越过边界进入 FFmpeg
        return AVERROR(EIO);
    }

    if (n > 0) {
        n = std::min<int64_t>(n, static_cast<int64_t>(size));  // 防御返回超大值的异常回调
        self->pos_ += n;
        return static_cast<int>(n);
    }
    // 关键教训（B 踩坑记录）：EOF 必须返回 AVERROR_EOF，绝不能返回 0！
    // 返回 0 会让 FFmpeg fill_buffer 认为“这次没读到，下次再试”并在 find_stream_info 里死循环挂死。
    if (n == 0) return AVERROR_EOF;
    return (n == AVERROR_EXIT) ? AVERROR_EXIT : AVERROR(EIO);
}

int64_t CallbackAvio::seek_cb(void* opaque, int64_t offset, int whence) {
    auto* self = static_cast<CallbackAvio*>(opaque);
    if (!self) return AVERROR(EINVAL);
    if (self->stopFlag_ && self->stopFlag_->load(std::memory_order_acquire)) {
        return AVERROR_EXIT;
    }

    try {
        // 1) AVSEEK_SIZE：只询问流总大小，绝不可调用 source.seek 移动读指针，也不改变 pos_
        if (whence & AVSEEK_SIZE) {
            if (!self->source_.size) return AVERROR(ENOSYS);
            const int64_t sz = self->source_.size(self->source_.opaque);
            return (sz >= 0) ? sz : AVERROR(ENOSYS);
        }

        // 2) 普通定位：mask 掉 FFmpeg 内部的 AVSEEK_FORCE 标志，只传标准 SEEK_SET/CUR/END 给纯 C 回调
        if (!self->source_.seek) return AVERROR(ENOSYS);
        const int cleanWhence = whence & ~AVSEEK_FORCE;
        const int64_t newPos = self->source_.seek(self->source_.opaque, offset, cleanWhence);
        if (newPos < 0) return AVERROR(EIO);
        self->pos_ = newPos;
        return newPos;
    } catch (...) {
        return AVERROR(EIO);
    }
}

}  // namespace core_detail
