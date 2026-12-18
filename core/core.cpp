#define MINIAUDIO_IMPLEMENTATION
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
#include <mutex>
#include <thread>
#include <vector>

namespace {

// 过滤 mp3float 的两条无害警告，避免污染 stderr
void ffmpeg_log_callback(void* ptr, int level, const char* fmt, va_list vl) {
    if (level <= AV_LOG_WARNING) {
        va_list vl2;
        va_copy(vl2, vl);
        char buf[512];
        std::vsnprintf(buf, sizeof(buf), fmt, vl2);
        va_end(vl2);
        if (std::strstr(buf, "Could not update timestamps") != nullptr) {
            return;
        }
    }
    av_log_default_callback(ptr, level, fmt, vl);
}

struct PlaybackState {
    ma_device device;
    ma_pcm_rb rb;
    std::atomic<bool> eof{false};
    std::atomic<bool> stop{false};
    std::atomic<bool> paused{false};
    std::atomic<bool> seekRequested{false};
    std::atomic<uint64_t> seekTargetMs{0};
    std::atomic<uint64_t> framesPlayed{0};
    std::atomic<uint64_t> durationMs{0};
    int channels = 2;
    int sampleRate = 48000;
};

std::atomic<PlaybackState*> g_activeState{nullptr};

// 音频回调：只做 acquire_read / memcpy / commit_read，无锁、无分配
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

    // 缓冲区空了就补静音
    if (writtenFrames < frameCount) {
        std::memset(out + writtenFrames * state->channels, 0,
                    (frameCount - writtenFrames) * state->channels * sizeof(float));
    }
}

// 解码线程写入：缓冲区满时短暂等待，直到写完或 stop
// 返回 false 表示被 seek 打断，当前 chunk 剩余数据放弃
bool writePcm(PlaybackState& state, const float* data, ma_uint32 frameCount) {
    ma_uint32 remaining = frameCount;
    const float* src = data;
    while (remaining > 0 && !state.stop.load()) {
        if (state.seekRequested.load()) {
            return false;
        }
        ma_uint32 framesToWrite = remaining;
        void* pWriteData = nullptr;
        ma_pcm_rb_acquire_write(&state.rb, &framesToWrite, &pWriteData);
        if (framesToWrite == 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            continue;
        }
        std::memcpy(pWriteData, src, framesToWrite * state.channels * sizeof(float));
        ma_pcm_rb_commit_write(&state.rb, framesToWrite);
        src += framesToWrite * state.channels;
        remaining -= framesToWrite;
    }
return true;
}

