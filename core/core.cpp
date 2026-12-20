#define MINIAUDIO_IMPLEMENTATION //miniaudio 是单头库，定义这个宏之后，才会包含它的实现代码，否则只有声明
#include "miniaudio.h"

extern "C" {
#include "libavformat/avformat.h"
#include "libavcodec/avcodec.h"
#include "libswresample/swresample.h"
#include "libavutil/channel_layout.h"
#include "libavutil/opt.h"
}

#include "core.h"

#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>   //Decoder 持有 path 拷贝
#include <thread>
#include <vector>

namespace {

// ---------- FFmpeg 资源 RAII ----------
struct FormatCtxDeleter {
    void operator()(AVFormatContext* p) const { if (p) avformat_close_input(&p); }
};
struct CodecCtxDeleter {
    void operator()(AVCodecContext* p) const { if (p) avcodec_free_context(&p); }
};
struct SwrDeleter {
    void operator()(SwrContext* p) const { if (p) swr_free(&p); }
};
struct PacketDeleter {
    void operator()(AVPacket* p) const { if (p) av_packet_free(&p); }
};
struct FrameDeleter {
    void operator()(AVFrame* p) const { if (p) av_frame_free(&p); }
};

using FormatCtxPtr = std::unique_ptr<AVFormatContext, FormatCtxDeleter>;
using CodecCtxPtr  = std::unique_ptr<AVCodecContext, CodecCtxDeleter>;
using SwrPtr       = std::unique_ptr<SwrContext, SwrDeleter>;
using PacketPtr    = std::unique_ptr<AVPacket, PacketDeleter>;
using FramePtr     = std::unique_ptr<AVFrame, FrameDeleter>;

struct ChannelLayoutGuard {
    AVChannelLayout layout;
    ChannelLayoutGuard() { std::memset(&layout, 0, sizeof(layout)); }
    ~ChannelLayoutGuard() { av_channel_layout_uninit(&layout); }
    ChannelLayoutGuard(const ChannelLayoutGuard&) = delete;
    ChannelLayoutGuard& operator=(const ChannelLayoutGuard&) = delete;
};

// ---------- 调参常量 ----------
namespace tuning {
    // 缓冲
    constexpr int    kRingBufferSeconds    = 2;      // 环形缓冲区大小（秒）
    constexpr double kPrebufferSeconds     = 0.2;    // 预缓冲水位（秒）

    // 轮询间隔
    constexpr auto kPollMs              = std::chrono::milliseconds(10);  // 主循环/预缓冲/待机轮询
    constexpr auto kTailPollMs          = std::chrono::milliseconds(10);  // playFile 收尾等待播空
    constexpr auto kTailPausedMs        = std::chrono::milliseconds(50);  // playFile 收尾暂停时

    // 背压等待（writePcm 缓冲区满时）
    constexpr auto kBackpressureMs       = std::chrono::milliseconds(20);
    constexpr auto kBackpressurePausedMs = std::chrono::milliseconds(50);

    // 收尾
    constexpr auto kTailAfterPeriodMs    = std::chrono::milliseconds(20);  // 尾部 period 后额外余量
    constexpr auto kLastPeriodFallbackMs = std::chrono::milliseconds(50);  // internalPeriodSizeInFrames 为 0 时回退
}

// ---------- 日志回调 ----------
void ffmpeg_log_callback(void* ptr, int level, const char* fmt, va_list vl) {
    if (level == AV_LOG_WARNING) {
        va_list vl2;
        va_copy(vl2, vl);
        char buf[512];
        std::vsnprintf(buf, sizeof(buf), fmt, vl2);
        va_end(vl2);
        if (std::strstr(buf, "Could not update timestamps") != nullptr ||
            std::strstr(buf, "Could not find codec parameters") != nullptr) {
            return;
        }
    }
    av_log_default_callback(ptr, level, fmt, vl);
}

// ---------- 播放状态 ----------
struct PlaybackState {
    ma_device device;
    ma_pcm_rb rb;
    std::atomic<bool> inSeek{false};
    std::atomic<bool> canSeek{false};
    ma_uint32 prebufferFrames = 0;

    std::atomic<bool> eof{false};
    std::atomic<bool> stop{false};
    std::atomic<bool> paused{false};

