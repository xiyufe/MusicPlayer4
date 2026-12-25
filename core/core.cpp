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
#include "audio_math.h"
#include "eq_biquad.h"
#include "fade_math.h"
#include "stream_avio.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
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

// ---------- 外部调参配置默认值夹取与预填帧数计算 ----------
int clampInt(int v, int lo, int hi) noexcept {
    return v < lo ? lo : (v > hi ? hi : v);
}
uint32_t clampU32(uint32_t v, uint32_t lo, uint32_t hi) noexcept {
    return v < lo ? lo : (v > hi ? hi : v);
}

core::TuningConfig clampTuning(core::TuningConfig c) noexcept {
    c.ringBufferSeconds    = clampInt(c.ringBufferSeconds, 1, 30);
    c.prebufferMs          = clampU32(c.prebufferMs, 20, 10000);
    c.seekPrebufferMs      = clampU32(c.seekPrebufferMs, 20, 10000);
    c.prebufferMaxWaitMs   = clampU32(c.prebufferMaxWaitMs, 50, 60000);
    c.cvTimeoutMs          = clampU32(c.cvTimeoutMs, 10, 2000);
    c.maxConsecutiveErrors = clampInt(c.maxConsecutiveErrors, 1, 100000);
    c.maxEagainRetries     = clampInt(c.maxEagainRetries, 1, 1000);
    c.streamEagainWaitMs   = clampU32(c.streamEagainWaitMs, 1, 500);
    return c;
}

// 将预填毫秒数换算为帧数，并强制限制在当前 ring 容量的 80% 以内：
// 防止外部把 prebufferMs 配得比 ring 还大，导致预填永远达不到目标而每次白等满 prebufferMaxWaitMs。
ma_uint32 computePrefillFrames(uint32_t prebufferMs, int sampleRate, ma_uint32 ringCapacityFrames) noexcept {
    const uint64_t frames = static_cast<uint64_t>(sampleRate) * prebufferMs / 1000ULL;
    const uint64_t maxAllowed = static_cast<uint64_t>(ringCapacityFrames) * 4ULL / 5ULL;
    return static_cast<ma_uint32>(frames > maxAllowed ? maxAllowed : frames);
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
    std::atomic<bool> userStopped{false};      // 用户主动 stop() 置 true（区分正常 EOF）
    std::atomic<bool> prefillDone{false};      // 预缓冲已完成（区分 starting 与 playing）

    std::atomic<uint64_t> seekSeq{0};        // 单调递增的 seek 请求序号（0 = 从未请求）
    std::atomic<uint64_t> seekTargetMs{0};   // 最新一次 seek 请求的目标毫秒数
    std::atomic<uint64_t> handledSeekSeq{0}; // worker 已认领处理的最新 seek 序号（持久保持，不清零）
    std::atomic<uint64_t> seekBasePtsMs{0};
    bool needCaptureSeekBase = true;         // 仅 worker 线程读写

    // ring 清空握手：只由音频回调（读端）执行 ma_pcm_rb_reset，避免双端并发改 ring 指针
    std::atomic<int> rbFlushState{0};        // 0=空闲, 1=请求清 ring, 2=已清完
    std::mutex seekFlushMtx;
    std::condition_variable seekFlushCv;

    std::atomic<uint64_t> framesPlayed{0};        // 内容位置计数：当前基准内已消费帧（seek 清零）
    std::atomic<uint64_t> totalPlayedFrames{0};   // 发声计数：全会话交给声卡的 PCM 帧（seek 不清，pause 不涨）
    std::atomic<float> targetGain{1.0f};          // 目标线性增益（由 setVolume 的 dB 换算）：setVolume 写、data_callback 读
    float currentGain{1.0f};                      // 当前斜坡起点线性增益：仅音频回调线程读写
    std::atomic<uint64_t> durationMs{0};

    // 过渡淡入淡出：fadeCmd 由控制线程（pause/resume 等）打包发布、data_callback 读取，单原子字不撕裂；
    // 其余 fade* 包络字段仅音频回调线程读写（与 currentGain 同一纪律），fadeAtZero 是供控制侧查询的只读镜像
    std::atomic<uint64_t> fadeCmd{core_detail::pack_fade_command(1.0f, 0, core::FadeCurve::Smooth, true)};
    uint64_t fadeLastCmdWord = core_detail::pack_fade_command(1.0f, 0, core::FadeCurve::Smooth, true);
    float fadeGain{1.0f};
    float fadeStartGain{1.0f};
    float fadeTargetGain{1.0f};
    uint64_t fadeTotalFrames{0};
    uint64_t fadeDoneFrames{0};
    core::FadeCurve fadeCurve{core::FadeCurve::Smooth};
    std::atomic<bool> fadeAtZero{false};

    // 均衡器：pendingEq 由 setEq（控制线程）投递新滤波器组，data_callback（音频线程）取走消费；
    // 其余 eq* 字段与 scratch 仅音频回调线程读写（seek 清 ring 也在同一回调内执行，故无需额外同步）。
    std::atomic<std::shared_ptr<core_detail::EqFilterBank>> pendingEq;
    std::shared_ptr<core_detail::EqFilterBank> eqActive;
    std::shared_ptr<core_detail::EqFilterBank> eqFadingOut;
    uint64_t eqFadeTotalFrames{0};
    uint64_t eqFadeDoneFrames{0};
    std::vector<float> eqScratch;

    std::mutex deviceOpMutex;         // 串行化 ma_device_start/stop/uninit 与 isPlaying 的 rb 读取
    std::atomic<bool> deviceRunning{false};
    std::atomic<bool> deviceStartFailed{false};
    std::atomic<bool> cleanedUp{false}; // device/rb 已 uninit，防止迟到调用方碰已释放 rb
    std::string path;                 // decoder 用——会话结束前始终有效

    // ring 背压与尾部排空的 cv（data_callback 只在锁外 notify_all，绝不持锁进音频回调）
    std::mutex ringMtx;
    std::condition_variable ringCv;

    int channels = 2;
    int sampleRate = 48000;
    std::atomic<int> decodeError{0};

    // 可实时生效的调参原子镜像：由 setTuning 写入（会话创建时初值来自 EngineCore::tuning），仅 worker 读取
    std::atomic<int> maxConsecutiveErrors{32};
    std::atomic<int> maxEagainRetries{16};
    std::atomic<int> cvTimeoutMs{50};
    std::atomic<int> streamEagainWaitMs{5};
    std::atomic<int> prebufferMaxWaitMs{3000};
    std::atomic<ma_uint32> seekPrebufferFrames{9600};  // seek 后预填帧数（默认 0.2s * 48k）
    ma_uint32 ringCapacityFrames = 0;                  // 本会话 ring 容量：startAsync 初始化后只读不变

    // 音源信息快照（openDecoder 成功后写一次）：用 sourceInfoReady 的 release/acquire 保证字符串与数值同步可见
    std::atomic<bool> sourceInfoReady{false};
    std::atomic<int64_t> sourceBitrateBps{0};
    std::atomic<int> sourceSampleRate{0};
    std::atomic<int> sourceChannels{0};
    std::string sourceCodecName;                       // 在 sourceInfoReady 置 true 之前写入，此后永不修改
};

int interrupt_cb(void* opaque) {
    auto* state = static_cast<PlaybackState*>(opaque);
    if (state->stop.load(std::memory_order_acquire)) return 1;
    if (state->canSeek.load(std::memory_order_acquire)) {
        // 仅当存在“尚未被 worker 认领”的更新 seek 时才打断 I/O。
        // handledSeekSeq 单调推进且完成后不清零，因此 seek 完成后正常播放不会被误打断。
        if (state->seekSeq.load(std::memory_order_acquire)
            != state->handledSeekSeq.load(std::memory_order_acquire)) {
            return 1;
        }
    }
    return 0;
}

// 会话聚合：音频/解码共享状态，由 shared_ptr 管理生命周期
struct Session {
    PlaybackState state;
    // playFile 阻塞等待专用：独立于 slotMutex，停止/回调都不用持 slotMutex 通知它
    std::mutex doneMtx;
    std::condition_variable doneCv;
    bool finished = false;
    core::PlaybackFinishedInfo finalInfo{};
    bool isStream = false;                      // true 时用 StreamSource 自定义 AVIO，否则用 path 播放
    core::StreamSource streamSource{};          // isStream 时有效；close 所有权由本会话独占（恰好一次）
};

// 引擎槽位控制块：由 PlayerEngine 和 detached 线程共同持有（shared_ptr），
// 即使 PlayerEngine 先析构（或进程静态析构阶段），后台线程访问的锁与指针依然有效。
struct EngineCore {
    std::mutex slotMutex;
    std::shared_ptr<Session> activeSession;
    std::atomic<bool> slotBusy{false};

    // 调参配置：setTuning/getTuning 持 tuningMtx 读写一致快照；tuningMtx 与 slotMutex 互不嵌套持有
    std::mutex tuningMtx;
    core::TuningConfig tuning{};

    // 均衡器配置快照：setEq/getEq 持 eqMtx 读写；tuningMtx、eqMtx、slotMutex 互不嵌套持有
    std::mutex eqMtx;
    core::EqConfig eqConfig{};

    // 淡入淡出与顺序式交叉淡变配置快照：set/getFadeConfig、set/getCrossfadeConfig 持 fadeMtx 读写；
    // fadeMtx 独立持有、绝不与 slotMutex 等其他锁嵌套，音频回调不获取该锁
    std::mutex fadeMtx;
    core::FadeConfig fadeConfig{};
    core::CrossfadeConfig crossfadeConfig{};
};