void decode_thread(const char* path, PlaybackState* state) {
    AVFormatContext* fmt = nullptr;
    int ret = avformat_open_input(&fmt, path, nullptr, nullptr);
    if (ret < 0) {
        char errbuf[AV_ERROR_MAX_STRING_SIZE] = {0};
        av_strerror(ret, errbuf, sizeof(errbuf));
        std::fprintf(stderr, "avformat_open_input failed: %s (path=%s)\n", errbuf, path);
        state->eof = true;
        return;
    }
    if (avformat_find_stream_info(fmt, nullptr) < 0) {
        std::fprintf(stderr, "avformat_find_stream_info failed\n");
        avformat_close_input(&fmt);
        state->eof = true;
        return;
    }

    int audioIdx = av_find_best_stream(fmt, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
    if (audioIdx < 0) {
        std::fprintf(stderr, "No audio stream\n");
        avformat_close_input(&fmt);
        state->eof = true;
        return;
    }

    AVStream* stream = fmt->streams[audioIdx];

    // 解析曲目时长
    if (stream->duration != AV_NOPTS_VALUE) {
        double dur = stream->duration * av_q2d(stream->time_base);
        state->durationMs.store(static_cast<uint64_t>(dur * 1000.0));
    } else if (fmt->duration != AV_NOPTS_VALUE) {
        state->durationMs.store(static_cast<uint64_t>(fmt->duration / 1000));
    }

    const AVCodec* codec = avcodec_find_decoder(stream->codecpar->codec_id);
    AVCodecContext* decCtx = avcodec_alloc_context3(codec);
    avcodec_parameters_to_context(decCtx, stream->codecpar);
    if (avcodec_open2(decCtx, codec, nullptr) < 0) {
        std::fprintf(stderr, "avcodec_open2 failed\n");
        avcodec_free_context(&decCtx);
        avformat_close_input(&fmt);
        state->eof = true;
        return;
    }

    AVChannelLayout outLayout;
    av_channel_layout_default(&outLayout, state->channels);

    SwrContext* swr = nullptr;
    ret = swr_alloc_set_opts2(
        &swr,
        &outLayout, AV_SAMPLE_FMT_FLT, state->sampleRate,
        &decCtx->ch_layout, decCtx->sample_fmt, decCtx->sample_rate,
        0, nullptr);
    if (ret < 0 || swr_init(swr) < 0) {
        std::fprintf(stderr, "swr init failed\n");
        av_channel_layout_uninit(&outLayout);
        swr_free(&swr);
        avcodec_free_context(&decCtx);
        avformat_close_input(&fmt);
        state->eof = true;
        return;
    }

    AVPacket* pkt = av_packet_alloc();
    AVFrame* frame = av_frame_alloc();
    std::vector<float> outBuf;

    auto drainFrame = [&](AVFrame* f) -> bool {
        int64_t delay = swr_get_delay(swr, decCtx->sample_rate);
        int outSamples = static_cast<int>(
            av_rescale_rnd(delay + f->nb_samples,
                           state->sampleRate, decCtx->sample_rate, AV_ROUND_UP));
        int outSize = outSamples * state->channels;
        if (static_cast<int>(outBuf.size()) < outSize) outBuf.resize(outSize);

        uint8_t* outData[1] = { reinterpret_cast<uint8_t*>(outBuf.data()) };
        int converted = swr_convert(swr, outData, outSamples,
                                    const_cast<const uint8_t**>(f->data), f->nb_samples);
        if (converted > 0) {
            return writePcm(*state, outBuf.data(), static_cast<ma_uint32>(converted));
        }
        return true;
    };

    // 执行一次完整 seek：停设备 → 清 rb → 定位 → flush → 重置位置 → 恢复
    auto doSeek = [&](uint64_t targetMs) {
        bool wasPaused = state->paused.load();
        ma_device_stop(&state->device);
        ma_pcm_rb_reset(&state->rb);

        int64_t targetTs = av_rescale_q(
            static_cast<int64_t>(targetMs),
            AVRational{1, 1000},
            stream->time_base);
        int seekRet = av_seek_frame(fmt, audioIdx, targetTs, AVSEEK_FLAG_BACKWARD);
        if (seekRet < 0) {
            char errbuf[AV_ERROR_MAX_STRING_SIZE] = {0};
            av_strerror(seekRet, errbuf, sizeof(errbuf));
            std::fprintf(stderr, "av_seek_frame failed: %s\n", errbuf);
        }
        avcodec_flush_buffers(decCtx);
        swr_close(swr);
        swr_init(swr);

        state->framesPlayed.store(
            targetMs * static_cast<uint64_t>(state->sampleRate) / 1000);

        if (!wasPaused) {
            ma_device_start(&state->device);
        }
    };

    while (!state->stop.load()) {
        if (state->seekRequested.exchange(false)) {
            doSeek(state->seekTargetMs.load());
            continue;
        }

        ret = av_read_frame(fmt, pkt);
        if (ret < 0) break;
        if (pkt->stream_index != audioIdx) {
            av_packet_unref(pkt);
            continue;
        }
        ret = avcodec_send_packet(decCtx, pkt);
        av_packet_unref(pkt);
        if (ret < 0 && ret != AVERROR(EAGAIN)) continue;

        while (avcodec_receive_frame(decCtx, frame) >= 0) {
            if (state->stop.load()) {
                av_frame_unref(frame);
                break;
            }
            if (!drainFrame(frame)) {
                // writePcm 检测到 seek，放弃当前帧，回主循环处理
                av_frame_unref(frame);
                break;
            }
        }
    }

    // flush 解码器
    avcodec_send_packet(decCtx, nullptr);
    while (avcodec_receive_frame(decCtx, frame) >= 0) drainFrame(frame);

    // flush 重采样器
    {
        int64_t delay = swr_get_delay(swr, decCtx->sample_rate);
        int outSamples = static_cast<int>(
            av_rescale_rnd(delay, state->sampleRate, decCtx->sample_rate, AV_ROUND_UP));
        if (outSamples > 0) {
            int outSize = outSamples * state->channels;
            if (static_cast<int>(outBuf.size()) < outSize) outBuf.resize(outSize);
            uint8_t* outData[1] = { reinterpret_cast<uint8_t*>(outBuf.data()) };
            int converted = swr_convert(swr, outData, outSamples, nullptr, 0);
            if (converted > 0) {
                writePcm(*state, outBuf.data(), static_cast<ma_uint32>(converted));
            }
        }
    }

    state->eof = true;

    av_frame_free(&frame);
    av_packet_free(&pkt);
    av_channel_layout_uninit(&outLayout);
    swr_free(&swr);
    avcodec_free_context(&decCtx);
    avformat_close_input(&fmt);
}

} // namespace