    std::atomic<uint64_t> seekCmd{0};
    std::atomic<uint64_t> seekBasePtsMs{0};
    bool needCaptureSeekBase = true;

    std::atomic<uint64_t> framesPlayed{0};
    std::atomic<uint64_t> durationMs{0};
    int channels = 2;
    int sampleRate = 48000;
    std::atomic<int> decodeError{0};
};

int interrupt_cb(void* opaque) {
    auto* state = static_cast<PlaybackState*>(opaque);
    if (state->stop.load(std::memory_order_relaxed)) return 1;
    if (state->canSeek.load(std::memory_order_relaxed)
        && state->seekCmd.load(std::memory_order_relaxed) != 0
        && !state->inSeek.load(std::memory_order_relaxed)) return 1;
    return 0;
}

std::mutex g_apiMutex;
PlaybackState* g_activeState = nullptr;
std::atomic<bool> g_playing{false};

// ---------- 音频回调 ----------
void data_callback(ma_device* pDevice, void* pOutput,
                   const void* pInput, ma_uint32 frameCount) {
    (void)pInput;
    auto* state = static_cast<PlaybackState*>(pDevice->pUserData);
    float* out = static_cast<float*>(pOutput);
    ma_uint32 framesRemaining = frameCount;
    ma_uint32 writtenFrames = 0;

    while (framesRemaining > 0) {
        ma_uint32 framesToRead = framesRemaining;
        void* pReadData = nullptr;
        ma_pcm_rb_acquire_read(&state->rb, &framesToRead, &pReadData);
        if (framesToRead == 0) break;
        std::memcpy(out + writtenFrames * state->channels, pReadData,
                    framesToRead * state->channels * sizeof(float));
        ma_pcm_rb_commit_read(&state->rb, framesToRead);
        writtenFrames += framesToRead;
        framesRemaining -= framesToRead;
    }

    if (writtenFrames > 0) {
        state->framesPlayed.fetch_add(writtenFrames, std::memory_order_relaxed);
    }

    if (writtenFrames < frameCount) {
        std::memset(out + writtenFrames * state->channels, 0,
                    (frameCount - writtenFrames) * state->channels * sizeof(float));
    }
}

bool writePcm(PlaybackState& state, const float* data, ma_uint32 frameCount) {
    ma_uint32 remaining = frameCount;
    const float* src = data;
    while (remaining > 0 && !state.stop.load(std::memory_order_relaxed)) {
        if (state.seekCmd.load(std::memory_order_relaxed) != 0) return false;
        ma_uint32 framesToWrite = remaining;
        void* pWriteData = nullptr;
        ma_pcm_rb_acquire_write(&state.rb, &framesToWrite, &pWriteData);
        if (framesToWrite == 0) {
            auto wait = state.paused.load(std::memory_order_relaxed)
                ? tuning::kBackpressurePausedMs
                : tuning::kBackpressureMs;
            std::this_thread::sleep_for(wait);
            continue;
        }
        std::memcpy(pWriteData, src, framesToWrite * state.channels * sizeof(float));
        ma_pcm_rb_commit_write(&state.rb, framesToWrite);
        src += framesToWrite * state.channels;
        remaining -= framesToWrite;
    }
    return true;
}

// ============================================================
// Decoder：一次播放会话的解码/重采样/seek 完整逻辑
// ============================================================
class Decoder {
public:
    Decoder(const char* path, PlaybackState* state)
        : path_(path), state_(state) {}

    void run();

private:
    // 初始化阶段
    bool openInput();        // alloc format + open input + find stream + 解析时长
    bool openDecoder();      // find codec + alloc context + parameters + open
    bool initResampler();    // channel layout + swr alloc + swr init

    // 主循环与辅助
    void decodeUntilEnd();   // 解码到 EOF / stop / 错误
    void drainAllAvailable();// 从解码器 drain 所有可读帧
    bool drainFrame(AVFrame* f); // 单帧：捕获 PTS + 重采样 + writePcm
    void flushDecoder();     // flush 解码器
    void flushResampler();   // flush 重采样器
    bool waitForSeekOrStop();// EOF 后待机等 seek/stop
    void doSeek(uint64_t targetMs);