// 在音频回调线程执行均衡器块处理（调用前 out 中已是从 ring 拷出的有效 PCM）：
// 1) 取走 setEq 投递的新滤波器组；段数变化、开关切换、旁路切换、连续快速改动全部走同一新旧组交叉淡化；
// 2) 无淡化在途时仅跑当前组（旁路组 process 直接返回，位级直通）；淡化在途时新旧两组并行处理同一输入后线性混音，
//    混音权重在淡化末帧精确到 1.0f，之后释放旧组引用，后续块只剩新组输出（无状态切换台阶）。
void processSessionEq(PlaybackState& state, float* out, std::size_t frames) noexcept {
    const int ch = state.channels;
    if (out == nullptr || frames == 0 || ch <= 0) return;

    auto pending = state.pendingEq.load(std::memory_order_acquire);
    if (pending && pending.get() != state.eqActive.get()) {
        const uint64_t sr = state.sampleRate > 0 ? static_cast<uint64_t>(state.sampleRate) : 48000ULL;
        const uint64_t fadeFrames = static_cast<uint64_t>(pending->crossfadeMs) * sr / 1000ULL;
        if (fadeFrames > 0 && state.eqActive != nullptr) {
            state.eqFadingOut = std::move(state.eqActive);
            state.eqFadeTotalFrames = fadeFrames;
            state.eqFadeDoneFrames = 0;
        } else {
            state.eqFadingOut.reset();
            state.eqFadeTotalFrames = 0;
            state.eqFadeDoneFrames = 0;
        }
        state.eqActive = std::move(pending);
    }

    if (state.eqActive == nullptr) return;

    if (state.eqFadingOut == nullptr || state.eqFadeTotalFrames == 0) {
        state.eqActive->process(out, frames);
        return;
    }

    const std::size_t totalSamples = frames * static_cast<std::size_t>(ch);
    if (state.eqScratch.size() < totalSamples) {
        // 仅首次或遇到更大回调块时扩容一次，此后稳态无分配
        state.eqScratch.resize(totalSamples);
    }
    std::memcpy(state.eqScratch.data(), out, totalSamples * sizeof(float));
    state.eqActive->process(out, frames);
    state.eqFadingOut->process(state.eqScratch.data(), frames);
    core_detail::mix_eq_crossfade(out, state.eqScratch.data(), frames, ch,
                                  state.eqFadeTotalFrames, state.eqFadeDoneFrames);
    state.eqFadeDoneFrames += frames;
    if (state.eqFadeDoneFrames >= state.eqFadeTotalFrames) {
        state.eqFadingOut.reset();
    }
}

namespace {

struct FadeBlockGains {
    float start;
    float end;
};

// 每个音频回调周期调用一次（仅回调线程）：消费新命令并按回调墙钟帧数推进包络。
// 时间基准用 frameCount 而不是实际读到的 writtenFrames：即使 ring 欠载/为空，淡出也保证按时降到 0、绝不卡死。
FadeBlockGains advanceFadeEnvelope(PlaybackState& state, ma_uint32 frameCount) noexcept {
    const uint64_t cmdWord = state.fadeCmd.load(std::memory_order_acquire);
    if (cmdWord != state.fadeLastCmdWord) {
        state.fadeLastCmdWord = cmdWord;
        const core_detail::FadeCommand cmd = core_detail::decode_fade_command(cmdWord);
        const uint64_t total = cmd.immediate
            ? 0ULL
            : core_detail::fade_duration_frames(cmd.durationMs, state.fadeGain, cmd.targetGain,
                                                static_cast<uint32_t>(state.sampleRate));
        state.fadeStartGain = state.fadeGain;
        state.fadeTargetGain = cmd.targetGain;
        state.fadeTotalFrames = total;
        state.fadeDoneFrames = 0;
        state.fadeCurve = cmd.curve;
        if (total == 0) {
            // 立即到位（fadeMs=0 或距离为 0）：块首即目标增益，保证位级硬切/纯静音
            state.fadeGain = cmd.targetGain;
        }
    }

    const float gStart = state.fadeGain;
    if (state.fadeTotalFrames == 0 || state.fadeDoneFrames >= state.fadeTotalFrames) {
        state.fadeGain = state.fadeTargetGain;
    } else {
        uint64_t nextDone = state.fadeDoneFrames + static_cast<uint64_t>(frameCount);
        if (nextDone > state.fadeTotalFrames) nextDone = state.fadeTotalFrames;
        state.fadeDoneFrames = nextDone;
        state.fadeGain = core_detail::fade_gain_at(
            state.fadeStartGain, state.fadeTargetGain, nextDone, state.fadeTotalFrames, state.fadeCurve);
    }
    state.fadeAtZero.store(state.fadeGain == 0.0f && state.fadeTargetGain == 0.0f,
                           std::memory_order_release);
    return {gStart, state.fadeGain};
}

// 暂停中 seek/清 ring 时调用（仅回调线程）：立即取消剩余暂停淡出，把包络钉在精确 0，
// 避免 seek 定位完成后残留淡出继续读 ring，导致位置偏离 seek 目标点。
void snapPauseFadeToZero(PlaybackState& state) noexcept {
    state.fadeLastCmdWord = state.fadeCmd.load(std::memory_order_acquire);
    state.fadeGain = 0.0f;
    state.fadeStartGain = 0.0f;
    state.fadeTargetGain = 0.0f;
    state.fadeTotalFrames = 0;
    state.fadeDoneFrames = 0;
    state.fadeAtZero.store(true, std::memory_order_release);
}

}  // namespace

// ---------- 音频回调 ----------
void data_callback(ma_device* pDevice, void* pOutput,
                   const void* pInput, ma_uint32 frameCount) {
    (void)pInput;
    auto* state = static_cast<PlaybackState*>(pDevice->pUserData);
    float* out = static_cast<float*>(pOutput);
    // seek 清 ring 由本回调（唯一读端）执行：前一个回调已返回，后一个回调不会碰 rb，故无竞态。
    // 即使处于 pause，音频设备仍在跑，本段也会执行，暂停中 seek 同样安全生效。
    if (state->rbFlushState.load(std::memory_order_acquire) == 1) {
        ma_pcm_rb_reset(&state->rb);
        // 同时清零滤波器延迟状态 z1/z2，避免 seek 前旧频段的尾音混回新位置的声音
        if (state->eqActive) state->eqActive->resetStates();
        if (state->eqFadingOut) state->eqFadingOut->resetStates();
        if (state->paused.load(std::memory_order_acquire)) {
            snapPauseFadeToZero(*state);
        }
        state->rbFlushState.store(2, std::memory_order_release);
        state->seekFlushCv.notify_all();
    }
    if (state->stop.load(std::memory_order_acquire)) {
        std::memset(out, 0, frameCount * state->channels * sizeof(float));
        return;
    }
    const bool inSeek = state->inSeek.load(std::memory_order_relaxed);
    const bool paused = state->paused.load(std::memory_order_acquire);
    if (inSeek) {
        // seek 定位中输出静音、不推进位置；若处于暂停则取消剩余暂停淡出，保持定位点精确
        if (paused) snapPauseFadeToZero(*state);
        std::memset(out, 0, frameCount * state->channels * sizeof(float));
        return;
    }

    const FadeBlockGains fg = advanceFadeEnvelope(*state, frameCount);
    if (state->userStopped.load(std::memory_order_acquire)
        && state->fadeTargetGain == 0.0f && state->fadeGain == 0.0f) {
        // stop() 淡出已到精确 0：在回调线程置 stop（release，配对 worker 的 acquire），清空输出并唤醒
        // 卡在 ring 满/尾部等待的 worker 走原有统一收尾，最终 result=Stopped 且恰好回调一次。
        // 只触碰原子量与 condition_variable::notify_all（同下方第417行既有用法），不取任何互斥锁。
        state->stop.store(true, std::memory_order_release);
        std::memset(out, 0, frameCount * state->channels * sizeof(float));
        state->ringCv.notify_all();
        state->seekFlushCv.notify_all();
        return;
    }
    if (paused && state->fadeTargetGain == 0.0f && state->fadeGain == 0.0f) {
        // 暂停淡出已降到精确 0（或 fadeMs=0 立即静音）：输出静音，不从 ring 读帧、不推进 position/played
        std::memset(out, 0, frameCount * state->channels * sizeof(float));
        return;
    }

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
        // 均衡器在 ring 读出后、软件音量斜坡前原地处理；旁路时位级不变
        processSessionEq(*state, out, writtenFrames);

        // 音量斜坡只作用于真正从 ring 读出的有效 PCM：-60 dB 静音（目标增益精确为 0）时也照样读 ring、
        // 推进 playhead 和累计发声帧，绝不走“静音就跳过播放进度”的捷径。
        const float endGain = core_detail::clamp_gain(
            state->targetGain.load(std::memory_order_relaxed));
        core_detail::apply_gain_ramp_f32(out, writtenFrames, state->channels,
                                         state->currentGain, endGain);
        state->currentGain = endGain;

        // 暂停淡出/恢复淡入过渡包络（与软件音量叠乘，作用在 EQ 之后）：
        // 非过渡期间 fg.start == fg.end == 1.0f，apply_gain_ramp_f32 位级直通零修改
        core_detail::apply_gain_ramp_f32(out, writtenFrames, state->channels, fg.start, fg.end);

        state->framesPlayed.fetch_add(writtenFrames, std::memory_order_relaxed);
        state->totalPlayedFrames.fetch_add(writtenFrames, std::memory_order_relaxed);
        // 无锁通知解码端 ring 有空位；notify_all 本身不要求持有 ringMtx
        state->ringCv.notify_all();
    }

    if (writtenFrames < frameCount) {
        std::memset(out + writtenFrames * state->channels, 0,
                    (frameCount - writtenFrames) * state->channels * sizeof(float));
    }
}