namespace core {

void stop() {
    if (auto* s = g_activeState.load()) {
        s->stop = true;
    }
}

void pause() {
    auto* s = g_activeState.load();
    if (!s) return;
    if (s->paused.exchange(true)) return;  // 已经暂停
    ma_device_stop(&s->device);
}

void resume() {
    auto* s = g_activeState.load();
    if (!s) return;
    if (!s->paused.exchange(false)) return; // 本来就在播
    ma_device_start(&s->device);
}

void seek(uint64_t positionMs) {
    auto* s = g_activeState.load();
    if (!s) return;
    s->seekTargetMs.store(positionMs);
    s->seekRequested.store(true);
}

uint64_t getPositionMs() {
    auto* s = g_activeState.load();
    if (!s) return 0;
    uint64_t frames = s->framesPlayed.load(std::memory_order_relaxed);
    return frames * 1000 / static_cast<uint64_t>(s->sampleRate);
}

uint64_t getDurationMs() {
    auto* s = g_activeState.load();
    if (!s) return 0;
    return s->durationMs.load();
}

bool isPlaying() {
    auto* s = g_activeState.load();
    if (!s) return false;
    if (s->paused.load()) return false;
    if (s->eof.load() && ma_pcm_rb_available_read(&s->rb) == 0) return false;
    return true;
}

int playFile(const char* utf8Path) {
    static std::once_flag logInit;
    std::call_once(logInit, []() {
        av_log_set_callback(ffmpeg_log_callback);
    });//过滤 mp3float 警告

    PlaybackState state;

    ma_device_config cfg = ma_device_config_init(ma_device_type_playback);
    cfg.playback.format = ma_format_f32;
    cfg.playback.channels = 2;
    cfg.sampleRate = 48000;
    cfg.dataCallback = data_callback;
    cfg.pUserData = &state;

    if (ma_device_init(nullptr, &cfg, &state.device) != MA_SUCCESS) {
        std::fprintf(stderr, "Failed to init playback device\n");
        return 2;
    }

    state.channels = state.device.playback.channels;
    state.sampleRate = state.device.sampleRate;

    if (ma_pcm_rb_init(ma_format_f32, state.channels,
                       static_cast<ma_uint32>(state.sampleRate * 2),
                       nullptr, nullptr, &state.rb) != MA_SUCCESS) {
        std::fprintf(stderr, "Failed to init ring buffer\n");
        ma_device_uninit(&state.device);
        return 2;
    }

    std::thread decoder(decode_thread, utf8Path, &state);

    if (ma_device_start(&state.device) != MA_SUCCESS) {
        std::fprintf(stderr, "Failed to start device\n");
        state.stop = true;
        decoder.join();
        ma_pcm_rb_uninit(&state.rb);
        ma_device_uninit(&state.device);
        return 3;
    }

    // 设备已启动，才暴露状态给 UI 线程
    g_activeState.store(&state);

    decoder.join();

    // 等环形缓冲区播完（暂停时保持等待，resume 后继续；stop 时跳出）
    while (!state.stop.load()) {
        if (ma_pcm_rb_available_read(&state.rb) == 0) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    // 先摘掉全局指针，再销毁，避免 UI 线程拿到悬空指针
    g_activeState.store(nullptr);
    ma_device_uninit(&state.device);
    ma_pcm_rb_uninit(&state.rb);
    return 0;
}

} // namespace core