    // 成员声明顺序决定析构逆序：outBuf_ / frame_ → pkt_ → swr_ → outLayout_ → decCtx_ → fmt_
    std::string path_;
    PlaybackState* state_ = nullptr;

    FormatCtxPtr fmt_;
    CodecCtxPtr decCtx_;
    ChannelLayoutGuard outLayout_;
    SwrPtr swr_;
    PacketPtr pkt_;
    FramePtr frame_;
    std::vector<float> outBuf_;

    AVStream* stream_ = nullptr;
    int audioIdx_ = -1;
};

bool Decoder::openInput() {
    AVFormatContext* rawFmt = avformat_alloc_context();
    if (!rawFmt) {
        std::fprintf(stderr, "avformat_alloc_context failed\n");
        state_->decodeError.store(AVERROR(ENOMEM), std::memory_order_relaxed);
        state_->eof.store(true, std::memory_order_relaxed);
        return false;
    }
    rawFmt->interrupt_callback.callback = interrupt_cb;
    rawFmt->interrupt_callback.opaque = state_;

    int ret = avformat_open_input(&rawFmt, path_.c_str(), nullptr, nullptr);
    if (ret < 0) {
        // 失败时 rawFmt 已被 FFmpeg 置 nullptr，无需手动 close
        if (ret == AVERROR_EXIT && state_->stop.load(std::memory_order_relaxed)) {
            state_->eof.store(true, std::memory_order_relaxed);
            return false;
        }
        char errbuf[AV_ERROR_MAX_STRING_SIZE] = {0};
        av_strerror(ret, errbuf, sizeof(errbuf));
        std::fprintf(stderr, "avformat_open_input failed: %s (path=%s)\n", errbuf, path_.c_str());
        state_->decodeError.store(ret, std::memory_order_relaxed);
        state_->eof.store(true, std::memory_order_relaxed);
        return false;
    }
    fmt_ = FormatCtxPtr(rawFmt);

    ret = avformat_find_stream_info(fmt_.get(), nullptr);
    if (ret < 0) {
        if (ret == AVERROR_EXIT && state_->stop.load(std::memory_order_relaxed)) {
            state_->eof.store(true, std::memory_order_relaxed);
            return false;
        }
        std::fprintf(stderr, "avformat_find_stream_info failed\n");
        state_->decodeError.store(ret, std::memory_order_relaxed);
        state_->eof.store(true, std::memory_order_relaxed);
        return false;
    }

    audioIdx_ = av_find_best_stream(fmt_.get(), AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
    if (audioIdx_ < 0) {
        std::fprintf(stderr, "No audio stream\n");
        state_->decodeError.store(AVERROR_UNKNOWN, std::memory_order_relaxed);
        state_->eof.store(true, std::memory_order_relaxed);
        return false;
    }
    stream_ = fmt_->streams[audioIdx_];

    if (stream_->duration != AV_NOPTS_VALUE) {
        double dur = stream_->duration * av_q2d(stream_->time_base);
        state_->durationMs.store(static_cast<uint64_t>(dur * 1000.0), std::memory_order_relaxed);
    } else if (fmt_->duration != AV_NOPTS_VALUE) {
        state_->durationMs.store(static_cast<uint64_t>(
            av_rescale_q(fmt_->duration, AV_TIME_BASE_Q, AVRational{1, 1000})),
            std::memory_order_relaxed);
    }

    return true;
}

bool Decoder::openDecoder() {
    const AVCodec* codec = avcodec_find_decoder(stream_->codecpar->codec_id);
    if (!codec) {
        std::fprintf(stderr, "avcodec_find_decoder failed: codec_id=%d\n",
                     static_cast<int>(stream_->codecpar->codec_id));
        state_->decodeError.store(AVERROR_DECODER_NOT_FOUND, std::memory_order_relaxed);
        state_->eof.store(true, std::memory_order_relaxed);
        return false;
    }

    decCtx_ = CodecCtxPtr(avcodec_alloc_context3(codec));
    avcodec_parameters_to_context(decCtx_.get(), stream_->codecpar);
    int ret = avcodec_open2(decCtx_.get(), codec, nullptr);
    if (ret < 0) {
        std::fprintf(stderr, "avcodec_open2 failed\n");
        state_->decodeError.store(ret, std::memory_order_relaxed);
        state_->eof.store(true, std::memory_order_relaxed);
        return false;
    }
    return true;
}

bool Decoder::initResampler() {
    av_channel_layout_default(&outLayout_.layout, state_->channels);

    SwrContext* rawSwr = nullptr;
    int ret = swr_alloc_set_opts2(
        &rawSwr,
        &outLayout_.layout, AV_SAMPLE_FMT_FLT, state_->sampleRate,
        &decCtx_->ch_layout, decCtx_->sample_fmt, decCtx_->sample_rate,
        0, nullptr);
    if (ret < 0) {
        std::fprintf(stderr, "swr_alloc_set_opts2 failed\n");
        state_->decodeError.store(ret, std::memory_order_relaxed);
        state_->eof.store(true, std::memory_order_relaxed);
        return false;
    }
    swr_ = SwrPtr(rawSwr);
    ret = swr_init(swr_.get());
    if (ret < 0) {
        std::fprintf(stderr, "swr_init failed\n");
        state_->decodeError.store(ret, std::memory_order_relaxed);
        state_->eof.store(true, std::memory_order_relaxed);
        return false;
    }
    return true;
}

bool Decoder::drainFrame(AVFrame* f) {
    if (state_->needCaptureSeekBase) {
        int64_t pts = f->best_effort_timestamp;
        if (pts == AV_NOPTS_VALUE) pts = f->pts;
        if (pts == AV_NOPTS_VALUE) pts = 0;
        uint64_t baseMs = static_cast<uint64_t>(
            av_rescale_q(pts, stream_->time_base, AVRational{1, 1000}));
        state_->seekBasePtsMs.store(baseMs, std::memory_order_relaxed);
        state_->needCaptureSeekBase = false;
    }

    int64_t delay = swr_get_delay(swr_.get(), decCtx_->sample_rate);
    int outSamples = static_cast<int>(
        av_rescale_rnd(delay + f->nb_samples,
                       state_->sampleRate, decCtx_->sample_rate, AV_ROUND_UP));
    int outSize = outSamples * state_->channels;
    if (static_cast<int>(outBuf_.size()) < outSize) outBuf_.resize(outSize);

    uint8_t* outData[1] = { reinterpret_cast<uint8_t*>(outBuf_.data()) };
    int converted = swr_convert(swr_.get(), outData, outSamples,
                                const_cast<const uint8_t**>(f->data), f->nb_samples);
    if (converted > 0) {
        return writePcm(*state_, outBuf_.data(), static_cast<ma_uint32>(converted));
    }
    return true;
}

void Decoder::drainAllAvailable() {
    while (avcodec_receive_frame(decCtx_.get(), frame_.get()) >= 0) {
        if (state_->stop.load(std::memory_order_relaxed)) {
            av_frame_unref(frame_.get());
            break;
        }
        if (!drainFrame(frame_.get())) {
            av_frame_unref(frame_.get());
            break;
        }
    }
}

void Decoder::doSeek(uint64_t targetMs) {
    state_->inSeek.store(true, std::memory_order_relaxed);

    {
        std::lock_guard<std::mutex> lk(g_apiMutex);
        if (state_->stop.load(std::memory_order_relaxed)) {
            state_->inSeek.store(false, std::memory_order_relaxed);
            return;
        }
        ma_device_stop(&state_->device);
    }

    ma_pcm_rb_reset(&state_->rb);

    int64_t targetTs = av_rescale_q(
        static_cast<int64_t>(targetMs),
        AVRational{1, 1000},
        stream_->time_base);
    int seekRet = av_seek_frame(fmt_.get(), audioIdx_, targetTs, AVSEEK_FLAG_BACKWARD);
    if (seekRet < 0) {
        if (state_->stop.load(std::memory_order_relaxed)) {
            state_->inSeek.store(false, std::memory_order_relaxed);
            return;
        }
        char errbuf[AV_ERROR_MAX_STRING_SIZE] = {0};
        av_strerror(seekRet, errbuf, sizeof(errbuf));
        std::fprintf(stderr, "av_seek_frame failed: %s\n", errbuf);
        state_->decodeError.store(seekRet, std::memory_order_relaxed);
        state_->stop.store(true, std::memory_order_relaxed);
        state_->inSeek.store(false, std::memory_order_relaxed);
        return;
    }
    avcodec_flush_buffers(decCtx_.get());
    swr_close(swr_.get());
    swr_init(swr_.get());

    state_->framesPlayed.store(0, std::memory_order_relaxed);
    state_->needCaptureSeekBase = true;

    {
        std::lock_guard<std::mutex> lk(g_apiMutex);
        if (!state_->paused.load(std::memory_order_relaxed)
            && !state_->stop.load(std::memory_order_relaxed)) {
            ma_device_start(&state_->device);
        }
    }
    state_->inSeek.store(false, std::memory_order_relaxed);
}

void Decoder::decodeUntilEnd() {
    bool pktPending = false;
    while (!state_->stop.load(std::memory_order_relaxed)) {
        // seek 检查：若有 pending packet 先释放，再执行 seek
        if (state_->seekCmd.load(std::memory_order_relaxed) != 0) {
            if (pktPending) {
                av_packet_unref(pkt_.get());
                pktPending = false;
            }
            uint64_t cmd = state_->seekCmd.exchange(0, std::memory_order_relaxed);
            doSeek(cmd & 0x7FFFFFFFFFFFFFFFULL);
            continue;
        }

        // 没有待发 packet 就取一个新包
        if (!pktPending) {
            int ret = av_read_frame(fmt_.get(), pkt_.get());
            if (ret == AVERROR_EXIT) {
                if (state_->stop.load(std::memory_order_relaxed)) break;
                if (state_->seekCmd.load(std::memory_order_relaxed) != 0) continue;
                break;
            }
            if (ret == AVERROR_EOF) break;
            if (ret < 0) {
                state_->decodeError.store(ret, std::memory_order_relaxed);
                state_->eof.store(true, std::memory_order_relaxed);
                break;
            }
            if (pkt_->stream_index != audioIdx_) {
                av_packet_unref(pkt_.get());
                continue;
            }
            pktPending = true;
        }

        // 尝试发送 pending packet
        int ret = avcodec_send_packet(decCtx_.get(), pkt_.get());
        if (ret == AVERROR(EAGAIN)) {
            // 解码器输入满，pkt 未被接收——先读帧腾空间，下轮重试 send
            drainAllAvailable();
            continue;
        }

        // 非 EAGAIN：pkt 已被消费或不可恢复，释放它
        av_packet_unref(pkt_.get());
        pktPending = false;
        if (ret < 0) continue;

        drainAllAvailable();
    }

    if (pktPending) {
        av_packet_unref(pkt_.get());
    }
}

void Decoder::flushDecoder() {
    drainAllAvailable();
    int ret = avcodec_send_packet(decCtx_.get(), nullptr);
    if (ret == AVERROR(EAGAIN)) {
        drainAllAvailable();
        ret = avcodec_send_packet(decCtx_.get(), nullptr);
    }
    if (ret >= 0) {
        drainAllAvailable();
    }
}

void Decoder::flushResampler() {
    int64_t delay = swr_get_delay(swr_.get(), decCtx_->sample_rate);
    int outSamples = static_cast<int>(
        av_rescale_rnd(delay, state_->sampleRate, decCtx_->sample_rate, AV_ROUND_UP));
    if (outSamples > 0) {
        int outSize = outSamples * state_->channels;
        if (static_cast<int>(outBuf_.size()) < outSize) outBuf_.resize(outSize);
        uint8_t* outData[1] = { reinterpret_cast<uint8_t*>(outBuf_.data()) };
        int converted = swr_convert(swr_.get(), outData, outSamples, nullptr, 0);
        if (converted > 0) {
            writePcm(*state_, outBuf_.data(), static_cast<ma_uint32>(converted));
        }
    }
}

bool Decoder::waitForSeekOrStop() {
    while (!state_->stop.load(std::memory_order_relaxed)) {
        if (state_->seekCmd.load(std::memory_order_relaxed) != 0) {
            return true;
        }
        std::this_thread::sleep_for(tuning::kPollMs);
    }
    return false;
}

void Decoder::run() {
    if (!openInput()) return;
    if (!openDecoder()) return;
    if (!initResampler()) return;

    pkt_ = PacketPtr(av_packet_alloc());
    frame_ = FramePtr(av_frame_alloc());

    state_->canSeek.store(true, std::memory_order_relaxed);

    while (!state_->stop.load(std::memory_order_relaxed)) {
        decodeUntilEnd();

        if (state_->stop.load(std::memory_order_relaxed)) break;
        if (state_->decodeError.load(std::memory_order_relaxed) != 0) break;

        // 解码到 EOF：flush 解码器 + 重采样器
        flushDecoder();
        flushResampler();
        state_->eof.store(true, std::memory_order_relaxed);

        // 待机：等 seek 或 stop
        if (!waitForSeekOrStop()) break;

        // seek 了——清 eof、执行 seek、回外层循环
        state_->eof.store(false, std::memory_order_relaxed);
        uint64_t cmd = state_->seekCmd.exchange(0, std::memory_order_relaxed);
        doSeek(cmd & 0x7FFFFFFFFFFFFFFFULL);
    }
    // 退出时不需要手动释放任何 FFmpeg 资源——unique_ptr 自动析构
}

void decode_thread(const char* path, PlaybackState* state) {
    Decoder decoder(path, state);
    decoder.run();
}

} // namespace

namespace core {

void stop() {
    std::lock_guard<std::mutex> lk(g_apiMutex);
    if (!g_activeState) return;
    g_activeState->stop.store(true, std::memory_order_relaxed);
}

void pause() {
    std::lock_guard<std::mutex> lk(g_apiMutex);
    if (!g_activeState) return;
    auto* s = g_activeState;
    if (s->paused.exchange(true, std::memory_order_relaxed)) return;
    ma_device_stop(&s->device);
}

void resume() {
    std::lock_guard<std::mutex> lk(g_apiMutex);
    if (!g_activeState) return;
    auto* s = g_activeState;
    if (!s->paused.exchange(false, std::memory_order_relaxed)) return;
    ma_device_start(&s->device);
}

void seek(uint64_t positionMs) {
    std::lock_guard<std::mutex> lk(g_apiMutex);
    if (!g_activeState) return;
    g_activeState->seekCmd.store((1ULL << 63) | (positionMs & 0x7FFFFFFFFFFFFFFFULL),
                                 std::memory_order_relaxed);
}

uint64_t getPositionMs() {
    std::lock_guard<std::mutex> lk(g_apiMutex);
    if (!g_activeState) return 0;
    auto* s = g_activeState;
    uint64_t frames = s->framesPlayed.load(std::memory_order_relaxed);
    uint64_t offsetMs = frames * 1000 / static_cast<uint64_t>(s->sampleRate);
    return s->seekBasePtsMs.load(std::memory_order_relaxed) + offsetMs;
}

uint64_t getDurationMs() {
    std::lock_guard<std::mutex> lk(g_apiMutex);
    if (!g_activeState) return 0;
    return g_activeState->durationMs.load(std::memory_order_relaxed);
}

bool isPlaying() {
    std::lock_guard<std::mutex> lk(g_apiMutex);
    if (!g_activeState) return false;
    auto* s = g_activeState;
    if (s->paused.load(std::memory_order_relaxed)) return false;
    if (s->decodeError.load(std::memory_order_relaxed) != 0) return false;
    if (s->eof.load(std::memory_order_relaxed) && ma_pcm_rb_available_read(&s->rb) == 0)
        return false;
    return true;
}

PlayResult playFile(const char* utf8Path) {
    if (!utf8Path || utf8Path[0] == '\0') {
        std::fprintf(stderr, "playFile: invalid path (null or empty)\n");
        return PlayResult::InvalidArg;
    }

    if (g_playing.exchange(true, std::memory_order_acq_rel)) {
        std::fprintf(stderr, "playFile: already playing\n");
        return PlayResult::AlreadyPlaying;
    }

    struct PlayingGuard {
        ~PlayingGuard() { g_playing.store(false, std::memory_order_release); }
    } playingGuard;

    static std::once_flag logInit;
    std::call_once(logInit, []() {
        av_log_set_callback(ffmpeg_log_callback);
    });

    auto state = std::make_unique<PlaybackState>();

    ma_device_config cfg = ma_device_config_init(ma_device_type_playback);
    cfg.playback.format = ma_format_f32;
    cfg.playback.channels = 2;
    cfg.sampleRate = 48000;
    cfg.dataCallback = data_callback;
    cfg.pUserData = state.get();

//    cfg.wasapi.noAutoConvertSRC = MA_TRUE; // 仅在 WASAPI 后端生效，其他平台忽略
    //默认情况下（noAutoConvertSRC = false），当设备采样率与请求的 48kHz 不匹配时，WASAPI 会使用操作系统内置的重采样器来适配
    //设置 MA_TRUE 会禁用这一行为，强迫 miniaudio 使用自己的重采样器

    if (ma_device_init(nullptr, &cfg, &state->device) != MA_SUCCESS) {
        // 第一次尝试：请求 48kHz 立体声
        cfg.playback.format   = ma_format_f32;
        cfg.playback.channels = 2;
        cfg.sampleRate        = 48000;

        ma_result result = ma_device_init(nullptr, &cfg, &state->device);

        if (result != MA_SUCCESS) {
            std::fprintf(stderr, "48kHz init failed, retrying with device defaults...\n");

            // 第二次尝试：让 miniaudio 使用设备原生配置
            // 将 channels、sampleRate、format 设为 0（或保持 format=f32，但 channels/sampleRate 设为 0）
            cfg.playback.channels = 0;   // 0 = 设备默认
            cfg.sampleRate        = 0;   // 0 = 设备默认

            result = ma_device_init(nullptr, &cfg, &state->device);
        }

        if (result != MA_SUCCESS) {
            std::fprintf(stderr, "Failed to init playback device even with defaults\n");
            return PlayResult::DeviceInitFail;
        }
    }

    state->channels = state->device.playback.channels;
    state->sampleRate = state->device.sampleRate;

    if (ma_pcm_rb_init(ma_format_f32, state->channels,
                       static_cast<ma_uint32>(state->sampleRate * tuning::kRingBufferSeconds),
                       nullptr, nullptr, &state->rb) != MA_SUCCESS) {
        std::fprintf(stderr, "Failed to init ring buffer\n");
        ma_device_uninit(&state->device);
        return PlayResult::DeviceInitFail;
    }
    state->prebufferFrames = static_cast<ma_uint32>(
        state->sampleRate * tuning::kPrebufferSeconds);
    std::thread decoder(decode_thread, utf8Path, state.get());

    while (ma_pcm_rb_available_read(&state->rb) < state->prebufferFrames
        && !state->eof.load(std::memory_order_relaxed)
        && !state->stop.load(std::memory_order_relaxed)) {
        std::this_thread::sleep_for(tuning::kPollMs);
    }

    if (ma_device_start(&state->device) != MA_SUCCESS) {
        std::fprintf(stderr, "Failed to start device\n");
        state->stop.store(true, std::memory_order_relaxed);
        decoder.join();
        ma_pcm_rb_uninit(&state->rb);
        ma_device_uninit(&state->device);
        return PlayResult::DeviceStartFail;
    }

    {
        std::lock_guard<std::mutex> lk(g_apiMutex);
        g_activeState = state.get();
    }

    while (!state->stop.load(std::memory_order_relaxed)) {
        if (state->paused.load(std::memory_order_relaxed)) {
            std::this_thread::sleep_for(tuning::kTailPausedMs);
            continue;
        }
        if (state->eof.load(std::memory_order_relaxed)
            && ma_pcm_rb_available_read(&state->rb) == 0) {
            break;
        }
        std::this_thread::sleep_for(tuning::kTailPollMs);
    }
    state->stop.store(true, std::memory_order_relaxed);
    decoder.join();

    ma_uint32 lastPeriodFrames = state->device.playback.internalPeriodSizeInFrames;
    std::chrono::milliseconds tailWait;
    if (lastPeriodFrames > 0) {
        tailWait = std::chrono::milliseconds(
            lastPeriodFrames * 1000 / state->sampleRate);
    } else {
        tailWait = tuning::kLastPeriodFallbackMs;
    }
    std::this_thread::sleep_for(tailWait + tuning::kTailAfterPeriodMs);

    {
        std::lock_guard<std::mutex> lk(g_apiMutex);
        g_activeState = nullptr;
        ma_device_uninit(&state->device);
        ma_pcm_rb_uninit(&state->rb);
    }

    if (state->decodeError.load(std::memory_order_relaxed) != 0) {
        return PlayResult::DecodeFail;
    }
    return PlayResult::Ok;
}

} // namespace core