bool writePcm(PlaybackState& state, const float* data, ma_uint32 frameCount,
              uint64_t expectedSeq) {
    ma_uint32 remaining = frameCount;
    const float* src = data;
    while (remaining > 0 && !state.stop.load(std::memory_order_acquire)) {
        if (state.seekSeq.load(std::memory_order_acquire) != expectedSeq) return false;
        ma_uint32 framesToWrite = remaining;
        void* pWriteData = nullptr;
        ma_pcm_rb_acquire_write(&state.rb, &framesToWrite, &pWriteData);
        if (framesToWrite == 0) {
            // ring 满：在 cv 上阻塞等待，无自旋。
            // 暂停时 ring 会被蓄满（预存约 2s 音频），之后同样在此挂起，直到 resume/stop/seek 唤醒。
            std::unique_lock<std::mutex> lk(state.ringMtx);
            const auto cvTimeout = std::chrono::milliseconds(state.cvTimeoutMs.load(std::memory_order_relaxed));
            state.ringCv.wait_for(lk, cvTimeout, [&]() {
                return state.stop.load(std::memory_order_acquire)
                    || state.cleanedUp.load(std::memory_order_relaxed)
                    || state.seekSeq.load(std::memory_order_acquire) != expectedSeq
                    || ma_pcm_rb_available_write(&state.rb) > 0;
            });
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
        : path_(path ? path : ""), state_(state) {}
    Decoder(const core::StreamSource& source, PlaybackState* state)
        : state_(state), streamSource_(source), useStream_(true) {}

    bool openAndPrefill(ma_uint32 targetFrames, std::chrono::milliseconds maxWait);
    void runLoop();

private:
    bool openInput();
    bool openDecoder();
    bool initResampler();
    void decodeUntilEnd(ma_uint32 stopAtBufferedFrames = 0);
    void drainAllAvailable();
    bool drainFrame(AVFrame* f);
    void flushDecoder();
    void flushResampler();
    bool waitForSeekOrStop();
    bool performSeek(uint64_t seq, uint64_t targetMs);
    bool hasPendingSeek() const {
        return state_->seekSeq.load(std::memory_order_acquire)
            != state_->handledSeekSeq.load(std::memory_order_acquire);
    }

    uint64_t handledSeq_ = 0;    // 本 Decoder 已处理到的 seek 序号（写入 PCM 的归属序号）
    int64_t trimBeforeUs_ = -1;  // >=0 时丢弃/裁剪早于该微秒时间的帧（仅 seek 后首段生效）
    int consecutiveErrors_ = 0;  // 连续错误计数：每成功解出一帧清零

    void noteDecodeError(const char* stage, int err) {
        ++consecutiveErrors_;
        if (consecutiveErrors_ >= state_->maxConsecutiveErrors.load(std::memory_order_relaxed)) {
            std::fprintf(stderr, "%s failed %d times in a row (last err=%d), aborting decode\n",
                         stage, consecutiveErrors_, err);
            state_->decodeError.store(err != 0 ? err : AVERROR_INVALIDDATA, std::memory_order_relaxed);
            state_->eof.store(true, std::memory_order_relaxed);
        }
    }

    std::string path_;
    PlaybackState* state_ = nullptr;
    core::StreamSource streamSource_{};
    bool useStream_ = false;

    // 声明在 fmt_ 之前：析构时 fmt_（avformat_close_input）先释放，avio_（自定义 pb）后释放，顺序严格安全
    std::unique_ptr<core_detail::CallbackAvio> avio_;
    FormatCtxPtr fmt_;
    CodecCtxPtr decCtx_;
    ChannelLayoutGuard outLayout_;
    SwrPtr swr_;
    PacketPtr pkt_;
    FramePtr frame_;
    std::vector<float> outBuf_;
    std::chrono::steady_clock::time_point prefillDeadline_{};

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

    int ret = 0;
    if (useStream_) {
        avio_ = std::make_unique<core_detail::CallbackAvio>(streamSource_, &state_->stop);
        if (!avio_->context()) {
            avformat_free_context(rawFmt);
            state_->decodeError.store(AVERROR(ENOMEM), std::memory_order_relaxed);
            state_->eof.store(true, std::memory_order_relaxed);
            return false;
        }
        rawFmt->pb = avio_->context();
        rawFmt->flags |= AVFMT_FLAG_CUSTOM_IO;
        ret = avformat_open_input(&rawFmt, nullptr, nullptr, nullptr);
    } else {
        ret = avformat_open_input(&rawFmt, path_.c_str(), nullptr, nullptr);
    }
    if (ret < 0) {
        // avformat_open_input 失败时通常已自行释放并置空 rawFmt；若仍非空兜底释放（custom IO 不会 close pb）。
        if (rawFmt) avformat_free_context(rawFmt);
        avio_.reset();  // 释放自定义 AVIOContext 及其 buffer（此时还未调用 source.close）
        if (ret == AVERROR_EXIT && state_->stop.load(std::memory_order_acquire)) {
            state_->eof.store(true, std::memory_order_relaxed);
            return false;
        }
        char errbuf[AV_ERROR_MAX_STRING_SIZE] = {0};
        av_strerror(ret, errbuf, sizeof(errbuf));
        if (useStream_) {
            std::fprintf(stderr, "stream avformat_open_input failed: %s\n", errbuf);
        } else {
            std::fprintf(stderr, "avformat_open_input failed: %s (path=%s)\n", errbuf, path_.c_str());
        }
        state_->decodeError.store(ret, std::memory_order_relaxed);
        state_->eof.store(true, std::memory_order_relaxed);
        return false;
    }
    fmt_ = FormatCtxPtr(rawFmt);

    ret = avformat_find_stream_info(fmt_.get(), nullptr);
    if (ret < 0) {
        if (ret == AVERROR_EXIT && state_->stop.load(std::memory_order_acquire)) {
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
    // 音频解码单线程即可：包内并行对 MP3/AAC 收益极小，开帧级线程池反而增加排队延迟与线程内存开销
    decCtx_->thread_count = 1;
    int ret = avcodec_open2(decCtx_.get(), codec, nullptr);
    if (ret < 0) {
        std::fprintf(stderr, "avcodec_open2 failed\n");
        state_->decodeError.store(ret, std::memory_order_relaxed);
        state_->eof.store(true, std::memory_order_relaxed);
        return false;
    }

    // 一次性填充音源信息快照（供 getOutputInfo 读取），写完再 release 置 sourceInfoReady=true
    int64_t br = decCtx_->bit_rate;
    if (br <= 0) br = stream_->codecpar->bit_rate;
    if (br <= 0 && fmt_) br = fmt_->bit_rate;
    int ch = decCtx_->ch_layout.nb_channels;
    if (ch <= 0) ch = stream_->codecpar->ch_layout.nb_channels;
    state_->sourceBitrateBps.store(br > 0 ? br : 0, std::memory_order_relaxed);
    state_->sourceSampleRate.store(decCtx_->sample_rate > 0 ? decCtx_->sample_rate : 0, std::memory_order_relaxed);
    state_->sourceChannels.store(ch > 0 ? ch : 0, std::memory_order_relaxed);
    state_->sourceCodecName = (codec->name != nullptr) ? codec->name : avcodec_get_name(decCtx_->codec_id);
    state_->sourceInfoReady.store(true, std::memory_order_release);
    return true;
}

bool Decoder::initResampler() {
    av_channel_layout_default(&outLayout_.layout, state_->channels);

    // AV_CHANNEL_ORDER_UNSPEC 兜底：部分 WAV / 裸流只给 nb_channels 不给标准声道顺序，
    // swr 对 UNSPEC 布局可能拒初始化或映射错位，这里按声道数回退到默认布局。
    AVChannelLayout fallbackInLayout{};
    const AVChannelLayout* inLayout = &decCtx_->ch_layout;
    if (decCtx_->ch_layout.order == AV_CHANNEL_ORDER_UNSPEC || decCtx_->ch_layout.nb_channels <= 0) {
        int ch = decCtx_->ch_layout.nb_channels;
        if (ch <= 0) ch = stream_->codecpar->ch_layout.nb_channels;
        if (ch <= 0) ch = 2;
        av_channel_layout_default(&fallbackInLayout, ch);
        inLayout = &fallbackInLayout;
        // 非扩展 WAV 等常见容器本就走 UNSPEC，回退属正常处理，用 AV_LOG_DEBUG 避免刷 stderr
        av_log(nullptr, AV_LOG_DEBUG, "resampler: UNSPEC input layout (%d ch), fallback to default order\n", ch);
    }

    SwrContext* rawSwr = nullptr;
    int ret = swr_alloc_set_opts2(
        &rawSwr,
        &outLayout_.layout, AV_SAMPLE_FMT_FLT, state_->sampleRate,
        inLayout, decCtx_->sample_fmt, decCtx_->sample_rate,
        0, nullptr);
    if (fallbackInLayout.nb_channels > 0) av_channel_layout_uninit(&fallbackInLayout);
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
    int64_t pts = f->best_effort_timestamp;
    if (pts == AV_NOPTS_VALUE) pts = f->pts;
    if (pts == AV_NOPTS_VALUE) pts = 0;
    const int64_t frameStartUs = av_rescale_q(pts, stream_->time_base, AV_TIME_BASE_Q);

    int offsetSamples = 0;
    const int origSamples = f->nb_samples;

    // 精确 seek 裁剪：av_seek_frame(AVSEEK_FLAG_BACKWARD) 落在更早的关键帧上，
    // 这里把完全早于目标时间的整帧丢掉，对跨界的第一帧裁掉前面 offsetSamples 个样本。
    if (trimBeforeUs_ >= 0) {
        const int64_t frameEndUs = frameStartUs
            + av_rescale_q(origSamples, AVRational{1, decCtx_->sample_rate}, AV_TIME_BASE_Q);
        if (frameEndUs <= trimBeforeUs_) {
            return true;
        }
        if (frameStartUs < trimBeforeUs_) {
            offsetSamples = static_cast<int>(
                (static_cast<long double>(trimBeforeUs_ - frameStartUs)
                 * decCtx_->sample_rate) / 1000000.0L);
            if (offsetSamples < 0) offsetSamples = 0;
            if (offsetSamples >= origSamples) offsetSamples = origSamples - 1;
        }
    }

    if (state_->needCaptureSeekBase) {
        const int64_t firstOutUs = frameStartUs
            + av_rescale_q(offsetSamples, AVRational{1, decCtx_->sample_rate}, AV_TIME_BASE_Q);
        const uint64_t baseMs = static_cast<uint64_t>(firstOutUs > 0 ? firstOutUs / 1000 : 0);
        state_->seekBasePtsMs.store(baseMs, std::memory_order_relaxed);
        state_->needCaptureSeekBase = false;
        // 只裁剪 seek 后首段，一旦位置基准落定就恢复连续解码
        trimBeforeUs_ = -1;
    }

    const int nbSamples = origSamples - offsetSamples;
    int64_t delay = swr_get_delay(swr_.get(), decCtx_->sample_rate);
    int outSamples = static_cast<int>(
        av_rescale_rnd(delay + nbSamples,
                       state_->sampleRate, decCtx_->sample_rate, AV_ROUND_UP));
    int outSize = outSamples * state_->channels;
    if (static_cast<int>(outBuf_.size()) < outSize) outBuf_.resize(outSize);

    uint8_t* outData[1] = { reinterpret_cast<uint8_t*>(outBuf_.data()) };
    const uint8_t* inData[64] = {nullptr};
    int converted = 0;
    if (offsetSamples == 0) {
        converted = swr_convert(swr_.get(), outData, outSamples,
                                const_cast<const uint8_t**>(f->data), nbSamples);
    } else {
        const int bps = av_get_bytes_per_sample(decCtx_->sample_fmt);
        if (bps <= 0) return true;
        int chCount = decCtx_->ch_layout.nb_channels;
        if (chCount <= 0) chCount = f->ch_layout.nb_channels;
        if (chCount <= 0) chCount = state_->channels;
        if (av_sample_fmt_is_planar(decCtx_->sample_fmt)) {
            // AVFrame::data 只有 8 个元素，超过 8 声道的 planar 平面在 extended_data 里
            int planes = chCount > 64 ? 64 : chCount;
            uint8_t* const* planesSrc = f->extended_data ? f->extended_data : f->data;
            for (int i = 0; i < planes; ++i) {
                inData[i] = reinterpret_cast<const uint8_t*>(planesSrc[i])
                    + static_cast<int64_t>(offsetSamples) * bps;
            }
        } else {
            inData[0] = reinterpret_cast<const uint8_t*>(f->data[0])
                + static_cast<int64_t>(offsetSamples) * bps * chCount;
        }
        converted = swr_convert(swr_.get(), outData, outSamples, inData, nbSamples);
    }
    if (converted > 0) {
        return writePcm(*state_, outBuf_.data(), static_cast<ma_uint32>(converted), handledSeq_);
    }
    return true;
}

void Decoder::drainAllAvailable() {
    for (;;) {
        const int ret = avcodec_receive_frame(decCtx_.get(), frame_.get());
        if (ret < 0) {
            av_frame_unref(frame_.get());
            if (ret != AVERROR(EAGAIN) && ret != AVERROR_EOF) {
                noteDecodeError("avcodec_receive_frame", ret);
            }
            break;
        }
        if (state_->stop.load(std::memory_order_acquire) || hasPendingSeek()) {
            av_frame_unref(frame_.get());
            break;
        }
        const bool ok = drainFrame(frame_.get());
        av_frame_unref(frame_.get());
        if (!ok) break;
        // 成功解出并写入一帧：重置连续错误计数（好帧与坏包交错时永不误触发熔断）
        consecutiveErrors_ = 0;
    }
}

bool Decoder::performSeek(uint64_t seq, uint64_t targetMs) {
    // 不可 seek 流（StreamSource.seek == nullptr）：直接吞掉该序号并保持原播放，绝不调用 av_seek_frame，
    // 避免 FFmpeg 对不可 seek 流用“向前读丢弃”模拟 seek 而白白消耗管道数据或破坏解码位置。
    if (useStream_ && streamSource_.seek == nullptr) {
        state_->handledSeekSeq.store(seq, std::memory_order_release);
        handledSeq_ = seq;
        return false;
    }

    // 先认领序号：本 seek 自身的 av_seek_frame / av_read_frame 不再被 interrupt_cb 打断，
    // 同时后续正常播放期间 handledSeekSeq 保持等于 seq，也不会被永久误打断。
    state_->handledSeekSeq.store(seq, std::memory_order_release);
    handledSeq_ = seq;
    state_->inSeek.store(true, std::memory_order_release);

    const bool wasDeviceRunning = state_->deviceRunning.load(std::memory_order_acquire);
    auto endInSeek = [&]() {
        // 若紧接着又有更新的 seek，保持 inSeek=true 直接接力，避免夹出一段旧位置音频
        if (!state_->stop.load(std::memory_order_acquire)
            && state_->seekSeq.load(std::memory_order_acquire) == seq) {
            state_->inSeek.store(false, std::memory_order_release);
        }
        state_->ringCv.notify_all();
    };

    // 1) 先执行 demuxer seek。若失败，ring 和位置计数尚未动过，原音频直接无缝续播（失败不自杀）。
    const int64_t targetTs = av_rescale_q(static_cast<int64_t>(targetMs),
                                          AVRational{1, 1000}, stream_->time_base);
    const int seekRet = av_seek_frame(fmt_.get(), audioIdx_, targetTs, AVSEEK_FLAG_BACKWARD);
    if (seekRet < 0) {
        std::fprintf(stderr, "seek: av_seek_frame(%llu ms) failed (err=%d), keeping playback\n",
                     static_cast<unsigned long long>(targetMs), seekRet);
        handledSeq_ = seq;
        trimBeforeUs_ = -1;
        endInSeek();
        return false;
    }

    // 2) seek 成功后再清解码器/重采样器缓冲。全程不调用 ma_device_stop/start，不打断热插拔 reroute。
    avcodec_flush_buffers(decCtx_.get());
    swr_close(swr_.get());
    if (swr_init(swr_.get()) < 0) {
        state_->decodeError.store(AVERROR(ENOMEM), std::memory_order_relaxed);
        handledSeq_ = seq;
        trimBeforeUs_ = -1;
        endInSeek();
        return false;
    }

    // 3) 清 ring 旧 PCM：设备运行中交给音频回调（唯一读端）执行 reset，避免与读指针并发；
    //    设备尚未启动（预缓冲阶段 seek）则由本线程直接 reset。暂停中 seek 也走回调路径清空。
    if (wasDeviceRunning) {
        state_->rbFlushState.store(1, std::memory_order_release);
        {
            std::unique_lock<std::mutex> lk(state_->seekFlushMtx);
            const auto maxWait = std::chrono::milliseconds(state_->prebufferMaxWaitMs.load(std::memory_order_relaxed));
            state_->seekFlushCv.wait_for(lk, maxWait, [&]() {
                return state_->rbFlushState.load(std::memory_order_acquire) == 2
                    || state_->stop.load(std::memory_order_acquire);
            });
        }
        state_->rbFlushState.store(0, std::memory_order_release);
    } else {
        ma_pcm_rb_reset(&state_->rb);
    }

    // 4) 重置位置基准并重新预填到新位置（decodeUntilEnd 内部按 trimBeforeUs_ 裁剪到精确样本）
    state_->framesPlayed.store(0, std::memory_order_relaxed);
    state_->seekBasePtsMs.store(targetMs, std::memory_order_relaxed);
    state_->needCaptureSeekBase = true;
    state_->eof.store(false, std::memory_order_relaxed);

    if (!state_->stop.load(std::memory_order_acquire)) {
        trimBeforeUs_ = static_cast<int64_t>(targetMs) * 1000;
        prefillDeadline_ = std::chrono::steady_clock::now()
            + std::chrono::milliseconds(state_->prebufferMaxWaitMs.load(std::memory_order_relaxed));
        decodeUntilEnd(state_->seekPrebufferFrames.load(std::memory_order_relaxed));
        trimBeforeUs_ = -1;
    }

    endInSeek();
    return true;
}

void Decoder::decodeUntilEnd(ma_uint32 stopAtBufferedFrames) {
    bool pktPending = false;
    while (!state_->stop.load(std::memory_order_acquire)) {
        if (state_->decodeError.load(std::memory_order_relaxed) != 0) break;
        if (hasPendingSeek()) break;  // 交给上层 performSeek 处理最新目标
        if (stopAtBufferedFrames > 0) {
            if (ma_pcm_rb_available_read(&state_->rb) >= stopAtBufferedFrames) break;
            if (std::chrono::steady_clock::now() >= prefillDeadline_) break;
        }

        if (!pktPending) {
            const int ret = av_read_frame(fmt_.get(), pkt_.get());
            if (ret == AVERROR_EXIT) {
                // stop 或新 seek 打断 I/O：不写 decodeError，由上层处置；
                // 若不是这两者引起的异常 EXIT，记 decodeError 以防被误判为自然播完 Ok。
                if (!state_->stop.load(std::memory_order_acquire) && !hasPendingSeek()) {
                    state_->decodeError.store(AVERROR_EXIT, std::memory_order_relaxed);
                }
                break;
            }
            if (ret == AVERROR_EOF) break;  // 物理 EOF（含截断文件提前读到末尾）不是解码错误
            if (ret == AVERROR(EAGAIN)) {
                // 非阻塞流暂无数据：在 cv 上短暂退避（无自旋，stop/seek 立即唤醒），不计解码错误
                std::unique_lock<std::mutex> lk(state_->ringMtx);
                const auto eagainWait = std::chrono::milliseconds(
                    state_->streamEagainWaitMs.load(std::memory_order_relaxed));
                state_->ringCv.wait_for(lk, eagainWait, [this]() {
                    return state_->stop.load(std::memory_order_acquire) || hasPendingSeek();
                });
                continue;
            }
            if (ret < 0) {
                noteDecodeError("av_read_frame", ret);
                continue;
            }
            if (pkt_->stream_index != audioIdx_) {
                av_packet_unref(pkt_.get());
                continue;
            }
            pktPending = true;
        }

        bool sentOrRejected = false;
        const int maxEagain = state_->maxEagainRetries.load(std::memory_order_relaxed);
        for (int tryCount = 0; tryCount < maxEagain; ++tryCount) {
            const int sret = avcodec_send_packet(decCtx_.get(), pkt_.get());
            if (sret == AVERROR(EAGAIN)) {
                drainAllAvailable();  // 输入队列满：先取走解码器内已就绪的帧再重发同一个包
                if (state_->stop.load(std::memory_order_acquire)
                    || hasPendingSeek()
                    || state_->decodeError.load(std::memory_order_relaxed) != 0) {
                    break;
                }
                continue;
            }
            sentOrRejected = true;
            if (sret < 0 && sret != AVERROR_EOF) {
                noteDecodeError("avcodec_send_packet", sret);
            }
            break;
        }

        av_packet_unref(pkt_.get());
        pktPending = false;

        if (!sentOrRejected) {
            // 同一包连续 EAGAIN 超过上限仍未被接收：丢弃此包并计一次错误，绝不死循环
            noteDecodeError("avcodec_send_packet(EAGAIN)", AVERROR(EAGAIN));
        }

        if (state_->stop.load(std::memory_order_acquire)
            || hasPendingSeek()
            || state_->decodeError.load(std::memory_order_relaxed) != 0) {
            break;
        }
        drainAllAvailable();
    }

    if (pktPending) {
        av_packet_unref(pkt_.get());
    }
}

void Decoder::flushDecoder() {
    // 发送空包触发 EOF drain，循环收帧直到 EAGAIN 不再排帧；EAGAIN 时先 drain 再重试 send。
    // 注意此处所有 writePcm 都带 handledSeq_：若 drain 过程中收到新 seek/stop 会立即提前返回。
    for (int attempt = 0; attempt < 16; ++attempt) {
        drainAllAvailable();
        if (state_->stop.load(std::memory_order_acquire)
            || state_->decodeError.load(std::memory_order_relaxed) != 0
            || hasPendingSeek()) {
            return;
        }
        const int ret = avcodec_send_packet(decCtx_.get(), nullptr);
        if (ret == AVERROR(EAGAIN)) continue;
        if (ret < 0 && ret != AVERROR_EOF) {
            // EOF 收尾阶段个别解码器对末尾空包报错不应毁掉已解码的整首音频，仅记录后继续收残余帧
            std::fprintf(stderr, "flushDecoder: avcodec_send_packet(NULL) ret=%d\n", ret);
            drainAllAvailable();
            return;
        }
        drainAllAvailable();
        return;
    }
}

void Decoder::flushResampler() {
    // 循环排空重采样器内部延迟样本，直到 delay==0 或 swr_convert 返回 0（单次 swr_convert 可能排不干净）
    for (int guard = 0; guard < 64; ++guard) {
        if (state_->stop.load(std::memory_order_acquire) || hasPendingSeek()) break;
        const int64_t delay = swr_get_delay(swr_.get(), decCtx_->sample_rate);
        if (delay <= 0) break;
        int outSamples = static_cast<int>(
            av_rescale_rnd(delay, state_->sampleRate, decCtx_->sample_rate, AV_ROUND_UP));
        if (outSamples <= 0) break;
        int outSize = outSamples * state_->channels;
        if (static_cast<int>(outBuf_.size()) < outSize) outBuf_.resize(outSize);
        uint8_t* outData[1] = { reinterpret_cast<uint8_t*>(outBuf_.data()) };
        int converted = swr_convert(swr_.get(), outData, outSamples, nullptr, 0);
        if (converted <= 0) break;
        if (!writePcm(*state_, outBuf_.data(), static_cast<ma_uint32>(converted), handledSeq_)) break;
    }
}

bool Decoder::waitForSeekOrStop() {
    while (!state_->stop.load(std::memory_order_acquire)) {
        std::unique_lock<std::mutex> lk(state_->ringMtx);
        const auto cvTimeout = std::chrono::milliseconds(state_->cvTimeoutMs.load(std::memory_order_relaxed));
        state_->ringCv.wait_for(lk, cvTimeout, [this]() {
            return state_->stop.load(std::memory_order_acquire)
                || hasPendingSeek()
                || (state_->eof.load(std::memory_order_relaxed)
                    && ma_pcm_rb_available_read(&state_->rb) == 0);
        });
        if (state_->stop.load(std::memory_order_acquire)) return false;
        if (hasPendingSeek()) return true;
        if (state_->eof.load(std::memory_order_relaxed)
            && ma_pcm_rb_available_read(&state_->rb) == 0) {
            return false;
        }
    }
    return false;
}

bool Decoder::openAndPrefill(ma_uint32 targetFrames, std::chrono::milliseconds maxWait) {
    if (!openInput()) return false;
    if (state_->stop.load(std::memory_order_acquire)) return false;
    if (!openDecoder()) return false;
    if (!initResampler()) return false;

    pkt_ = PacketPtr(av_packet_alloc());
    frame_ = FramePtr(av_frame_alloc());
    if (!pkt_ || !frame_) {
        state_->decodeError.store(AVERROR(ENOMEM), std::memory_order_relaxed);
        return false;
    }

    handledSeq_ = state_->seekSeq.load(std::memory_order_acquire);
    state_->handledSeekSeq.store(handledSeq_, std::memory_order_release);
    // 不可 seek 流无需因 seek 序号打断 I/O（performSeek 也直接忽略），stop 打断不受影响
    state_->canSeek.store(!useStream_ || streamSource_.seek != nullptr, std::memory_order_release);
    prefillDeadline_ = std::chrono::steady_clock::now() + maxWait;
    decodeUntilEnd(targetFrames);
    // 预缓冲期间收到的 seek：直接在新目标位置完成预填，避免先播一段旧位置再跳
    while (!state_->stop.load(std::memory_order_acquire) && hasPendingSeek()) {
        const uint64_t seq = state_->seekSeq.load(std::memory_order_acquire);
        const uint64_t targetMs = state_->seekTargetMs.load(std::memory_order_relaxed);
        performSeek(seq, targetMs);
    }
    return state_->decodeError.load(std::memory_order_relaxed) == 0;
}

void Decoder::runLoop() {
    bool drained = false;
    while (!state_->stop.load(std::memory_order_acquire)) {
        if (state_->decodeError.load(std::memory_order_relaxed) != 0) break;

        if (hasPendingSeek()) {
            const uint64_t seq = state_->seekSeq.load(std::memory_order_acquire);
            const uint64_t targetMs = state_->seekTargetMs.load(std::memory_order_relaxed);
            performSeek(seq, targetMs);
            state_->eof.store(false, std::memory_order_relaxed);
            drained = false;
            continue;
        }

        decodeUntilEnd();

        if (state_->stop.load(std::memory_order_acquire)) break;
        if (state_->decodeError.load(std::memory_order_relaxed) != 0) break;
        if (hasPendingSeek()) continue;

        if (!drained) {
            flushDecoder();
            flushResampler();
            if (state_->stop.load(std::memory_order_acquire)
                || state_->decodeError.load(std::memory_order_relaxed) != 0) break;
            if (hasPendingSeek()) continue;
            drained = true;
        }
        state_->eof.store(true, std::memory_order_relaxed);

        if (!waitForSeekOrStop()) break;
        state_->eof.store(false, std::memory_order_relaxed);
    }
}

void closeStreamOnce(core::StreamSource& source) noexcept;

// 单 worker 主流程：预缓冲 → 启动设备 → 解码至 EOF/尾部排空/stop → 收尾 → 释放槽位 → 回调一次。
// 捕获 shared_ptr 保活且不捕获 PlayerEngine::this，worker 结束时自动析构，不依赖外部 join。
void run_session(std::shared_ptr<EngineCore> coreRef,
                 std::shared_ptr<Session> session,
                 core::PlaybackFinishedCallback cb,
                 void* userData) {
    bool slotReleased = false;
    auto releaseSlot = [&]() {
        if (slotReleased) return;
        slotReleased = true;
        std::lock_guard<std::mutex> lk(coreRef->slotMutex);
        if (coreRef->activeSession == session) coreRef->activeSession.reset();
        coreRef->slotBusy.store(false, std::memory_order_release);
    };
    struct ReleaseGuard {
        decltype(releaseSlot)& fn;
        ~ReleaseGuard() { fn(); }
    } guard{releaseSlot};

    auto& s = session->state;
    core::PlayResult result = core::PlayResult::Ok;
    bool prebufferStarved = false;

    try {
        // Decoder 限制在内层作用域：在触发回调之前析构并关闭文件句柄/流 I/O，
        // 保证回调内/回调后立即可删除、移动本曲文件或释放调用方流资源（Windows 共享锁语义）。
        {
            std::unique_ptr<Decoder> decoder = session->isStream
                ? std::make_unique<Decoder>(session->streamSource, &s)
                : std::make_unique<Decoder>(s.path.c_str(), &s);
            const bool prefillOk = decoder->openAndPrefill(
                s.prebufferFrames,
                std::chrono::milliseconds(s.prebufferMaxWaitMs.load(std::memory_order_relaxed)));
            const ma_uint32 bufferedAfterPrefill = ma_pcm_rb_available_read(&s.rb);

            // 先 acquire 读 stop 再读 userStopped：与 stop() 中 release 写 stop 配对，保证 userStopped 已可见
            if (s.stop.load(std::memory_order_acquire) || s.userStopped.load(std::memory_order_acquire)) {
                result = core::PlayResult::Stopped;
            } else if (!prefillOk) {
                result = (s.decodeError.load(std::memory_order_relaxed) != 0)
                    ? core::PlayResult::DecodeFail : core::PlayResult::Stopped;
            } else if (bufferedAfterPrefill == 0) {
                // 预缓冲超时（或 EOF）后 ring 完全无数据：判 DecodeFail，不开播空设备
                prebufferStarved = true;
                result = core::PlayResult::DecodeFail;
            }

            if (result == core::PlayResult::Ok) {
                // 即使预缓冲期已被 pause 也照常启动设备：data_callback 在 paused 下只输出静音、
                // 不读 ring、不计数，从而 resume() 只需清 paused 标志，无需操作设备。
                {
                    std::lock_guard<std::mutex> lk(s.deviceOpMutex);
                    if (!s.stop.load(std::memory_order_acquire)) {
                        if (ma_device_start(&s.device) != MA_SUCCESS) {
                            std::fprintf(stderr, "Failed to start device\n");
                            s.deviceStartFailed.store(true, std::memory_order_relaxed);
                            result = core::PlayResult::DeviceStartFail;
                        } else {
                            s.deviceRunning.store(true, std::memory_order_relaxed);
                        }
                    }
                }
                s.prefillDone.store(true, std::memory_order_relaxed);
                if (result == core::PlayResult::Ok && !s.stop.load(std::memory_order_acquire)) {
                    decoder->runLoop();
                }
            }
            decoder.reset();  // 显式先析构：avformat_close_input → avio_（AVIO buffer）释放
        }
        // 流已断开后再调用 source.close(opaque) 恰好一次（在回调之前完成，回调内可知资源已释放）
        if (session->isStream) closeStreamOnce(session->streamSource);

        // 自然播完且非解码错误时：ring 已被声卡读空，但 miniaudio/WASAPI 内部缓冲里还留有最后 1~2 个 period
        // 尚未真正发声。这里用“谓词仅看 stop”的 cv 等待补足这段硬件缓冲时长（不再因 ring 已空而瞬间跳过，
        // 避免每次播完都截掉末尾几十毫秒）；同时 stop() 仍能立即唤醒中断，解码失败则不等直接报错返回。
        const bool userStoppedBeforeCleanup = s.userStopped.load(std::memory_order_acquire);
        if (result == core::PlayResult::Ok
            && !userStoppedBeforeCleanup
            && s.decodeError.load(std::memory_order_relaxed) == 0
            && s.deviceRunning.load(std::memory_order_relaxed)) {
            ma_uint32 periodFrames = s.device.playback.internalPeriodSizeInFrames;
            if (periodFrames == 0) {
                periodFrames = static_cast<ma_uint32>(s.sampleRate / 50);  // 变周期后端兜底按 20ms 估算
            }
            int64_t periodMs = static_cast<int64_t>(periodFrames) * 1000 / s.sampleRate;
            if (periodMs < 20) periodMs = 20;
            if (periodMs > 80) periodMs = 80;
            const auto tailWait = std::chrono::milliseconds(periodMs + 20);
            std::unique_lock<std::mutex> lk(s.ringMtx);
            s.ringCv.wait_for(lk, tailWait, [&s]() {
                return s.stop.load(std::memory_order_acquire);
            });
        }
        s.stop.store(true, std::memory_order_release);

        // 收尾顺序严格固定：
        // 1) 持 deviceOpMutex 停掉并 uninit 设备与 ring（此时 data_callback 已被 miniaudio 停净）
        {
            std::lock_guard<std::mutex> lk(s.deviceOpMutex);
            s.deviceRunning.store(false, std::memory_order_relaxed);
            ma_device_uninit(&s.device);
            ma_pcm_rb_uninit(&s.rb);
            s.cleanedUp.store(true, std::memory_order_release);
        }

        // 2) 组装 PlaybackFinishedInfo
        core::PlaybackFinishedInfo info;
        info.duration_ms = static_cast<int64_t>(s.durationMs.load(std::memory_order_relaxed));
        info.played_ms = static_cast<int64_t>(
            s.totalPlayedFrames.load(std::memory_order_relaxed) * 1000
            / static_cast<uint64_t>(s.sampleRate));
        if (s.deviceStartFailed.load(std::memory_order_relaxed)) {
            info.result = core::PlayResult::DeviceStartFail;
        } else if (s.userStopped.load(std::memory_order_acquire)
                   || result == core::PlayResult::Stopped) {
            info.result = core::PlayResult::Stopped;
        } else if (s.decodeError.load(std::memory_order_relaxed) != 0
                   || prebufferStarved
                   || result == core::PlayResult::DecodeFail) {
            info.result = core::PlayResult::DecodeFail;
        } else {
            info.result = result;
        }

        // 3) 先清槽位（activeSession 清空 + slotBusy=false），再回调
        releaseSlot();

        // 4) 最后回调一次：回调内直接 playFile/playFileAsync/stop 均安全
        if (cb) cb(&info, userData);

        // 5) 最后唤醒 playFile 的同步等待者（回调结束后再置 finished，保证 playFile 返回即全流程结束）
        {
            std::lock_guard<std::mutex> lk(session->doneMtx);
            session->finalInfo = info;
            session->finished = true;
        }
        session->doneCv.notify_all();
    } catch (...) {
        s.stop.store(true, std::memory_order_release);
        if (session->isStream) closeStreamOnce(session->streamSource);  // 幂等：正常路径已关过则此处无操作
        releaseSlot();
        {
            std::lock_guard<std::mutex> lk(session->doneMtx);
            session->finalInfo.result = core::PlayResult::DecodeFail;
            session->finished = true;
        }
        session->doneCv.notify_all();
    }
}

// R11 完整流解码前共用的 close 兜底：拷贝一份值，保证本地最多调用一次 close。
void closeStreamOnce(core::StreamSource& source) noexcept {
    auto closeFn = source.close;
    void* opaque = source.opaque;
    source.close = nullptr;
    source.opaque = nullptr;
    if (closeFn != nullptr) {
        closeFn(opaque);
    }
}

// ---------- PlayerEngine：单个播放器内核实例（内部类，不进公开头文件） ----------
// 多个 PlayerEngine 实例在逻辑上互不共享槽位；全局 core.h API 绑定默认实例。
class PlayerEngine {
public:
    PlayerEngine() : core_(std::make_shared<EngineCore>()) {}
    ~PlayerEngine() = default;
    PlayerEngine(const PlayerEngine&) = delete;
    PlayerEngine& operator=(const PlayerEngine&) = delete;

    void stop();
    void stopImmediate();
    void pause();
    void resume();
    void seek(uint64_t positionMs);
    uint64_t getPositionMs() const;
    uint64_t getDurationMs() const;
    bool isPlaying() const;
    int64_t getPlayedMs() const;

    core::PlayResult playFileAsync(const char* utf8Path,
                                  core::PlaybackFinishedCallback cb,
                                  void* userData);
    core::PlaybackFinishedInfo playFile(const char* utf8Path);

    core::PlayResult playStreamAsync(core::StreamSource source,
                                     core::PlaybackFinishedCallback cb,
                                     void* userData);
    core::PlaybackFinishedInfo playStream(core::StreamSource source);

    void setVolume(float volumeDb);
    float getVolume() const;

    core::TuningConfig getTuning() const;
    void setTuning(const core::TuningConfig& cfg);
    core::EqConfig getEq() const;
    void setEq(const core::EqConfig& cfg);
    core::FadeConfig getFadeConfig() const;
    void setFadeConfig(const core::FadeConfig& cfg);
    core::CrossfadeConfig getCrossfadeConfig() const;
    void setCrossfadeConfig(const core::CrossfadeConfig& cfg);
    core::OutputInfo getOutputInfo() const;

private:
    // utf8Path 非空走本地文件路径；streamOpt 非空走纯 C StreamSource 自定义 AVIO（二选一，streamOpt 优先）
    core::PlayResult startAsync(const char* utf8Path,
                                const core::StreamSource* streamOpt,
                                core::PlaybackFinishedCallback cb,
                                void* userData,
                                std::shared_ptr<Session>* outSession);

    std::shared_ptr<Session> activeSession() const {
        std::lock_guard<std::mutex> lk(core_->slotMutex);
        return core_->activeSession;
    }

    std::shared_ptr<EngineCore> core_;
    std::atomic<float> targetVolumeDb_{0.0f};     // 目标音量（dB，范围 [-60, 0]，默认 0 dB）
};

void PlayerEngine::stop() {
    // 淡出停止同样立即返回：先用 CAS 把 userStopped 从 false 原子置 true（幂等且与 stopImmediate 互斥先到先得），
    // 此后 isPlaying 立即 false、pause/resume/seek 守卫直接忽略；stop 标志延后至淡出完成或兜底超时再置。
    auto session = activeSession();
    if (!session) return;
    auto& s = session->state;
    bool expected = false;
    if (!s.userStopped.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
        return;
    }
    core::FadeConfig fc;
    core::CrossfadeConfig cc;
    {
        std::lock_guard<std::mutex> lk(core_->fadeMtx);
        fc = core_->fadeConfig;
        cc = core_->crossfadeConfig;
    }
    // CrossfadeConfig.enabled 时 stop() 改用 crossfade.durationMs；曲线仍沿用 FadeConfig.curve。
    // 暂停中/预缓冲未完成/seek 中/尾声/fadeMs==0（crossfade 关闭时）等回退条件仍直接硬停。
    const uint32_t stopFadeMs = cc.enabled ? cc.durationMs : fc.fadeMs;
    const bool canFade = stopFadeMs > 0
        && s.prefillDone.load(std::memory_order_acquire)
        && !s.paused.load(std::memory_order_acquire)
        && !s.inSeek.load(std::memory_order_acquire)
        && !s.eof.load(std::memory_order_acquire)
        && !s.stop.load(std::memory_order_acquire)
        && s.decodeError.load(std::memory_order_relaxed) == 0;
    if (!canFade) {
        s.stop.store(true, std::memory_order_release);
        s.ringCv.notify_all();
        s.seekFlushCv.notify_all();
        return;
    }
    s.fadeCmd.store(core_detail::pack_fade_command(0.0f, stopFadeMs, fc.curve, false),
                    std::memory_order_release);
    s.ringCv.notify_all();  // 唤醒可能因 ring 满挂起的解码写入端，让淡出期间 ring 持续有真实 PCM 可播

    // 硬停兜底看门狗：防止音频设备卡死/停回调导致 stop 迟迟无人置位。
    // 线程持有 session（shared_ptr）保活 PlaybackState，醒来后只读写原子量与 cv，不碰已释放资源；
    // 正常路径下 worker 早已 cleanedUp=true，看门狗醒来直接返回。
    std::thread([session, fadeMs = stopFadeMs]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(static_cast<uint64_t>(fadeMs) + 300));
        auto& st = session->state;
        if (st.cleanedUp.load(std::memory_order_acquire)) return;
        if (!st.stop.load(std::memory_order_acquire)) {
            st.stop.store(true, std::memory_order_release);
            st.ringCv.notify_all();
            st.seekFlushCv.notify_all();
        }
    }).detach();
}

void PlayerEngine::stopImmediate() {
    // requestStop 语义：仅原子置标志立即返回，绝不 join、绝不持锁等设备；
    // data_callback 与 interrupt_cb 看到 stop 后立即输出静音/中断 I/O，由 worker 自行收尾。
    auto session = activeSession();
    if (!session) return;
    auto& s = session->state;
    // 控制标志统一 release 写 / acquire 读：先写 userStopped 再 release 写 stop，
    // worker 通过 acquire 读到 stop==true 时保证能看到 userStopped==true。
    s.userStopped.store(true, std::memory_order_release);
    s.stop.store(true, std::memory_order_release);
    s.ringCv.notify_all();  // 立即唤醒卡在 ring 满或尾部等待的 worker（stop 本身仍不阻塞）
    s.seekFlushCv.notify_all();  // 唤醒可能正在等 ring flush 握手的 seek
}

void PlayerEngine::pause() {
    auto session = activeSession();
    if (!session) return;
    auto& s = session->state;
    if (s.stop.load(std::memory_order_acquire) || s.userStopped.load(std::memory_order_acquire)) return;
    // paused 立即置 true（isPlaying() 立即 false），包络目标 0 由回调在 fadeMs 内推进；
    // 不调用 ma_device_stop，不拿 deviceOpMutex，不做自旋，也不打断 miniaudio 的热插拔 reroute。
    s.paused.store(true, std::memory_order_release);
    core::FadeConfig fc;
    {
        std::lock_guard<std::mutex> lk(core_->fadeMtx);
        fc = core_->fadeConfig;
    }
    const bool immediate = (fc.fadeMs == 0)
        || !s.prefillDone.load(std::memory_order_acquire);  // 预缓冲期尚未出声，不播放残留淡出，直接静音
    s.fadeCmd.store(core_detail::pack_fade_command(0.0f, fc.fadeMs, fc.curve, immediate),
                    std::memory_order_release);
    s.ringCv.notify_all();
}

void PlayerEngine::resume() {
    auto session = activeSession();
    if (!session) return;
    auto& s = session->state;
    if (s.stop.load(std::memory_order_acquire) || s.userStopped.load(std::memory_order_acquire)) return;
    s.paused.store(false, std::memory_order_release);
    core::FadeConfig fc;
    {
        std::lock_guard<std::mutex> lk(core_->fadeMtx);
        fc = core_->fadeConfig;
    }
    s.fadeCmd.store(core_detail::pack_fade_command(1.0f, fc.fadeMs, fc.curve, fc.fadeMs == 0),
                    std::memory_order_release);
    s.ringCv.notify_all();  // 唤醒因 ring 满而挂起的解码写入端
}

void PlayerEngine::seek(uint64_t positionMs) {
    auto session = activeSession();
    if (!session) return;
    auto& s = session->state;
    if (s.stop.load(std::memory_order_acquire) || s.userStopped.load(std::memory_order_acquire)) return;
    if (uint64_t dur = s.durationMs.load(std::memory_order_relaxed); dur > 0 && positionMs > dur) {
        positionMs = dur;
    }
    // 先写目标值再以 release 递增序号，worker acquire 读到新序号时必能读到对应 targetMs。
    // 非阻塞立即返回，具体 seek 与预填由 worker 线程执行。
    s.seekTargetMs.store(positionMs, std::memory_order_relaxed);
    s.seekSeq.fetch_add(1, std::memory_order_release);
    s.ringCv.notify_all();
}

uint64_t PlayerEngine::getPositionMs() const {
    auto session = activeSession();
    if (!session) return 0;
    auto& s = session->state;
    const uint64_t baseMs = s.seekBasePtsMs.load(std::memory_order_relaxed);
    const uint64_t offsetMs = s.framesPlayed.load(std::memory_order_relaxed)
        * 1000 / static_cast<uint64_t>(s.sampleRate);
    uint64_t posMs = baseMs + offsetMs;
    const uint64_t dur = s.durationMs.load(std::memory_order_relaxed);
    if (dur > 0 && posMs > dur) posMs = dur;  // 防止重采样尾部填充样本导致位置略微超过总时长
    return posMs;
}

uint64_t PlayerEngine::getDurationMs() const {
    auto session = activeSession();
    if (!session) return 0;
    return session->state.durationMs.load(std::memory_order_relaxed);
}

bool PlayerEngine::isPlaying() const {
    auto session = activeSession();
    if (!session) return false;
    auto& s = session->state;
    std::lock_guard<std::mutex> lk(s.deviceOpMutex);
    if (s.cleanedUp.load(std::memory_order_relaxed)) return false;
    if (s.stop.load(std::memory_order_acquire)) return false;
    if (s.userStopped.load(std::memory_order_acquire)) return false;  // stop() 淡出期间立即视为非播放态
    if (s.paused.load(std::memory_order_acquire)) return false;
    if (!s.prefillDone.load(std::memory_order_relaxed)) return false;
    if (s.decodeError.load(std::memory_order_relaxed) != 0) return false;
    if (s.eof.load(std::memory_order_relaxed)
        && ma_pcm_rb_available_read(&s.rb) == 0) {
        return false;
    }
    return true;
}

int64_t PlayerEngine::getPlayedMs() const {
    auto session = activeSession();
    if (!session) return 0;
    uint64_t frames = session->state.totalPlayedFrames.load(std::memory_order_relaxed);
    return static_cast<int64_t>(
        frames * 1000 / static_cast<uint64_t>(session->state.sampleRate));
}

core::PlayResult PlayerEngine::playFileAsync(const char* utf8Path,
                                            core::PlaybackFinishedCallback cb,
                                            void* userData) {
    return startAsync(utf8Path, nullptr, cb, userData, nullptr);
}

core::PlayResult PlayerEngine::startAsync(const char* utf8Path,
                                         const core::StreamSource* streamOpt,
                                         core::PlaybackFinishedCallback cb,
                                         void* userData,
                                         std::shared_ptr<Session>* outSession) {
    core::StreamSource streamCopy{};
    if (streamOpt) streamCopy = *streamOpt;

    const bool invalidInput = streamOpt ? (streamOpt->read == nullptr)
                                        : (!utf8Path || utf8Path[0] == '\0');
    if (invalidInput) {
        // 流所有权一旦传给接口即由 core 负责 close 恰好一次（即使返回 InvalidArg）
        if (streamOpt) closeStreamOnce(streamCopy);
        std::fprintf(stderr, "startAsync: invalid input (empty path or null stream read)\n");
        return core::PlayResult::InvalidArg;
    }

    if (core_->slotBusy.exchange(true, std::memory_order_acq_rel)) {
        std::fprintf(stderr, "startAsync: already playing\n");
        if (streamOpt) closeStreamOnce(streamCopy);
        return core::PlayResult::AlreadyPlaying;
    }

    // RAII guard 处理“同步启动阶段失败需要复位 slotBusy”的情况；成功启动后由 worker 收尾释放。
    bool needReset = true;
    struct Guard {
        std::atomic<bool>& flag;
        bool& active;
        ~Guard() { if (active) flag.store(false, std::memory_order_release); }
    } guard{core_->slotBusy, needReset};

    static std::once_flag logInit;
    std::call_once(logInit, []() {
        av_log_set_callback(ffmpeg_log_callback);
    });

    auto session = std::make_shared<Session>();
    auto& state = session->state;
    if (streamOpt) {
        session->isStream = true;
        session->streamSource = streamCopy;  // close 责任移交 session（以下同步失败分支会 closeStreamOnce）
    } else {
        state.path = utf8Path;
    }
    // 新会话继承引擎当前音量（dB 转线性增益，device start 前写好初值，回调里再做后续平滑斜坡）
    const float initGain = core_detail::volume_db_to_gain(
        targetVolumeDb_.load(std::memory_order_relaxed));
    state.targetGain.store(initGain, std::memory_order_relaxed);
    state.currentGain = initGain;

    // CrossfadeConfig.enabled 时新会话从 0 自动按 durationMs 淡入（曲线沿用 FadeConfig.curve）。
    // device start / worker 启动前写好初值；fadeLastCmdWord 默认值与新命令字（immediate=false）不同，
    // 首回调必触发包络重初始化，从 0 开始斜坡。
    {
        core::FadeConfig fc;
        core::CrossfadeConfig cc;
        {
            std::lock_guard<std::mutex> lk(core_->fadeMtx);
            fc = core_->fadeConfig;
            cc = core_->crossfadeConfig;
        }
        if (cc.enabled) {
            state.fadeGain = 0.0f;
            state.fadeStartGain = 0.0f;
            state.fadeTargetGain = 1.0f;
            state.fadeTotalFrames = 0;
            state.fadeDoneFrames = 0;
            state.fadeCurve = fc.curve;
            state.fadeCmd.store(core_detail::pack_fade_command(1.0f, cc.durationMs, fc.curve, false),
                                std::memory_order_release);
        }
    }

    ma_device_config cfg = ma_device_config_init(ma_device_type_playback);
    cfg.playback.format = ma_format_f32;
    cfg.playback.channels = 2;
    cfg.sampleRate = 48000;
    // 关键：pDeviceID 保持默认 nullptr，跟随系统默认输出端点。
    // 3.5mm 耳机插拔时依赖 miniaudio WASAPI 原生 IMMNotificationClient reroute 自动续播。
    cfg.dataCallback = data_callback;
    cfg.pUserData = &state;

    if (ma_device_init(nullptr, &cfg, &state.device) != MA_SUCCESS) {
        std::fprintf(stderr, "Failed to init playback device\n");
        if (session->isStream) closeStreamOnce(session->streamSource);
        return core::PlayResult::DeviceInitFail;
    }

    state.channels = state.device.playback.channels;
    state.sampleRate = state.device.sampleRate;

    // 快照当前调参配置：ring 容量与初始预填只在本会话创建时取一次；其余实时旋钮写入会话原子镜像
    core::TuningConfig tCfg;
    {
        std::lock_guard<std::mutex> lk(core_->tuningMtx);
        tCfg = core_->tuning;
    }
    state.ringCapacityFrames = static_cast<ma_uint32>(state.sampleRate * tCfg.ringBufferSeconds);

    if (ma_pcm_rb_init(ma_format_f32, state.channels, state.ringCapacityFrames,
                       nullptr, nullptr, &state.rb) != MA_SUCCESS) {
        std::fprintf(stderr, "Failed to init ring buffer\n");
        ma_device_uninit(&state.device);
        if (session->isStream) closeStreamOnce(session->streamSource);
        return core::PlayResult::DeviceInitFail;
    }

    state.prebufferFrames = computePrefillFrames(tCfg.prebufferMs, state.sampleRate, state.ringCapacityFrames);
    state.seekPrebufferFrames.store(
        computePrefillFrames(tCfg.seekPrebufferMs, state.sampleRate, state.ringCapacityFrames),
        std::memory_order_relaxed);
    state.maxConsecutiveErrors.store(tCfg.maxConsecutiveErrors, std::memory_order_relaxed);
    state.maxEagainRetries.store(tCfg.maxEagainRetries, std::memory_order_relaxed);
    state.cvTimeoutMs.store(static_cast<int>(tCfg.cvTimeoutMs), std::memory_order_relaxed);
    state.streamEagainWaitMs.store(static_cast<int>(tCfg.streamEagainWaitMs), std::memory_order_relaxed);
    state.prebufferMaxWaitMs.store(static_cast<int>(tCfg.prebufferMaxWaitMs), std::memory_order_relaxed);

    // 会话初始 EQ 滤波器组：在 activeSession 挂载与 worker 启动设备之前准备好（用实际输出采样率/声道数）；
    // 若之后 setEq 并发到达则走 pendingEq，由回调首块接管并按 crossfadeMs 淡化切换。
    {
        core::EqConfig initialEq;
        {
            std::lock_guard<std::mutex> lk(core_->eqMtx);
            initialEq = core_->eqConfig;
        }
        state.eqActive = core_detail::make_eq_filter_bank(
            initialEq, static_cast<uint32_t>(state.sampleRate), state.channels);
    }

    // 同步返回 Ok 之前就把 activeSession 挂上：预缓冲期 stop/pause/resume/getter 立即有效
    {
        std::lock_guard<std::mutex> lk(core_->slotMutex);
        core_->activeSession = session;
    }

    // 唯一 worker 线程接管 open→预缓冲→启动设备→解码→排空→收尾→回调全流程。
    try {
        std::thread worker([coreRef = core_, session, cb, userData]() mutable {
            run_session(std::move(coreRef), std::move(session), cb, userData);
        });
        worker.detach(); // 分离线程：worker 内绝不自 join，Session 用 shared_ptr 自治销毁
    } catch (...) {
        {
            std::lock_guard<std::mutex> lk(core_->slotMutex);
            if (core_->activeSession == session) core_->activeSession.reset();
        }
        ma_pcm_rb_uninit(&state.rb);
        ma_device_uninit(&state.device);
        if (session->isStream) closeStreamOnce(session->streamSource);
        return core::PlayResult::DeviceInitFail;
    }

    // 从这里起，会话结束后由 run_session 负责清 activeSession/slotBusy 并恰好回调一次 cb
    needReset = false;
    if (outSession != nullptr) {
        *outSession = session;  // 直接返回本次创建的 session，杜绝再去 activeSession 查不到的竞态
    }
    return core::PlayResult::Ok;
}

core::PlaybackFinishedInfo PlayerEngine::playFile(const char* utf8Path) {
    std::shared_ptr<Session> session;
    const core::PlayResult rc = startAsync(utf8Path, nullptr, nullptr, nullptr, &session);
    if (rc != core::PlayResult::Ok) {
        core::PlaybackFinishedInfo info{};
        info.result = rc;
        info.played_ms = 0;
        info.duration_ms = 0;
        return info;
    }
    // 只持 session->doneMtx 等待 session->finished；绝不持 slotMutex 或 deviceOpMutex 等待，
    // 因此其他线程调用 stop()/pause()/seek() 或回调内重播都不会死锁。
    std::unique_lock<std::mutex> lk(session->doneMtx);
    session->doneCv.wait(lk, [&session]() { return session->finished; });
    return session->finalInfo;
}

core::PlayResult PlayerEngine::playStreamAsync(core::StreamSource source,
                                              core::PlaybackFinishedCallback cb,
                                              void* userData) {
    return startAsync(nullptr, &source, cb, userData, nullptr);
}

core::PlaybackFinishedInfo PlayerEngine::playStream(core::StreamSource source) {
    std::shared_ptr<Session> session;
    const core::PlayResult rc = startAsync(nullptr, &source, nullptr, nullptr, &session);
    if (rc != core::PlayResult::Ok) {
        core::PlaybackFinishedInfo info{};
        info.result = rc;
        info.played_ms = 0;
        info.duration_ms = 0;
        return info;
    }
    std::unique_lock<std::mutex> lk(session->doneMtx);
    session->doneCv.wait(lk, [&session]() { return session->finished; });
    return session->finalInfo;
}

void PlayerEngine::setVolume(float volumeDb) {
    const float clampedDb = core_detail::clamp_volume_db(volumeDb);
    const float gain = core_detail::volume_db_to_gain(clampedDb);
    targetVolumeDb_.store(clampedDb, std::memory_order_relaxed);
    // 同时下发到当前活跃会话：正在播放的曲目立即做块内平滑斜坡，后续新曲目继承 targetVolumeDb_
    auto session = activeSession();
    if (session) {
        session->state.targetGain.store(gain, std::memory_order_relaxed);
    }
}

float PlayerEngine::getVolume() const {
    return targetVolumeDb_.load(std::memory_order_relaxed);
}

core::TuningConfig PlayerEngine::getTuning() const {
    std::lock_guard<std::mutex> lk(core_->tuningMtx);
    return core_->tuning;
}

void PlayerEngine::setTuning(const core::TuningConfig& cfg) {
    const core::TuningConfig clamped = clampTuning(cfg);
    // 1) 先只锁 tuningMtx 存引擎配置快照（ringBufferSeconds 与 prebufferMs 在下次 startAsync 读取生效）
    {
        std::lock_guard<std::mutex> lk(core_->tuningMtx);
        core_->tuning = clamped;
    }
    // 2) 再把可实时生效的旋钮下发到当前活跃会话（锁外写原子变量，绝不调设备启停，绝不碰 data_callback）
    auto session = activeSession();
    if (!session) return;
    auto& s = session->state;
    if (s.cleanedUp.load(std::memory_order_relaxed)) return;
    s.maxConsecutiveErrors.store(clamped.maxConsecutiveErrors, std::memory_order_relaxed);
    s.maxEagainRetries.store(clamped.maxEagainRetries, std::memory_order_relaxed);
    s.cvTimeoutMs.store(static_cast<int>(clamped.cvTimeoutMs), std::memory_order_relaxed);
    s.streamEagainWaitMs.store(static_cast<int>(clamped.streamEagainWaitMs), std::memory_order_relaxed);
    s.prebufferMaxWaitMs.store(static_cast<int>(clamped.prebufferMaxWaitMs), std::memory_order_relaxed);
    s.seekPrebufferFrames.store(
        computePrefillFrames(clamped.seekPrebufferMs, s.sampleRate, s.ringCapacityFrames),
        std::memory_order_relaxed);
}

core::EqConfig PlayerEngine::getEq() const {
    std::lock_guard<std::mutex> lk(core_->eqMtx);
    return core_->eqConfig;
}

void PlayerEngine::setEq(const core::EqConfig& cfg) {
    // 截断与 biquad 系数预算/状态内存分配全部在本调用线程完成（先进后出的旧组则由回调在交叉淡化结束时释放引用）
    const core::EqConfig clamped = core_detail::clamp_eq_config(cfg);
    auto session = activeSession();
    // 先在锁外拿好 session（遵守 slotMutex 与 eqMtx 不嵌套），再在同一把 eqMtx 下同步更新配置快照与投递信箱，
    // 保证多线程并发 setEq 时 getEq() 快照与实际下发的最后一个滤波器组顺序一致；data_callback 永不获取 eqMtx。
    std::lock_guard<std::mutex> lk(core_->eqMtx);
    core_->eqConfig = clamped;
    if (!session) return;
    if (session->state.cleanedUp.load(std::memory_order_relaxed)) return;
    auto bank = core_detail::make_eq_filter_bank(
        clamped, static_cast<uint32_t>(session->state.sampleRate), session->state.channels);
    session->state.pendingEq.store(std::move(bank), std::memory_order_release);
}

core::FadeConfig PlayerEngine::getFadeConfig() const {
    std::lock_guard<std::mutex> lk(core_->fadeMtx);
    return core_->fadeConfig;
}

void PlayerEngine::setFadeConfig(const core::FadeConfig& cfg) {
    const core::FadeConfig clamped = core_detail::clamp_fade_config(cfg);
    std::lock_guard<std::mutex> lk(core_->fadeMtx);
    core_->fadeConfig = clamped;
}

core::CrossfadeConfig PlayerEngine::getCrossfadeConfig() const {
    std::lock_guard<std::mutex> lk(core_->fadeMtx);
    return core_->crossfadeConfig;
}

void PlayerEngine::setCrossfadeConfig(const core::CrossfadeConfig& cfg) {
    const core::CrossfadeConfig clamped = core_detail::clamp_crossfade_config(cfg);
    std::lock_guard<std::mutex> lk(core_->fadeMtx);
    core_->crossfadeConfig = clamped;
}

core::OutputInfo PlayerEngine::getOutputInfo() const {
    core::OutputInfo info{};
    auto session = activeSession();
    if (!session) return info;
    auto& s = session->state;
    if (s.cleanedUp.load(std::memory_order_relaxed)) return info;

    info.active = true;
    info.sampleRate = s.sampleRate;
    info.channels = s.channels;
    info.sampleFormat = core::SampleFormat::F32;  // ma_pcm_rb 固定以 ma_format_f32 创建，输出给声卡固定 F32
    info.outputBitrateBps = static_cast<int64_t>(s.sampleRate) * s.channels * 32;

    // sourceInfoReady acquire 保证随后读取的 sourceCodecName 与 source* 字段已完整写入
    if (s.sourceInfoReady.load(std::memory_order_acquire)) {
        info.sourceBitrateBps = s.sourceBitrateBps.load(std::memory_order_relaxed);
        info.sourceSampleRate = s.sourceSampleRate.load(std::memory_order_relaxed);
        info.sourceChannels = s.sourceChannels.load(std::memory_order_relaxed);
        info.sourceCodecName = s.sourceCodecName;
    }
    return info;
}

} // namespace

namespace core {
namespace {
PlayerEngine& defaultEngine() {
    static PlayerEngine instance;
    return instance;
}
} // namespace

void stop()                        { defaultEngine().stop(); }
void stopImmediate()               { defaultEngine().stopImmediate(); }
void pause()                       { defaultEngine().pause(); }
void resume()                      { defaultEngine().resume(); }
void seek(uint64_t positionMs)     { defaultEngine().seek(positionMs); }
uint64_t getPositionMs()           { return defaultEngine().getPositionMs(); }
uint64_t getDurationMs()           { return defaultEngine().getDurationMs(); }
bool isPlaying()                   { return defaultEngine().isPlaying(); }
int64_t getPlayedMs()              { return defaultEngine().getPlayedMs(); }

PlayResult playFileAsync(const char* utf8Path,
                         PlaybackFinishedCallback cb,
                         void* userData) {
    return defaultEngine().playFileAsync(utf8Path, cb, userData);
}

PlaybackFinishedInfo playFile(const char* utf8Path) {
    return defaultEngine().playFile(utf8Path);
}

PlayResult playStreamAsync(StreamSource source,
                           PlaybackFinishedCallback cb,
                           void* userData) {
    return defaultEngine().playStreamAsync(source, cb, userData);
}

PlaybackFinishedInfo playStream(StreamSource source) {
    return defaultEngine().playStream(source);
}

void setVolume(float volumeDb) { defaultEngine().setVolume(volumeDb); }
float getVolume()            { return defaultEngine().getVolume(); }

TuningConfig getTuning()                  { return defaultEngine().getTuning(); }
void setTuning(const TuningConfig& cfg)   { defaultEngine().setTuning(cfg); }
void setEq(const EqConfig& cfg)            { defaultEngine().setEq(cfg); }
EqConfig getEq()                           { return defaultEngine().getEq(); }
void setFadeConfig(const FadeConfig& cfg)  { defaultEngine().setFadeConfig(cfg); }
FadeConfig getFadeConfig()                 { return defaultEngine().getFadeConfig(); }
void setCrossfadeConfig(const CrossfadeConfig& cfg) { defaultEngine().setCrossfadeConfig(cfg); }
CrossfadeConfig getCrossfadeConfig()       { return defaultEngine().getCrossfadeConfig(); }
OutputInfo getOutputInfo()                { return defaultEngine().getOutputInfo(); }

} // namespace core
