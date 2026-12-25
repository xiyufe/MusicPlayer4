// R01 播放测试骨架：临时 WAV 夹具生成 + 不依赖音频设备的冒烟用例。
// 后续 R04 起的播放行为测试复用 write_test_wav 并在无输出设备时 SKIP。

#include <doctest.h>

#include <atomic>
#include <cmath>
#include <complex>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <limits>
#include <mutex>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

extern "C" {
#include "libavformat/avformat.h"
}

#include "core.h"
#include "audio_math.h"
#include "eq_biquad.h"
#include "fade_math.h"
#include "stream_avio.h"

namespace {

void write_u16_le(std::vector<uint8_t>& buf, uint16_t v) {
    buf.push_back(static_cast<uint8_t>(v & 0xFF));
    buf.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
}

void write_u32_le(std::vector<uint8_t>& buf, uint32_t v) {
    for (int i = 0; i < 4; ++i) {
        buf.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFF));
    }
}

std::string make_temp_wav_path(const char* tag) {
    const auto dir = std::filesystem::temp_directory_path();
    static int counter = 0;
    return (dir / ("mp3_core_test_" + std::to_string(++counter) + "_" + tag + ".wav")).string();
}

// 生成 16-bit 小端 PCM 正弦波 WAV；返回文件路径。
// 显式手写 44 字节标准 PCM header，避免依赖任何平台多媒体 API。
std::string write_test_wav(uint32_t sampleRate, uint16_t channels, uint32_t durationMs,
                           double freqHz = 440.0) {
    const uint32_t totalFrames = static_cast<uint32_t>(
        static_cast<uint64_t>(sampleRate) * durationMs / 1000ULL);
    const uint16_t blockAlign = static_cast<uint16_t>(channels * 2);
    const uint32_t dataBytes = totalFrames * blockAlign;

    std::vector<uint8_t> bytes;
    bytes.reserve(44 + dataBytes);

    auto pushTag = [&bytes](const char* s) {
        for (int i = 0; i < 4; ++i) bytes.push_back(static_cast<uint8_t>(s[i]));
    };

    pushTag("RIFF");
    write_u32_le(bytes, 36 + dataBytes);
    pushTag("WAVE");
    pushTag("fmt ");
    write_u32_le(bytes, 16);
    write_u16_le(bytes, 1);  // PCM
    write_u16_le(bytes, channels);
    write_u32_le(bytes, sampleRate);
    write_u32_le(bytes, sampleRate * blockAlign);
    write_u16_le(bytes, blockAlign);
    write_u16_le(bytes, 16);  // bits per sample
    pushTag("data");
    write_u32_le(bytes, dataBytes);

    constexpr double kTwoPi = 6.283185307179586476925286766559;
    for (uint32_t i = 0; i < totalFrames; ++i) {
        const double phase = kTwoPi * freqHz * static_cast<double>(i) / sampleRate;
        const int16_t sample = static_cast<int16_t>(0.25 * 32767.0 * std::sin(phase));
        for (uint16_t c = 0; c < channels; ++c) {
            write_u16_le(bytes, static_cast<uint16_t>(sample));
        }
    }

    const std::string path = make_temp_wav_path("pcm");
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    out.close();
    return path;
}

}  // namespace

TEST_CASE("R01 test WAV fixture has exact PCM size and header") {
    const uint32_t sampleRate = 44100;
    const std::string path = write_test_wav(sampleRate, 2, 1000, 1000.0);

    std::ifstream in(path, std::ios::binary);
    REQUIRE(in.is_open());
    std::vector<uint8_t> header(44, 0);
    in.read(reinterpret_cast<char*>(header.data()), 44);
    REQUIRE(in.gcount() == 44);
    in.seekg(0, std::ios::end);
    CHECK(in.tellg() == static_cast<std::streamoff>(44 + sampleRate * 4));
    in.close();

    CHECK(std::string(header.begin(), header.begin() + 4) == "RIFF");
    CHECK(std::string(header.begin() + 8, header.begin() + 12) == "WAVE");
    CHECK(std::string(header.begin() + 12, header.begin() + 16) == "fmt ");
    CHECK(header[22] == 2);  // channels = 2 (low byte)
    CHECK(header[24] == 0x44);
    CHECK(header[25] == 0xAC);  // 44100 = 0x0000AC44

    std::error_code ec;
    CHECK(std::filesystem::remove(path, ec));
}

TEST_CASE("R01 core API idle state and invalid argument are safe without audio device") {
    CHECK(core::getPositionMs() == 0);
    CHECK(core::getDurationMs() == 0);
    CHECK(core::getPlayedMs() == 0);
    CHECK_FALSE(core::isPlaying());

    CHECK(core::playFileAsync(nullptr, nullptr, nullptr) == core::PlayResult::InvalidArg);
    CHECK(core::playFileAsync("", nullptr, nullptr) == core::PlayResult::InvalidArg);
}

namespace {

static_assert(std::is_standard_layout_v<core::StreamSource>);
static_assert(std::is_trivially_copyable_v<core::StreamSource>);

struct FakeStreamCtx {
    int closeCalls = 0;
    int token = 42;
};

int64_t fakeStreamRead(void* opaque, uint8_t* buf, int64_t size) {
    (void)opaque;
    (void)buf;
    (void)size;
    return 0;  // 立即 EOF（R11 会替换为真实流数据测试）
}

void fakeStreamClose(void* opaque) {
    auto* ctx = static_cast<FakeStreamCtx*>(opaque);
    if (ctx != nullptr) ++ctx->closeCalls;
}

void countingFinishedCb(const core::PlaybackFinishedInfo* info, void* userData) {
    (void)info;
    int* count = static_cast<int*>(userData);
    if (count != nullptr) ++(*count);
}

}  // namespace

namespace {
// 用轻量同步上下文等待回调，避免直接跨线程裸读 cbCount / closeCalls 产生数据竞争
struct R11CbWaitCtx {
    std::mutex mtx;
    std::condition_variable cv;
    int cbCount = 0;
    core::PlaybackFinishedInfo info{};
};

void r11_cb_wait(const core::PlaybackFinishedInfo* info, void* userData) {
    auto* c = static_cast<R11CbWaitCtx*>(userData);
    {
        std::lock_guard<std::mutex> lk(c->mtx);
        ++c->cbCount;
        c->info = *info;
    }
    c->cv.notify_all();
}
}  // namespace

TEST_CASE("R11 StreamSource ownership & close-once rules replacing R02 placeholder checks") {
    SUBCASE("read is null -> InvalidArg, close called exactly once, cb not called") {
        FakeStreamCtx ctx;
        core::StreamSource src{&ctx, nullptr, nullptr, nullptr, fakeStreamClose};
        int cbCount = 0;
        CHECK(core::playStreamAsync(src, countingFinishedCb, &cbCount) ==
              core::PlayResult::InvalidArg);
        CHECK(ctx.closeCalls == 1);
        CHECK(cbCount == 0);
    }

    SUBCASE("read is null and close is null -> InvalidArg without crash") {
        core::StreamSource src{nullptr, nullptr, nullptr, nullptr, nullptr};
        CHECK(core::playStreamAsync(src, nullptr, nullptr) ==
              core::PlayResult::InvalidArg);
    }

    SUBCASE("empty stream returns Ok async and cb DecodeFail once; sync playStream returns DecodeFail") {
        FakeStreamCtx ctx1;
        R11CbWaitCtx w1;
        core::StreamSource src1{&ctx1, fakeStreamRead, nullptr, nullptr, fakeStreamClose};
        const auto rc = core::playStreamAsync(src1, r11_cb_wait, &w1);
        if (rc == core::PlayResult::DeviceInitFail || rc == core::PlayResult::DeviceStartFail) {
            CHECK(ctx1.closeCalls == 1);
            return;
        }
        REQUIRE(rc == core::PlayResult::Ok);  // read 非空且设备初始化成功：异步接口返回 Ok，后台失败走 cb
        {
            std::unique_lock<std::mutex> lk(w1.mtx);
            const bool done = w1.cv.wait_for(lk, std::chrono::seconds(3), [&w1]() { return w1.cbCount == 1; });
            REQUIRE(done);
            CHECK(w1.info.result == core::PlayResult::DecodeFail);
            CHECK(w1.cbCount == 1);
        }
        CHECK(ctx1.closeCalls == 1);  // 回调前已 close，且只 close 了一次

        FakeStreamCtx ctx2;
        core::StreamSource src2{&ctx2, fakeStreamRead, nullptr, nullptr, fakeStreamClose};
        const auto info = core::playStream(src2);
        CHECK(info.result == core::PlayResult::DecodeFail);
        CHECK(info.played_ms == 0);
        CHECK(ctx2.closeCalls == 1);
    }

    SUBCASE("AlreadyPlaying returns synchronously without cb but still closes stream once") {
        const std::string busyWav = write_test_wav(44100, 2, 1200);
        R11CbWaitCtx busyCtx;
        const auto rc = core::playFileAsync(busyWav.c_str(), &r11_cb_wait, &busyCtx);
        if (rc == core::PlayResult::Ok) {
            FakeStreamCtx ctxBusy;
            R11CbWaitCtx wBusy;
            core::StreamSource srcBusy{&ctxBusy, fakeStreamRead, nullptr, nullptr, fakeStreamClose};
            CHECK(core::playStreamAsync(srcBusy, r11_cb_wait, &wBusy) == core::PlayResult::AlreadyPlaying);
            CHECK(ctxBusy.closeCalls == 1);
            CHECK(wBusy.cbCount == 0);
            core::stop();
            // stop() 为非阻塞：必须等 busy 会话回调完成（文件句柄已关、槽位已释放）再删文件
            std::unique_lock<std::mutex> lk(busyCtx.mtx);
            busyCtx.cv.wait_for(lk, std::chrono::seconds(3), [&busyCtx]() { return busyCtx.cbCount == 1; });
        }
        std::filesystem::remove(busyWav);
    }
}

TEST_CASE("R02 setVolume dB clamps to [-60, 0], maps NaN to min, and restores default 0 dB") {
    core::setVolume(0.0f);
    CHECK(core::getVolume() == doctest::Approx(0.0f));

    core::setVolume(-6.0f);
    CHECK(core::getVolume() == doctest::Approx(-6.0f));

    core::setVolume(2.5f);  // 高于 0 dB 截断到 0 dB
    CHECK(core::getVolume() == doctest::Approx(0.0f));

    core::setVolume(-80.0f);  // 低于 -60 dB 截断到 -60 dB
    CHECK(core::getVolume() == doctest::Approx(-60.0f));

    core::setVolume(std::numeric_limits<float>::infinity());  // +inf 截断到 0 dB
    CHECK(core::getVolume() == doctest::Approx(0.0f));

    core::setVolume(-std::numeric_limits<float>::infinity());  // -inf 截断到 -60 dB
    CHECK(core::getVolume() == doctest::Approx(-60.0f));

    core::setVolume(std::numeric_limits<float>::quiet_NaN());  // NaN 归下限 -60 dB
    CHECK(core::getVolume() == doctest::Approx(-60.0f));

    core::setVolume(0.0f);  // 复原默认值，避免影响后续播放测试
    CHECK(core::getVolume() == doctest::Approx(0.0f));
}

TEST_CASE("R03 PlayerEngine default instance supports consecutive synchronous playFile") {
    const std::string path = write_test_wav(44100, 2, 600);
    REQUIRE_FALSE(path.empty());

    for (int round = 0; round < 2; ++round) {
        auto info = core::playFile(path.c_str());
        if (info.result == core::PlayResult::DeviceInitFail
            || info.result == core::PlayResult::DeviceStartFail) {
            MESSAGE("Skip real-device playback check: no audio device available");
            std::filesystem::remove(path);
            return;
        }
        CHECK(info.result == core::PlayResult::Ok);
        CHECK(info.duration_ms > 0);
        CHECK(info.played_ms > 300);
        // 一轮结束后默认实例必须已释放会话，getter 回到空闲态，下一轮可立即启动
        CHECK_FALSE(core::isPlaying());
        CHECK(core::getPositionMs() == 0);
    }

    const auto bad = core::playFile(nullptr);
    CHECK(bad.result == core::PlayResult::InvalidArg);

    std::filesystem::remove(path);
}

namespace {

struct ChainPlayCtx {
    std::string path;
    std::mutex mtx;
    std::condition_variable cv;
    int cbCount = 0;
    core::PlayResult firstResult = core::PlayResult::InvalidArg;
    core::PlayResult secondStartResult = core::PlayResult::InvalidArg;
    core::PlayResult secondResult = core::PlayResult::InvalidArg;
};

void chain_play_cb(const core::PlaybackFinishedInfo* info, void* userData) {
    auto* ctx = static_cast<ChainPlayCtx*>(userData);
    bool needStartSecond = false;
    {
        std::lock_guard<std::mutex> lk(ctx->mtx);
        ++ctx->cbCount;
        if (ctx->cbCount == 1) {
            ctx->firstResult = info->result;
            needStartSecond = (info->result == core::PlayResult::Ok);
        } else if (ctx->cbCount == 2) {
            ctx->secondResult = info->result;
        }
    }
    if (needStartSecond) {
        // 关键断言路径：在 worker 回调内直接起下一首，不能返回 AlreadyPlaying
        const auto rc = core::playFileAsync(ctx->path.c_str(), &chain_play_cb, ctx);
        {
            std::lock_guard<std::mutex> lk(ctx->mtx);
            ctx->secondStartResult = rc;
            if (rc != core::PlayResult::Ok) {
                ++ctx->cbCount;  // 第二首没起来，不再等第二个回调，直接结束测试
            }
        }
    }
    ctx->cv.notify_all();
}

struct CountingCbCtx {
    std::mutex mtx;
    std::condition_variable cv;
    int cbCount = 0;
    core::PlayResult lastResult = core::PlayResult::InvalidArg;
};

void counting_cb(const core::PlaybackFinishedInfo* info, void* userData) {
    auto* ctx = static_cast<CountingCbCtx*>(userData);
    {
        std::lock_guard<std::mutex> lk(ctx->mtx);
        ++ctx->cbCount;
        ctx->lastResult = info->result;
    }
    ctx->cv.notify_all();
}

}  // namespace

TEST_CASE("R04 callback can immediately chain playFileAsync without AlreadyPlaying") {
    const std::string path = write_test_wav(44100, 2, 300);
    REQUIRE_FALSE(path.empty());

    ChainPlayCtx ctx;
    ctx.path = path;
    const auto rc = core::playFileAsync(path.c_str(), &chain_play_cb, &ctx);
    if (rc == core::PlayResult::DeviceInitFail) {
        MESSAGE("Skip real-device playback check: no audio device available");
        std::filesystem::remove(path);
        return;
    }
    REQUIRE(rc == core::PlayResult::Ok);

    {
        std::unique_lock<std::mutex> lk(ctx.mtx);
        ctx.cv.wait_for(lk, std::chrono::seconds(8), [&ctx]() { return ctx.cbCount >= 2; });
        CHECK(ctx.cbCount == 2);
        CHECK(ctx.firstResult == core::PlayResult::Ok);
        CHECK(ctx.secondStartResult == core::PlayResult::Ok);
        CHECK(ctx.secondResult == core::PlayResult::Ok);
    }
    // 第二首也在回调内已结束；空闲态复查
    CHECK_FALSE(core::isPlaying());
    std::filesystem::remove(path);
}

TEST_CASE("R04 stop during prebuffer takes effect immediately for 10 consecutive rounds") {
    const std::string path = write_test_wav(44100, 2, 4000);
    REQUIRE_FALSE(path.empty());

    for (int round = 0; round < 10; ++round) {
        CountingCbCtx ctx;
        const auto rc = core::playFileAsync(path.c_str(), &counting_cb, &ctx);
        if (rc == core::PlayResult::DeviceInitFail) {
            MESSAGE("Skip real-device playback check: no audio device available");
            std::filesystem::remove(path);
            return;
        }
        REQUIRE(rc == core::PlayResult::Ok);

        const auto t0 = std::chrono::steady_clock::now();
        core::stop();  // 返回时 worker 大概率仍在 open/预缓冲阶段
        const auto stopCallMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0).count();
        CHECK(stopCallMs < 50);  // stop 本身绝不 join 或阻塞

        {
            std::unique_lock<std::mutex> lk(ctx.mtx);
            const bool finished = ctx.cv.wait_for(
                lk, std::chrono::milliseconds(300), [&ctx]() { return ctx.cbCount == 1; });
            CHECK(finished);
            if (finished) {
                CHECK(ctx.lastResult == core::PlayResult::Stopped);
            }
        }
        CHECK(core::getPositionMs() == 0);
    }
    std::filesystem::remove(path);
}

TEST_CASE("R04 open failure after Ok start still calls back exactly once and frees slot") {
    CountingCbCtx ctx;
    const auto rc = core::playFileAsync("nonexistent_file_r04_12345.wav", &counting_cb, &ctx);
    if (rc == core::PlayResult::DeviceInitFail) {
        MESSAGE("Skip real-device playback check: no audio device available");
        return;
    }
    REQUIRE(rc == core::PlayResult::Ok);
    {
        std::unique_lock<std::mutex> lk(ctx.mtx);
        const bool finished = ctx.cv.wait_for(lk, std::chrono::seconds(5),
                                              [&ctx]() { return ctx.cbCount > 0; });
        CHECK(finished);
        CHECK(ctx.cbCount == 1);
        CHECK(ctx.lastResult == core::PlayResult::DecodeFail);
    }
    CHECK_FALSE(core::isPlaying());
}

TEST_CASE("R05 pause freezes position/played and resume continues advancing") {
    const std::string path = write_test_wav(44100, 2, 6000);
    REQUIRE_FALSE(path.empty());

    CountingCbCtx ctx;
    const auto rc = core::playFileAsync(path.c_str(), &counting_cb, &ctx);
    if (rc == core::PlayResult::DeviceInitFail) {
        MESSAGE("Skip real-device playback check: no audio device available");
        std::filesystem::remove(path);
        return;
    }
    REQUIRE(rc == core::PlayResult::Ok);

    // 等待预缓冲完成、进入真正出声态
    bool becamePlaying = false;
    for (int i = 0; i < 500; ++i) {
        if (core::isPlaying()) {
            becamePlaying = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    REQUIRE(becamePlaying);

    const uint64_t posBefore = core::getPositionMs();
    const int64_t playedBefore = core::getPlayedMs();
    core::pause();
    CHECK_FALSE(core::isPlaying());  // 契约：暂停即非“正在出声”

    // 默认淡出 200ms：淡到 0 后才冻结。先等 350ms 确保淡出完成，确认淡出确实推进了一段位置（非硬切），
    // 再验证随后 250ms 内位置与 played_ms 完全冻结。
    std::this_thread::sleep_for(std::chrono::milliseconds(350));
    const uint64_t posSettled = core::getPositionMs();
    CHECK(posSettled >= posBefore + 80);
    CHECK(posSettled <= posBefore + 340);

    std::this_thread::sleep_for(std::chrono::milliseconds(250));
    const uint64_t posDuring = core::getPositionMs();
    const int64_t playedDuring = core::getPlayedMs();
    CHECK(posDuring == posSettled);
    CHECK(playedDuring >= playedBefore);

    core::resume();
    CHECK(core::isPlaying());
    std::this_thread::sleep_for(std::chrono::milliseconds(400));
    const uint64_t posAfter = core::getPositionMs();
    const uint64_t posDeltaAfter = (posAfter >= posSettled) ? (posAfter - posSettled) : 0ULL;
    CHECK(posDeltaAfter > 200);

    core::stopImmediate();
    {
        std::unique_lock<std::mutex> lk(ctx.mtx);
        ctx.cv.wait_for(lk, std::chrono::seconds(3), [&ctx]() { return ctx.cbCount == 1; });
    }
    std::filesystem::remove(path);
}

TEST_CASE("R05 playFile blocks on cv and returns Stopped within 300ms when stopped from outside") {
    const std::string path = write_test_wav(44100, 2, 8000);
    REQUIRE_FALSE(path.empty());

    {
        // 场景 1：正常播放中从外部 stop()
        auto fut = std::async(std::launch::async, [&path]() {
            return core::playFile(path.c_str());
        });
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
        // 第3轮起 stop() 默认先淡出 fadeMs=200ms 再收尾：超时从 300ms 调整为 800ms（覆盖 200ms 淡出 + 设备 uninit 抖动）
        core::stop();
        const auto status = fut.wait_for(std::chrono::milliseconds(800));
        REQUIRE(status == std::future_status::ready);
        const auto info = fut.get();
        CHECK(info.result == core::PlayResult::Stopped);
    }

    {
        // 场景 2：先 pause 再 stop()，playFile 也不能死锁，仍须在 300ms 内返回 Stopped
        auto fut = std::async(std::launch::async, [&path]() {
            return core::playFile(path.c_str());
        });
        for (int i = 0; i < 300; ++i) {
            if (core::isPlaying()) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        core::pause();
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        core::stop();
        const auto status = fut.wait_for(std::chrono::milliseconds(300));
        REQUIRE(status == std::future_status::ready);
        const auto info = fut.get();
        CHECK(info.result == core::PlayResult::Stopped);
    }

    std::filesystem::remove(path);
}

namespace {

bool wait_position_in(uint64_t loMs, uint64_t hiMs, std::chrono::milliseconds timeout,
                      uint64_t* outPos = nullptr) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        const uint64_t pos = core::getPositionMs();
        if (pos >= loMs && pos <= hiMs) {
            if (outPos) *outPos = pos;
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(3));
    }
    return false;
}

}  // namespace

TEST_CASE("R06 seek is non-blocking, lands on exact target, and audio device is not restarted") {
    const std::string path = write_test_wav(44100, 2, 6000);
    REQUIRE_FALSE(path.empty());

    CountingCbCtx ctx;
    REQUIRE(core::playFileAsync(path.c_str(), &counting_cb, &ctx) == core::PlayResult::Ok);
    for (int i = 0; i < 300 && !core::isPlaying(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    REQUIRE(core::isPlaying());
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    const int64_t playedBefore = core::getPlayedMs();

    const auto t0 = std::chrono::steady_clock::now();
    core::seek(4000);
    const auto seekCallUs = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now() - t0).count();
    CHECK(seekCallUs < 50000);  // seek() 只投递序号立即返回（远小于 50ms）

    // 生效后位置应落在 4000ms 附近（允许回调周期与采样消歧误差几十毫秒，绝不是关键帧粗跳的秒级偏差）
    uint64_t posAfter = 0;
    const bool landed = wait_position_in(3970, 4120, std::chrono::milliseconds(500), &posAfter);
    CHECK(landed);
    CHECK(core::isPlaying());  // 定位后仍在播放，未自杀

    // 位置基准没有漂移：再过 150ms 应继续前进约 150ms
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    const uint64_t posLater = core::getPositionMs();
    CHECK(posLater >= posAfter + 90);
    CHECK(posLater <= posAfter + 260);

    // 累计播放时长不因 seek 清零
    CHECK(core::getPlayedMs() >= playedBefore);

    // seek 回 0（验证 0ms 也是合法目标，不被当作哨兵忽略）
    core::seek(0);
    CHECK(wait_position_in(0, 150, std::chrono::milliseconds(500)));
    CHECK(core::isPlaying());

    core::stop();
    {
        std::unique_lock<std::mutex> lk(ctx.mtx);
        ctx.cv.wait_for(lk, std::chrono::seconds(3), [&ctx]() { return ctx.cbCount == 1; });
        CHECK(ctx.cbCount == 1);
        CHECK(ctx.lastResult == core::PlayResult::Stopped);
    }
    std::filesystem::remove(path);
}

TEST_CASE("R06 rapid consecutive seeks land on the last target and drain to Ok near EOF") {
    const std::string path = write_test_wav(44100, 2, 8000);
    REQUIRE_FALSE(path.empty());

    CountingCbCtx ctx;
    REQUIRE(core::playFileAsync(path.c_str(), &counting_cb, &ctx) == core::PlayResult::Ok);
    for (int i = 0; i < 300 && !core::isPlaying(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    REQUIRE(core::isPlaying());

    core::seek(1000);
    core::seek(6000);
    core::seek(200);
    core::seek(7500);  // 最后一次生效：剩余 500ms，预填后自然播完应回调 Ok

    {
        std::unique_lock<std::mutex> lk(ctx.mtx);
        ctx.cv.wait_for(lk, std::chrono::seconds(4), [&ctx]() { return ctx.cbCount == 1; });
        CHECK(ctx.cbCount == 1);
        CHECK(ctx.lastResult == core::PlayResult::Ok);
    }
    std::filesystem::remove(path);
}

TEST_CASE("R06 seek during pause stays paused at target and storm seeks followed by stop are safe") {
    const std::string path = write_test_wav(44100, 2, 5000);
    REQUIRE_FALSE(path.empty());

    {
        CountingCbCtx ctx;
        REQUIRE(core::playFileAsync(path.c_str(), &counting_cb, &ctx) == core::PlayResult::Ok);
        for (int i = 0; i < 300 && !core::isPlaying(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        core::pause();
        CHECK_FALSE(core::isPlaying());

        core::seek(2500);
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
        CHECK_FALSE(core::isPlaying());
        const uint64_t pausedPos1 = core::getPositionMs();
        CHECK(pausedPos1 >= 2450);
        CHECK(pausedPos1 <= 2600);
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        CHECK(core::getPositionMs() == pausedPos1);  // 定位完成后仍处于暂停，位置不前进

        core::resume();
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        CHECK(core::isPlaying());
        CHECK(core::getPositionMs() > pausedPos1 + 100);

        for (int i = 0; i < 50; ++i) {
            core::seek(static_cast<uint64_t>((i * 137) % 5000));
        }
        core::stop();
        {
            std::unique_lock<std::mutex> lk(ctx.mtx);
            const bool done = ctx.cv.wait_for(lk, std::chrono::milliseconds(600),
                                              [&ctx]() { return ctx.cbCount == 1; });
            CHECK(done);
            CHECK(ctx.lastResult == core::PlayResult::Stopped);
        }
    }

    std::filesystem::remove(path);
}

TEST_CASE("R07 one second of audio plays in one second and played_ms is not truncated at tail") {
    const std::string path = write_test_wav(44100, 2, 1000);
    REQUIRE_FALSE(path.empty());

    const auto t0 = std::chrono::steady_clock::now();
    const auto info = core::playFile(path.c_str());
    const double wallSec = std::chrono::duration<double>(
        std::chrono::steady_clock::now() - t0).count();

    if (info.result == core::PlayResult::DeviceInitFail
        || info.result == core::PlayResult::DeviceStartFail) {
        std::filesystem::remove(path);
        return;
    }

    MESSAGE("1s file wall_sec=", wallSec, " reported duration_ms=", info.duration_ms,
            " played_ms=", info.played_ms);
    CHECK(info.result == core::PlayResult::Ok);
    // played_ms 来自声卡实际消费的 PCM 帧：若丢尾或提前退出这里会明显小于 1000
    CHECK(info.played_ms >= 950);
    CHECK(info.played_ms <= 1060);
    // 墙钟：既不能在 1s 内提前放完（丢数据/丢尾），也不能因死循环或等待 bug 超时拖长
    CHECK(wallSec >= 0.95);
    CHECK(wallSec <= 1.60);

    CHECK_FALSE(core::isPlaying());
    CHECK(core::getPositionMs() == 0);
    CHECK(core::getPlayedMs() == 0);
    std::filesystem::remove(path);
}

namespace {

struct InfoCaptureCtx {
    std::mutex mtx;
    std::condition_variable cv;
    int cbCount = 0;
    core::PlaybackFinishedInfo info{};
};

void info_capture_cb(const core::PlaybackFinishedInfo* info, void* userData) {
    auto* ctx = static_cast<InfoCaptureCtx*>(userData);
    {
        std::lock_guard<std::mutex> lk(ctx->mtx);
        ++ctx->cbCount;
        ctx->info = *info;
    }
    ctx->cv.notify_all();
}

}  // namespace

TEST_CASE("R07 played_ms counts real audible output across pause and seek while position tracks content") {
    const std::string path = write_test_wav(44100, 2, 4000);
    REQUIRE_FALSE(path.empty());

    InfoCaptureCtx ctx;
    REQUIRE(core::playFileAsync(path.c_str(), &info_capture_cb, &ctx) == core::PlayResult::Ok);
    for (int i = 0; i < 300 && !core::isPlaying(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    REQUIRE(core::isPlaying());
    std::this_thread::sleep_for(std::chrono::milliseconds(250));

    core::pause();
    std::this_thread::sleep_for(std::chrono::milliseconds(350));  // 等默认 200ms 淡出完成并冻结
    const int64_t playedAtPause = core::getPlayedMs();
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    CHECK(core::getPlayedMs() == playedAtPause);
    CHECK(playedAtPause >= 150);
    CHECK(playedAtPause <= 700);

    // 跳到 2000ms：内容位置跳到 2000，但累计发声时长只累加“实际播放过的”时间（剩余 2.0s）
    core::resume();
    core::seek(2000);
    REQUIRE(wait_position_in(1980, 2150, std::chrono::milliseconds(600)));
    const int64_t playedRightAfterSeek = core::getPlayedMs();
    // seek 位置跳变没有被算进累计发声时长（相对 pause 时的基线只增加极少量实际播放帧）
    CHECK(playedRightAfterSeek >= playedAtPause);
    CHECK(playedRightAfterSeek - playedAtPause < 250);

    core::PlaybackFinishedInfo finalInfo{};
    {
        std::unique_lock<std::mutex> lk(ctx.mtx);
        const bool done = ctx.cv.wait_for(lk, std::chrono::seconds(5), [&ctx]() { return ctx.cbCount == 1; });
        REQUIRE(done);
        finalInfo = ctx.info;
    }

    CHECK(finalInfo.result == core::PlayResult::Ok);
    CHECK(finalInfo.duration_ms >= 3990);
    CHECK(finalInfo.duration_ms <= 4010);
    // 最终累计发声时长 ≈ 第一段播放 + 从 2000ms 播完的约 2.0s；既没因 seek 清零（约 2.0s），也没把跳变算进去（约 4.2s）
    CHECK(finalInfo.played_ms >= playedAtPause + 1850);
    CHECK(finalInfo.played_ms <= playedAtPause + 2250);

    std::filesystem::remove(path);
}

TEST_CASE("R08 mono and 3-channel non-extensible WAV play cleanly with layout fallback") {
    for (uint16_t channels : {uint16_t{1}, uint16_t{3}}) {
        const std::string path = write_test_wav(44100, channels, 1200);
        REQUIRE_FALSE(path.empty());

        const auto info = core::playFile(path.c_str());
        if (info.result == core::PlayResult::DeviceInitFail
            || info.result == core::PlayResult::DeviceStartFail) {
            std::filesystem::remove(path);
            return;
        }
        CHECK(info.result == core::PlayResult::Ok);
        CHECK(info.duration_ms >= 1190);
        CHECK(info.duration_ms <= 1210);
        CHECK(info.played_ms >= 1140);
        CHECK(info.played_ms <= 1260);
        std::filesystem::remove(path);
    }
}

TEST_CASE("R08 physically truncated WAV hits EOF cleanly without false DecodeFail") {
    const std::string path = write_test_wav(44100, 2, 2000);
    REQUIRE_FALSE(path.empty());

    // 保留头部声明的 2s data 长度不变，但把物理文件截断到只剩约 800ms 的 PCM 字节
    const auto origBytes = std::filesystem::file_size(path);
    const auto truncatedBytes = static_cast<uintmax_t>(
        44 + (static_cast<double>(origBytes - 44) * 0.4));
    std::filesystem::resize_file(path, truncatedBytes);

    const auto info = core::playFile(path.c_str());
    if (info.result == core::PlayResult::DeviceInitFail
        || info.result == core::PlayResult::DeviceStartFail) {
        std::filesystem::remove(path);
        return;
    }

    MESSAGE("truncated WAV: result=", static_cast<int>(info.result),
            " played_ms=", info.played_ms, " duration_ms=", info.duration_ms);
    CHECK(info.result == core::PlayResult::Ok);  // 物理 EOF 属正常收尾，不应判 DecodeFail
    CHECK(info.played_ms >= 650);
    CHECK(info.played_ms <= 950);
    std::filesystem::remove(path);
}

TEST_CASE("R08 corrupt unplayable file fails cleanly once and does not poison next session") {
    const std::string badPath = make_temp_wav_path("corrupt");
    {
        std::vector<uint8_t> bytes;
        auto pushTag = [&bytes](const char* s) {
            for (int i = 0; i < 4; ++i) bytes.push_back(static_cast<uint8_t>(s[i]));
        };
        const uint32_t dataBytes = 65536;
        pushTag("RIFF");
        write_u32_le(bytes, 36 + dataBytes);
        pushTag("WAVE");
        pushTag("fmt ");
        write_u32_le(bytes, 16);
        write_u16_le(bytes, 0x7777);  // 伪造不存在的音频编码 tag，使 openDecoder 必然失败
        write_u16_le(bytes, 2);
        write_u32_le(bytes, 44100);
        write_u32_le(bytes, 44100 * 4);
        write_u16_le(bytes, 4);
        write_u16_le(bytes, 16);
        pushTag("data");
        write_u32_le(bytes, dataBytes);
        for (uint32_t i = 0; i < dataBytes; ++i) bytes.push_back(static_cast<uint8_t>((i * 37 + 11) & 0xFF));

        std::ofstream out(badPath, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    }

    const auto t0 = std::chrono::steady_clock::now();
    const auto badInfo = core::playFile(badPath.c_str());
    const double wallSec = std::chrono::duration<double>(
        std::chrono::steady_clock::now() - t0).count();
    MESSAGE("corrupt file: result=", static_cast<int>(badInfo.result), " wall_sec=", wallSec);
    CHECK(badInfo.result == core::PlayResult::DecodeFail);
    CHECK(wallSec < 2.0);
    CHECK_FALSE(core::isPlaying());

    // 紧接着播正常文件：槽位、设备、文件句柄均已彻底清理，可立即正常播放
    const std::string goodPath = write_test_wav(44100, 2, 400);
    const auto goodInfo = core::playFile(goodPath.c_str());
    CHECK(goodInfo.result == core::PlayResult::Ok);
    CHECK(goodInfo.played_ms >= 350);
    CHECK(goodInfo.played_ms <= 450);

    std::filesystem::remove(badPath);
    std::filesystem::remove(goodPath);
}

TEST_CASE("R09 gain ramp helper lands on exact target without steps and handles unity/clamp") {
    // unity 增益保持位级不变
    std::vector<float> pcm(256 * 2, 0.5f);
    core_detail::apply_gain_ramp_f32(pcm.data(), 256, 2, 1.0f, 1.0f);
    for (float v : pcm) CHECK(v == doctest::Approx(0.5f).scale(0));

    // 1.0 -> 0.0 单调递减斜坡，最后一帧精确为 0，相邻帧差恒定为步长
    std::vector<float> fade(100 * 2, 1.0f);
    core_detail::apply_gain_ramp_f32(fade.data(), 100, 2, 1.0f, 0.0f);
    CHECK(fade[0] == doctest::Approx(0.99f));
    CHECK(fade[99 * 2] == 0.0f);
    CHECK(fade[99 * 2 + 1] == 0.0f);
    for (int f = 1; f < 100; ++f) {
        const float prev = fade[(f - 1) * 2];
        const float cur = fade[f * 2];
        CHECK(cur < prev);
        CHECK(prev - cur == doctest::Approx(0.01f).epsilon(0.0001));
    }

    // 0.0 -> 0.5 斜坡最后一帧精确落在 0.5，NaN/越界归一化正确
    std::vector<float> up(64 * 2, 1.0f);
    core_detail::apply_gain_ramp_f32(up.data(), 64, 2, 0.0f, 0.5f);
    CHECK(up[0] == doctest::Approx(0.5f / 64));
    CHECK(up[63 * 2] == doctest::Approx(0.5f));

    CHECK(core_detail::clamp_gain(std::numeric_limits<float>::quiet_NaN()) == 0.0f);
    CHECK(core_detail::clamp_gain(-1.0f) == 0.0f);
    CHECK(core_detail::clamp_gain(3.0f) == 1.0f);

    // dB 夹取与 dB->线性增益换算：0 dB 精确为 1.0f，-60 dB（含 NaN 归下限）直接为精确 0.0f 静音，NaN/±inf 归对应边界
    CHECK(core_detail::volume_db_to_gain(0.0f) == 1.0f);
    CHECK(core_detail::volume_db_to_gain(-60.0f) == 0.0f);
    CHECK(core_detail::volume_db_to_gain(std::numeric_limits<float>::quiet_NaN()) == 0.0f);
    CHECK(core_detail::volume_db_to_gain(-20.0f) == doctest::Approx(0.1f));
    CHECK(core_detail::clamp_volume_db(std::numeric_limits<float>::quiet_NaN()) == -60.0f);
    CHECK(core_detail::clamp_volume_db(-std::numeric_limits<float>::infinity()) == -60.0f);
    CHECK(core_detail::clamp_volume_db(std::numeric_limits<float>::infinity()) == 0.0f);
}

TEST_CASE("R09 mute -60 dB still advances playhead and finishes Ok, and mid-play dB change is safe") {
    const std::string path = write_test_wav(44100, 2, 800);
    REQUIRE_FALSE(path.empty());

    // 1) 开播前设置音量为 -60 dB 静音：新会话应继承 0 增益静音，且播放进度与播完回调完全正常（不跳过 playhead）
    core::setVolume(-60.0f);
    CHECK(core::getVolume() == doctest::Approx(-60.0f));
    const auto t0 = std::chrono::steady_clock::now();
    const auto silentInfo = core::playFile(path.c_str());
    const double wallSec = std::chrono::duration<double>(
        std::chrono::steady_clock::now() - t0).count();
    if (silentInfo.result != core::PlayResult::DeviceInitFail
        && silentInfo.result != core::PlayResult::DeviceStartFail) {
        CHECK(silentInfo.result == core::PlayResult::Ok);
        CHECK(silentInfo.played_ms >= 750);
        CHECK(silentInfo.played_ms <= 850);
        CHECK(wallSec >= 0.75);
    }

    // 2) 播放中途多次快速切换音量（dB：0、-20、-60、NaN、正向越界）不崩溃不干扰位置推进，最后复原为 0 dB
    core::setVolume(0.0f);
    CountingCbCtx ctx;
    REQUIRE(core::playFileAsync(path.c_str(), &counting_cb, &ctx) == core::PlayResult::Ok);
    for (int i = 0; i < 300 && !core::isPlaying(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    core::setVolume(-60.0f);
    core::setVolume(-20.0f);
    core::setVolume(std::numeric_limits<float>::quiet_NaN());
    core::setVolume(6.0f);
    core::stop();
    {
        std::unique_lock<std::mutex> lk(ctx.mtx);
        ctx.cv.wait_for(lk, std::chrono::seconds(3), [&ctx]() { return ctx.cbCount == 1; });
    }
    core::setVolume(0.0f);  // 复原默认音量 0 dB，避免泄漏给后续测试用例
    CHECK(core::getVolume() == doctest::Approx(0.0f));

    std::filesystem::remove(path);
}

namespace {

double eq_biquad_mag_db(const core_detail::EqBiquadCoeffs& c, double freqHz, uint32_t sampleRate) {
    const double w = 2.0 * core_detail::kPi * freqHz / static_cast<double>(sampleRate);
    const std::complex<double> iu(0.0, 1.0);
    const std::complex<double> z1 = std::exp(-w * iu);
    const std::complex<double> z2 = z1 * z1;
    const std::complex<double> num = c.b0 + c.b1 * z1 + c.b2 * z2;
    const std::complex<double> den = 1.0 + c.a1 * z1 + c.a2 * z2;
    return 20.0 * std::log10(std::abs(num) / std::abs(den));
}

}  // namespace

TEST_CASE("Fade and Crossfade config defaults, get/set roundtrip and clamping") {
    CHECK(core::getFadeConfig().fadeMs == 200);
    CHECK(core::getFadeConfig().curve == core::FadeCurve::Smooth);
    CHECK(core::getCrossfadeConfig().enabled == false);
    CHECK(core::getCrossfadeConfig().durationMs == 1500);

    core::FadeConfig fc;
    fc.fadeMs = 350;
    fc.curve = core::FadeCurve::Linear;
    core::setFadeConfig(fc);
    CHECK(core::getFadeConfig().fadeMs == 350);
    CHECK(core::getFadeConfig().curve == core::FadeCurve::Linear);

    fc.fadeMs = 99999;
    fc.curve = static_cast<core::FadeCurve>(42);
    core::setFadeConfig(fc);
    CHECK(core::getFadeConfig().fadeMs == 5000);
    CHECK(core::getFadeConfig().curve == core::FadeCurve::Smooth);

    fc.fadeMs = 0;
    core::setFadeConfig(fc);
    CHECK(core::getFadeConfig().fadeMs == 0);  // 0 合法：关闭淡出

    core::CrossfadeConfig cc;
    cc.enabled = true;
    cc.durationMs = 10;
    core::setCrossfadeConfig(cc);
    CHECK(core::getCrossfadeConfig().enabled);
    CHECK(core::getCrossfadeConfig().durationMs == 100);
    cc.durationMs = 50000;
    core::setCrossfadeConfig(cc);
    CHECK(core::getCrossfadeConfig().durationMs == 10000);

    core::setFadeConfig(core::FadeConfig{});
    core::setCrossfadeConfig(core::CrossfadeConfig{});
    CHECK(core::getFadeConfig().fadeMs == 200);
    CHECK(core::getCrossfadeConfig().enabled == false);
}

TEST_CASE("Fade curve endpoints, smoothstep values and proportional duration helper") {
    CHECK(core_detail::fade_curve_value(-1.0f, core::FadeCurve::Linear) == 0.0f);
    CHECK(core_detail::fade_curve_value(std::numeric_limits<float>::quiet_NaN(),
                                       core::FadeCurve::Smooth) == 0.0f);
    CHECK(core_detail::fade_curve_value(2.0f, core::FadeCurve::Smooth) == 1.0f);
    CHECK(core_detail::fade_curve_value(0.25f, core::FadeCurve::Linear) == 0.25f);
    CHECK(std::fabs(core_detail::fade_curve_value(0.5f, core::FadeCurve::Smooth) - 0.5f) < 1e-6f);
    CHECK(std::fabs(core_detail::fade_curve_value(0.25f, core::FadeCurve::Smooth) - 0.15625f) < 1e-6f);

    CHECK(core_detail::fade_gain_at(0.3f, 1.0f, 0, 100, core::FadeCurve::Smooth) == 0.3f);
    CHECK(core_detail::fade_gain_at(0.3f, 1.0f, 100, 100, core::FadeCurve::Smooth) == 1.0f);
    CHECK(core_detail::fade_gain_at(0.3f, 1.0f, 150, 100, core::FadeCurve::Smooth) == 1.0f);
    CHECK(core_detail::fade_gain_at(1.0f, 0.0f, 50, 100, core::FadeCurve::Linear) == 0.5f);
    CHECK(core_detail::fade_gain_at(1.0f, 0.0f, 50, 100, core::FadeCurve::Smooth) == 0.5f);
    CHECK(core_detail::fade_gain_at(1.0f, 0.0f, 10, 0, core::FadeCurve::Smooth) == 0.0f);

    CHECK(core_detail::fade_duration_frames(200, 1.0f, 0.0f, 48000) == 9600);
    CHECK(core_detail::fade_duration_frames(200, 1.0f, 0.8f, 48000) == 1920);  // 20% 距离 -> 20% 时间
    CHECK(core_detail::fade_duration_frames(200, 0.0f, 0.5f, 48000) == 4800);
    CHECK(core_detail::fade_duration_frames(0, 1.0f, 0.0f, 48000) == 0);
    CHECK(core_detail::fade_duration_frames(200, 0.5f, 0.5f, 48000) == 0);
}

TEST_CASE("Fade command packing roundtrip is exact") {
    for (float target : {0.0f, 1.0f, 0.37f}) {
        for (uint32_t ms : {0u, 1u, 200u, 1500u, 5000u, 10000u}) {
            for (auto curve : {core::FadeCurve::Smooth, core::FadeCurve::Linear}) {
                for (bool imm : {false, true}) {
                    const uint64_t w = core_detail::pack_fade_command(target, ms, curve, imm);
                    const auto cmd = core_detail::decode_fade_command(w);
                    CHECK(cmd.targetGain == target);
                    CHECK(cmd.durationMs == ms);
                    CHECK(cmd.curve == curve);
                    CHECK(cmd.immediate == imm);
                }
            }
        }
    }
}

TEST_CASE("Fade pause resume envelope, mid-fade reversal and zero-fade hard cut") {
    const std::string path = write_test_wav(48000, 2, 12000, 660.0);
    REQUIRE_FALSE(path.empty());

    core::FadeConfig fc;
    fc.fadeMs = 400;
    fc.curve = core::FadeCurve::Linear;
    core::setFadeConfig(fc);
    core::setVolume(0.0f);

    CountingCbCtx ctx;
    const auto rc = core::playFileAsync(path.c_str(), &counting_cb, &ctx);
    if (rc != core::PlayResult::Ok) {
        CHECK((rc == core::PlayResult::DeviceInitFail || rc == core::PlayResult::DeviceStartFail));
        core::setFadeConfig(core::FadeConfig{});
        std::filesystem::remove(path);
        return;
    }
    for (int i = 0; i < 300 && !core::isPlaying(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    REQUIRE(core::isPlaying());
    std::this_thread::sleep_for(std::chrono::milliseconds(250));

    // 1) 400ms 线性淡出：淡出过程中位置仍在推进，降到 0 后才彻底冻结
    const uint64_t posBeforePause = core::getPositionMs();
    core::pause();
    CHECK_FALSE(core::isPlaying());
    std::this_thread::sleep_for(std::chrono::milliseconds(140));
    const uint64_t posMidFade = core::getPositionMs();
    CHECK(posMidFade >= posBeforePause + 50);   // 淡出未完成时仍在出声推进（不是立即硬切冻结）
    CHECK(posMidFade <= posBeforePause + 330);

    std::this_thread::sleep_for(std::chrono::milliseconds(500));  // 距 pause 共 640ms > 400ms
    const uint64_t posFrozen = core::getPositionMs();
    const int64_t playedFrozen = core::getPlayedMs();
    CHECK(posFrozen >= posBeforePause + 250);    // 淡出全程总共推进了接近 400ms 的位置
    CHECK(posFrozen <= posBeforePause + 650);
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    CHECK(core::getPositionMs() == posFrozen);
    CHECK(core::getPlayedMs() == playedFrozen);

    // 2) resume 淡入 + 中途打断淡出（fade 200ms，100ms 处反悔 resume）
    fc.fadeMs = 250;
    fc.curve = core::FadeCurve::Smooth;
    core::setFadeConfig(fc);
    core::resume();
    CHECK(core::isPlaying());
    std::this_thread::sleep_for(std::chrono::milliseconds(350));
    core::pause();
    std::this_thread::sleep_for(std::chrono::milliseconds(80));
    core::resume();  // 淡出约 1/3 处反悔：应按比例折算约 80ms 内回升，不卡死、不爆停
    CHECK(core::isPlaying());
    const uint64_t posBeforeResume = core::getPositionMs();
    std::this_thread::sleep_for(std::chrono::milliseconds(350));
    CHECK(core::isPlaying());
    CHECK(core::getPositionMs() > posBeforeResume + 200);

    // 3) fadeMs = 0 回退硬切：pause 后约 1 个回调周期内立刻完全冻结
    core::setFadeConfig(core::FadeConfig{0, core::FadeCurve::Smooth});
    core::pause();
    CHECK_FALSE(core::isPlaying());
    std::this_thread::sleep_for(std::chrono::milliseconds(80));
    const uint64_t posZeroFade = core::getPositionMs();
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    CHECK(core::getPositionMs() == posZeroFade);

    // 4) 暂停中 seek：立即取消淡出、冻结在目标点附近；随后 resume 能从 0 淡入恢复
    fc.fadeMs = 400;
    core::setFadeConfig(fc);
    core::resume();
    std::this_thread::sleep_for(std::chrono::milliseconds(450));
    core::pause();
    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    core::seek(5000);
    std::this_thread::sleep_for(std::chrono::milliseconds(400));  // seek 与预填完成，暂停仍在
    CHECK_FALSE(core::isPlaying());
    const uint64_t posAfterPausedSeek = core::getPositionMs();
    CHECK(posAfterPausedSeek >= 4900);
    CHECK(posAfterPausedSeek <= 5250);
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    CHECK(core::getPositionMs() == posAfterPausedSeek);  // 无残留淡出推走位置
    core::resume();
    std::this_thread::sleep_for(std::chrono::milliseconds(450));
    CHECK(core::isPlaying());
    CHECK(core::getPositionMs() > posAfterPausedSeek + 200);

    core::stopImmediate();
    {
        std::unique_lock<std::mutex> lk(ctx.mtx);
        ctx.cv.wait_for(lk, std::chrono::seconds(3), [&ctx]() { return ctx.cbCount == 1; });
    }
    core::setFadeConfig(core::FadeConfig{});
    std::filesystem::remove(path);
}

namespace {

struct CrossfadeChainCtx {
    std::mutex mtx;
    std::condition_variable cv;
    std::string nextPath;
    int stage = 0;                    // 0=等A结束并链式起B；1=等B自然播完
    int aCallbackCount = 0;
    int bCallbackCount = 0;
    core::PlayResult aResult = core::PlayResult::Ok;
    core::PlayResult bResult = core::PlayResult::Ok;
    core::PlayResult chainStartResult = core::PlayResult::InvalidArg;
    int64_t bPlayedMs = 0;
    std::chrono::steady_clock::time_point stopTime{};
    std::chrono::steady_clock::time_point bStartTime{};
    double aFadeOutElapsedMs = -1.0;
    double bWallElapsedMs = -1.0;
};

static void crossfade_chain_cb(const core::PlaybackFinishedInfo* info, void* userData) {
    auto* ctx = static_cast<CrossfadeChainCtx*>(userData);
    std::string nextPathCopy;
    {
        std::lock_guard<std::mutex> lk(ctx->mtx);
        if (ctx->stage == 0) {
            ++ctx->aCallbackCount;
            ctx->aResult = info->result;
            ctx->aFadeOutElapsedMs = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - ctx->stopTime).count();
            ctx->stage = 1;
            ctx->bStartTime = std::chrono::steady_clock::now();
            nextPathCopy = ctx->nextPath;
        } else {
            ++ctx->bCallbackCount;
            ctx->bResult = info->result;
            ctx->bPlayedMs = info->played_ms;
            ctx->bWallElapsedMs = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - ctx->bStartTime).count();
        }
    }
    ctx->cv.notify_all();
    if (!nextPathCopy.empty()) {
        // 在 A 的 Stopped 回调内直接链式 playFileAsync 起 B（core 保证回调前槽位已释放）
        const core::PlayResult r = core::playFileAsync(nextPathCopy.c_str(), crossfade_chain_cb, ctx);
        std::lock_guard<std::mutex> lk(ctx->mtx);
        ctx->chainStartResult = r;
        if (r != core::PlayResult::Ok) ctx->stage = 2;
        ctx->cv.notify_all();
    }
}

} // namespace

TEST_CASE("Crossfade enabled uses durationMs on stop and auto fade-in on chained next playback") {
    // 令 FadeConfig.fadeMs=50 与 crossfade.durationMs=400 显著不同，以区分实际生效的淡出时长
    core::FadeConfig fc;
    fc.fadeMs = 50;
    fc.curve = core::FadeCurve::Linear;
    core::setFadeConfig(fc);

    core::CrossfadeConfig cc;
    cc.enabled = true;
    cc.durationMs = 400;
    core::setCrossfadeConfig(cc);

    const std::string pathA = write_test_wav(44100, 2, 8000);
    const std::string pathB = write_test_wav(44100, 2, 1200);
    REQUIRE_FALSE(pathA.empty());
    REQUIRE_FALSE(pathB.empty());

    CrossfadeChainCtx ctx;
    ctx.nextPath = pathB;
    REQUIRE(core::playFileAsync(pathA.c_str(), crossfade_chain_cb, &ctx) == core::PlayResult::Ok);
    for (int i = 0; i < 300 && !core::isPlaying(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    REQUIRE(core::isPlaying());

    // 经历完整 400ms 开播自动淡入（A 初增益从 0 渐升，位置仍照常推进）
    std::this_thread::sleep_for(std::chrono::milliseconds(700));
    const uint64_t posBeforeStop = core::getPositionMs();
    CHECK(posBeforeStop >= 500);

    ctx.stopTime = std::chrono::steady_clock::now();
    core::stop();
    CHECK_FALSE(core::isPlaying());
    {
        std::unique_lock<std::mutex> lk(ctx.mtx);
        REQUIRE(ctx.cv.wait_for(lk, std::chrono::milliseconds(5000), [&ctx]() {
            return ctx.bCallbackCount >= 1 || ctx.stage == 2;
        }));
    }
    CHECK(ctx.aCallbackCount == 1);
    CHECK(ctx.aResult == core::PlayResult::Stopped);
    // 若误用 fadeMs=50 会远低于 320ms；400ms 淡出允许调度余量 [320, 1000) ms
    CHECK(ctx.aFadeOutElapsedMs >= 320.0);
    CHECK(ctx.aFadeOutElapsedMs < 1000.0);
    CHECK(ctx.chainStartResult == core::PlayResult::Ok);

    // B 在 A 回调内链式启动，自带 400ms 自动淡入但应完整播完 1200ms 内容并自然 Ok
    CHECK(ctx.bCallbackCount == 1);
    CHECK(ctx.bResult == core::PlayResult::Ok);
    CHECK(ctx.bPlayedMs >= 1150);
    CHECK(ctx.bPlayedMs <= 1250);
    CHECK(ctx.bWallElapsedMs >= 1050.0);
    CHECK(ctx.bWallElapsedMs < 1800.0);

    // 交叉开启时开播淡入尚未完成就调用 stop()：从半途增益平滑淡出收尾，不卡死、恰好回调一次
    InfoCaptureCtx ctxC{};
    REQUIRE(core::playFileAsync(pathA.c_str(), info_capture_cb, &ctxC) == core::PlayResult::Ok);
    std::this_thread::sleep_for(std::chrono::milliseconds(120));  // 800ms 配置下仍处于淡入初段
    core::stop();
    {
        std::unique_lock<std::mutex> lk(ctxC.mtx);
        REQUIRE(ctxC.cv.wait_for(lk, std::chrono::milliseconds(3000), [&ctxC]() {
            return ctxC.cbCount == 1;
        }));
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    CHECK(ctxC.cbCount == 1);
    CHECK(ctxC.info.result == core::PlayResult::Stopped);

    // 关闭 CrossfadeConfig 后恢复纯 FadeConfig 规则：stop 用 fadeMs=50，无开播自动淡入
    cc.enabled = false;
    core::setCrossfadeConfig(cc);
    {
        InfoCaptureCtx ctxOff{};
        REQUIRE(core::playFileAsync(pathA.c_str(), info_capture_cb, &ctxOff) == core::PlayResult::Ok);
        for (int i = 0; i < 300 && !core::isPlaying(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        REQUIRE(core::isPlaying());
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        const auto tOff = std::chrono::steady_clock::now();
        core::stop();
        bool okOff = false;
        {
            std::unique_lock<std::mutex> lk(ctxOff.mtx);
            okOff = ctxOff.cv.wait_for(lk, std::chrono::milliseconds(2000), [&ctxOff]() {
                return ctxOff.cbCount == 1;
            });
        }
        const double elapsedOffMs = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - tOff).count();
        REQUIRE(okOff);
        CHECK(ctxOff.info.result == core::PlayResult::Stopped);
        CHECK(elapsedOffMs < 250.0);
    }

    core::setFadeConfig(core::FadeConfig{});
    core::setCrossfadeConfig(core::CrossfadeConfig{});
    std::filesystem::remove(pathA);
    std::filesystem::remove(pathB);
}

TEST_CASE("EQ default 10 ISO bands, setEq/getEq clamping, NaN defaults and idle persistence") {
    const core::EqConfig defaults{};
    core::setEq(defaults);
    const core::EqConfig cur = core::getEq();
    CHECK_FALSE(cur.enabled);
    CHECK(cur.preampDb == doctest::Approx(0.0f));
    CHECK(cur.crossfadeMs == 15u);
    REQUIRE(cur.bands.size() == 10u);
    const double expectedFreqs[10] = {31.5, 63.0, 125.0, 250.0, 500.0,
                                      1000.0, 2000.0, 4000.0, 8000.0, 16000.0};
    for (std::size_t i = 0; i < 10; ++i) {
        CHECK(cur.bands[i].freqHz == doctest::Approx(expectedFreqs[i]));
        CHECK(cur.bands[i].type == core::EqBandType::Peaking);
        CHECK(cur.bands[i].gainDb == 0.0f);
        CHECK(cur.bands[i].q == doctest::Approx(1.0));
    }

    const double nanD = std::numeric_limits<double>::quiet_NaN();
    const float nanF = std::numeric_limits<float>::quiet_NaN();
    core::EqConfig cfg;
    cfg.enabled = true;
    cfg.preampDb = -99.0f;
    cfg.crossfadeMs = 9999;
    cfg.bands.resize(100);
    cfg.bands[0] = {core::EqBandType::LowShelf, 5.0, -40.0f, 0.01};
    cfg.bands[1] = {core::EqBandType::HighShelf, 50000.0, 30.0f, 100.0};
    cfg.bands[2] = {static_cast<core::EqBandType>(99), nanD, nanF, nanD};
    core::setEq(cfg);

    const core::EqConfig clamped = core::getEq();
    CHECK(clamped.enabled);
    CHECK(clamped.preampDb == doctest::Approx(-24.0f));
    CHECK(clamped.crossfadeMs == 500u);
    REQUIRE(clamped.bands.size() == 64u);
    CHECK(clamped.bands[0].freqHz == doctest::Approx(20.0));
    CHECK(clamped.bands[0].gainDb == doctest::Approx(-12.0f));
    CHECK(clamped.bands[0].q == doctest::Approx(0.3));
    CHECK(clamped.bands[1].freqHz == doctest::Approx(20000.0));
    CHECK(clamped.bands[1].gainDb == doctest::Approx(12.0f));
    CHECK(clamped.bands[1].q == doctest::Approx(10.0));
    CHECK(clamped.bands[2].type == core::EqBandType::Peaking);
    CHECK(clamped.bands[2].freqHz == doctest::Approx(1000.0));
    CHECK(clamped.bands[2].gainDb == 0.0f);
    CHECK(clamped.bands[2].q == doctest::Approx(1.0));

    cfg.preampDb = 6.0f;
    cfg.crossfadeMs = 0;
    core::setEq(cfg);
    CHECK(core::getEq().preampDb == 0.0f);
    CHECK(core::getEq().crossfadeMs == 0u);
    cfg.preampDb = nanF;
    core::setEq(cfg);
    CHECK(core::getEq().preampDb == 0.0f);

    core::setEq(core::EqConfig{});
}

TEST_CASE("EQ RBJ biquad magnitude responses, gainDb ignored on filters and Nyquist safety") {
    constexpr uint32_t sr = 48000;
    core::EqBand b;
    b = {core::EqBandType::Peaking, 1000.0, 6.0f, 1.0};
    auto c = core_detail::compute_eq_biquad(b, sr);
    CHECK(eq_biquad_mag_db(c, 1000.0, sr) == doctest::Approx(6.0).epsilon(0.002));
    CHECK(eq_biquad_mag_db(c, 20.0, sr) < 0.3);
    CHECK(eq_biquad_mag_db(c, 20000.0, sr) < 0.3);

    b.gainDb = 0.0f;
    c = core_detail::compute_eq_biquad(b, sr);
    CHECK(std::abs(eq_biquad_mag_db(c, 500.0, sr)) < 1e-9);
    CHECK(std::abs(eq_biquad_mag_db(c, 8000.0, sr)) < 1e-9);

    b = {core::EqBandType::LowShelf, 200.0, -12.0f, 0.707};
    c = core_detail::compute_eq_biquad(b, sr);
    CHECK(eq_biquad_mag_db(c, 20.0, sr) == doctest::Approx(-12.0).epsilon(0.03));
    CHECK(std::abs(eq_biquad_mag_db(c, 10000.0, sr)) < 0.2);

    b = {core::EqBandType::HighShelf, 4000.0, 6.0f, 0.707};
    c = core_detail::compute_eq_biquad(b, sr);
    CHECK(eq_biquad_mag_db(c, 18000.0, sr) == doctest::Approx(6.0).epsilon(0.03));
    CHECK(std::abs(eq_biquad_mag_db(c, 50.0, sr)) < 0.2);

    core::EqBand lp1{core::EqBandType::LowPass, 1000.0, -12.0f, 0.707};
    core::EqBand lp2 = lp1; lp2.gainDb = 12.0f;
    const auto lp = core_detail::compute_eq_biquad(lp1, sr);
    const auto lpOtherGain = core_detail::compute_eq_biquad(lp2, sr);
    CHECK(lp.b0 == lpOtherGain.b0);
    CHECK(lp.b1 == lpOtherGain.b1);
    CHECK(lp.a1 == lpOtherGain.a1);
    CHECK(std::abs(eq_biquad_mag_db(lp, 20.0, sr)) < 0.1);
    CHECK(eq_biquad_mag_db(lp, 10000.0, sr) < -30.0);

    core::EqBand hp{core::EqBandType::HighPass, 1000.0, 0.0f, 0.707};
    const auto hpc = core_detail::compute_eq_biquad(hp, sr);
    CHECK(std::abs(eq_biquad_mag_db(hpc, 18000.0, sr)) < 0.2);
    CHECK(eq_biquad_mag_db(hpc, 30.0, sr) < -30.0);

    // 低采样率 Nyquist 保护：20000 Hz 在 sr=32000 下频率被压到 0.45*sr，系数必须有限且极点在单位圆内
    core::EqBand hi{core::EqBandType::LowPass, 20000.0, 0.0f, 0.707};
    const auto nyq = core_detail::compute_eq_biquad(hi, 32000);
    CHECK(std::isfinite(nyq.b0));
    CHECK(std::isfinite(nyq.a1));
    CHECK(std::isfinite(nyq.a2));
    CHECK(std::abs(nyq.a2) < 1.0);
}

TEST_CASE("EQ EqFilterBank bit-exact bypass, preamp plus EQ time-domain gain and resetStates") {
    core::EqConfig off;
    off.enabled = false;
    off.preampDb = -24.0f;  // 旁路时必须连同 preamp 一起忽略
    off.bands[0].gainDb = 12.0f;
    auto bypassBank = core_detail::make_eq_filter_bank(core_detail::clamp_eq_config(off), 48000, 2);
    REQUIRE(bypassBank->bypass);
    std::vector<float> dry(2048, 0.0f);
    for (std::size_t i = 0; i < dry.size(); ++i) {
        dry[i] = static_cast<float>(std::sin(0.37 * static_cast<double>(i))) * 0.7f;
    }
    std::vector<float> buf = dry;
    bypassBank->process(buf.data(), 1024);
    CHECK(std::memcmp(buf.data(), dry.data(), buf.size() * sizeof(float)) == 0);

    // 空 bands 即使 enabled=true 也等价旁路
    core::EqConfig emptyOn;
    emptyOn.enabled = true;
    emptyOn.bands.clear();
    auto emptyBank = core_detail::make_eq_filter_bank(core_detail::clamp_eq_config(emptyOn), 48000, 2);
    REQUIRE(emptyBank->bypass);

    // 1 段 +6 dB Peaking(1kHz) + preamp -6 dB：净增益应精确回到约 1.0（验证 preamp 与 EQ 级联相乘）
    core::EqConfig on;
    on.enabled = true;
    on.preampDb = -6.0206f;  // 20*log10(0.5)
    on.bands.assign(1, {core::EqBandType::Peaking, 1000.0, 6.0206f, 1.0});
    auto bank = core_detail::make_eq_filter_bank(core_detail::clamp_eq_config(on), 48000, 2);
    REQUIRE_FALSE(bank->bypass);
    REQUIRE(bank->coeffs.size() == 1u);

    const std::size_t totalFrames = 48000;
    const std::size_t settleFrames = 24000;
    std::vector<float> in(totalFrames * 2, 0.0f);
    for (std::size_t f = 0; f < totalFrames; ++f) {
        const float v = static_cast<float>(0.2 * std::sin(2.0 * core_detail::kPi * 1000.0 * f / 48000.0));
        in[f * 2] = v;
        in[f * 2 + 1] = v;
    }
    std::vector<float> outBuf = in;
    bank->process(outBuf.data(), totalFrames);
    double inPow = 0.0, outPow = 0.0;
    for (std::size_t f = settleFrames; f < totalFrames; ++f) {
        const double a = in[f * 2];
        const double b = outBuf[f * 2];
        inPow += a * a;
        outPow += b * b;
    }
    const double ratio = std::sqrt(outPow / inPow);
    CHECK(ratio == doctest::Approx(1.0).epsilon(0.01));

    // resetStates 清零延迟状态：冲激响应在重置后逐位可复现
    bank->resetStates();
    for (double v : bank->z1) CHECK(v == 0.0);
    for (double v : bank->z2) CHECK(v == 0.0);
    std::vector<float> imp1(512 * 2, 0.0f), imp2(512 * 2, 0.0f);
    imp1[0] = 1.0f;
    imp2[0] = 1.0f;
    bank->process(imp1.data(), 512);
    bank->resetStates();
    bank->process(imp2.data(), 512);
    CHECK(std::memcmp(imp1.data(), imp2.data(), imp1.size() * sizeof(float)) == 0);
}

TEST_CASE("EQ mix_eq_crossfade endpoints, linear interpolation and exact landing on new bank") {
    constexpr std::size_t kFrames = 60;
    std::vector<float> newOut(kFrames * 2, 1.0f);
    std::vector<float> oldOut(kFrames * 2, 0.0f);

    core_detail::mix_eq_crossfade(newOut.data(), oldOut.data(), kFrames, 2, 100, 0);
    CHECK(newOut[0] == doctest::Approx(0.01f));       // 第 1 帧 t = 1/100
    CHECK(newOut[59 * 2] == doctest::Approx(0.6f));   // 第 60 帧 t = 60/100

    // 第二段从 fadeDoneFrames=60 起跨到结束：第 100 帧 (索引 39) 精确落在 1.0f，且后续帧不改动 newOut
    for (auto& v : newOut) v = 1.0f;
    for (auto& v : oldOut) v = 0.5f;
    core_detail::mix_eq_crossfade(newOut.data(), oldOut.data(), kFrames, 2, 100, 60);
    CHECK(newOut[38 * 2] == doctest::Approx(0.995f));  // 第 99 帧 t = 99/100，0.5*(1-t) + 1.0*t
    CHECK(newOut[39 * 2] == 1.0f);                    // 第 100 帧精确落地
    CHECK(newOut[59 * 2] == 1.0f);                    // 淡化完成后余帧保持纯新组输出

    // crossfadeMs=0（fadeTotalFrames==0）：不混音，直接保留新组结果
    std::fill(newOut.begin(), newOut.end(), 2.5f);
    core_detail::mix_eq_crossfade(newOut.data(), oldOut.data(), kFrames, 2, 0, 0);
    CHECK(newOut[0] == 2.5f);
}

namespace {

struct MemStream {
    std::vector<uint8_t> bytes;
    int64_t pos = 0;
    int closeCalls = 0;
    int seekCalls = 0;
    int sizeCalls = 0;
};

int64_t mem_stream_read(void* opaque, uint8_t* buf, int64_t size) {
    auto* m = static_cast<MemStream*>(opaque);
    if (m->pos >= static_cast<int64_t>(m->bytes.size())) return 0;  // EOF 由 0 表达，适配器转成 AVERROR_EOF
    const int64_t avail = static_cast<int64_t>(m->bytes.size()) - m->pos;
    const int64_t n = size < avail ? size : avail;
    std::memcpy(buf, m->bytes.data() + m->pos, static_cast<size_t>(n));
    m->pos += n;
    return n;
}

int64_t mem_stream_seek(void* opaque, int64_t offset, int whence) {
    auto* m = static_cast<MemStream*>(opaque);
    ++m->seekCalls;
    const int64_t sz = static_cast<int64_t>(m->bytes.size());
    int64_t base = 0;
    if (whence == SEEK_SET) base = 0;
    else if (whence == SEEK_CUR) base = m->pos;
    else if (whence == SEEK_END) base = sz;
    else return -1;
    const int64_t target = base + offset;
    if (target < 0 || target > sz) return -1;
    m->pos = target;
    return m->pos;
}

int64_t mem_stream_size(void* opaque) {
    auto* m = static_cast<MemStream*>(opaque);
    ++m->sizeCalls;
    return static_cast<int64_t>(m->bytes.size());
}

void mem_stream_close(void* opaque) {
    auto* m = static_cast<MemStream*>(opaque);
    ++m->closeCalls;
}

}  // namespace

TEST_CASE("R10 CallbackAvio read/seek/size/EOF/stop semantics over pure C StreamSource") {
    MemStream m;
    m.bytes.resize(100000);
    for (size_t i = 0; i < m.bytes.size(); ++i) m.bytes[i] = static_cast<uint8_t>((i * 13 + 7) & 0xFF);

    core::StreamSource src{&m, mem_stream_read, mem_stream_seek, mem_stream_size, mem_stream_close};
    {
        core_detail::CallbackAvio avio(src);
        AVIOContext* ctx = avio.context();
        REQUIRE(ctx != nullptr);
        CHECK(ctx->seekable == AVIO_SEEKABLE_NORMAL);

        // 1) 顺序读取：经由 AVIO 缓冲层读 1000 字节内容完全匹配
        std::vector<uint8_t> out(2000, 0);
        CHECK(avio_read(ctx, out.data(), 1000) == 1000);
        CHECK(std::memcmp(out.data(), m.bytes.data(), 1000) == 0);

        // 2) AVSEEK_SIZE：返回正确总大小，且不调用 source.seek、不移动当前位置
        const int64_t posBeforeSize = avio_seek(ctx, 0, SEEK_CUR);
        const int seekCallsBefore = m.seekCalls;
        CHECK(avio_size(ctx) == 100000);
        CHECK(m.sizeCalls >= 1);
        CHECK(m.seekCalls == seekCallsBefore);
        CHECK(avio_seek(ctx, 0, SEEK_CUR) == posBeforeSize);

        // 3) 精确字节 seek 后读取匹配源数据
        REQUIRE(avio_seek(ctx, 50000, SEEK_SET) == 50000);
        CHECK(avio_read(ctx, out.data(), 500) == 500);
        CHECK(std::memcmp(out.data(), m.bytes.data() + 50000, 500) == 0);

        // 4) 末尾读取：先拿到剩余 50 字节，再读必须返回负错误码（绝不返回 0 引发死循环）
        REQUIRE(avio_seek(ctx, 99950, SEEK_SET) == 99950);
        CHECK(avio_read(ctx, out.data(), 200) == 50);
        CHECK(avio_read(ctx, out.data(), 200) < 0);

        // 5) stopFlag 置位后：新建 AVIO 首次读取立即返回负错误码中断
        std::atomic<bool> stopped{true};
        core_detail::CallbackAvio avioStopped(src, &stopped);
        REQUIRE(avioStopped.context() != nullptr);
        CHECK(avio_read(avioStopped.context(), out.data(), 64) < 0);
    }
    // CallbackAvio 只释放 AVIO buffer，不负责 close opaque：调用方显式 close 恰好一次
    CHECK(m.closeCalls == 0);
    src.close(src.opaque);
    CHECK(m.closeCalls == 1);
}

TEST_CASE("R10 CallbackAvio non-seekable stream and tiny EOF input cannot hang FFmpeg") {
    // 不可 seek 流：seekable 标志为 0，越过 AVIO 内部缓存窗口的外部 seek 失败，但顺序读正常
    // 注：刚读完 100B 时 AVIO 内部已缓存 32KB，FFmpeg avio_seek 对“缓存窗口内的偏移”允许直接拨指针，
    // 不会触发回调；因此这里在全新未读过的 AVIO 上 seek 到 5000（缓存为空，必然走 seek_cb 返回 ENOSYS）。
    MemStream m;
    m.bytes.assign(100000, 0x5A);
    core::StreamSource src{&m, mem_stream_read, nullptr, mem_stream_size, mem_stream_close};
    {
        core_detail::CallbackAvio avio(src);
        REQUIRE(avio.context() != nullptr);
        CHECK(avio.context()->seekable == 0);
        std::vector<uint8_t> out(100, 0);
        CHECK(avio_read(avio.context(), out.data(), 100) == 100);
    }
    // 直接调底层 seek 回调（绕过 FFmpeg avio_seek 对 ENOSYS 的“前向读模拟 seek”封装），
    // 验证我们的回调本身确实对非 seek 流返回负错误码。
    core_detail::CallbackAvio freshAvio(src);
    REQUIRE(freshAvio.context() != nullptr);
    AVIOContext* fctx = freshAvio.context();
    CHECK(fctx->seek(fctx->opaque, 5000, SEEK_SET) < 0);

    // 极小垃圾流 + 立即 EOF：必须在有限时间内探测失败返回，不得卡在 find_stream_info 死循环
    MemStream tiny;
    tiny.bytes.assign(64, 0);
    core::StreamSource tinySrc{&tiny, mem_stream_read, nullptr, mem_stream_size, mem_stream_close};
    core_detail::CallbackAvio avio(tinySrc);
    REQUIRE(avio.context() != nullptr);
    AVFormatContext* fmt = avformat_alloc_context();
    REQUIRE(fmt != nullptr);
    fmt->pb = avio.context();
    fmt->flags |= AVFMT_FLAG_CUSTOM_IO;

    const auto t0 = std::chrono::steady_clock::now();
    const int ret = avformat_open_input(&fmt, nullptr, nullptr, nullptr);
    const double sec = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    if (fmt) {
        fmt->pb = nullptr;  // 自定义 pb 由 CallbackAvio 管理，close_input 前先摘开
        avformat_close_input(&fmt);
    }
    CHECK(ret < 0);
    CHECK(sec < 2.0);
}

TEST_CASE("R10 CallbackAvio drives real FFmpeg avformat open, seek and packet read on in-memory WAV") {
    // 用现成 WAV 生成器造一个 1000ms 文件并读回内存字节
    const std::string tmpPath = write_test_wav(44100, 2, 1000);
    std::vector<uint8_t> wavBytes;
    {
        std::ifstream in(tmpPath, std::ios::binary);
        in.seekg(0, std::ios::end);
        wavBytes.resize(static_cast<size_t>(in.tellg()));
        in.seekg(0, std::ios::beg);
        in.read(reinterpret_cast<char*>(wavBytes.data()), static_cast<std::streamsize>(wavBytes.size()));
    }
    std::filesystem::remove(tmpPath);
    REQUIRE(wavBytes.size() > 44);

    MemStream m;
    m.bytes = std::move(wavBytes);
    core::StreamSource src{&m, mem_stream_read, mem_stream_seek, mem_stream_size, mem_stream_close};
    core_detail::CallbackAvio avio(src);
    REQUIRE(avio.context() != nullptr);

    AVFormatContext* fmt = avformat_alloc_context();
    REQUIRE(fmt != nullptr);
    fmt->pb = avio.context();
    fmt->flags |= AVFMT_FLAG_CUSTOM_IO;

    int ret = avformat_open_input(&fmt, nullptr, nullptr, nullptr);
    REQUIRE(ret >= 0);
    REQUIRE(avformat_find_stream_info(fmt, nullptr) >= 0);
    const int audioIdx = av_find_best_stream(fmt, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
    REQUIRE(audioIdx >= 0);

    // 定位到 600ms 处：验证自定义 seek_cb 经 AVIO_SEEKABLE_NORMAL 被 demuxer 正常调用
    AVStream* st = fmt->streams[audioIdx];
    const int64_t targetTs = av_rescale_q(600, AVRational{1, 1000}, st->time_base);
    REQUIRE(av_seek_frame(fmt, audioIdx, targetTs, AVSEEK_FLAG_BACKWARD) >= 0);

    AVPacket* pkt = av_packet_alloc();
    REQUIRE(pkt != nullptr);
    bool readPacket = false;
    for (int i = 0; i < 10; ++i) {
        if (av_read_frame(fmt, pkt) < 0) break;
        if (pkt->stream_index == audioIdx) {
            readPacket = true;
            av_packet_unref(pkt);
            break;
        }
        av_packet_unref(pkt);
    }
    av_packet_free(&pkt);
    CHECK(readPacket);
    CHECK(m.seekCalls > 0);  // seek_cb 确实被调用过

    // 释放顺序验证：先关 AVFormatContext（摘掉自定义 pb），再释放 AVIO，最后由外部 close 流恰好一次
    fmt->pb = nullptr;
    avformat_close_input(&fmt);
    avio.reset();
    CHECK(avio.context() == nullptr);
    CHECK(m.closeCalls == 0);
    src.close(src.opaque);
    CHECK(m.closeCalls == 1);
}

namespace {

// 纯标准 C stdio 参考包装：不依赖任何平台 API（未来 Android 可把 FILE* 换成 fd/SAF 句柄，core 完全不用改）
struct FileStreamHolder {
    FILE* fp = nullptr;
    int* closeCount = nullptr;  // 外部栈上计数器，holder 在 close 里 delete 后仍可验证 close 次数
};

int64_t file_stream_read(void* opaque, uint8_t* buf, int64_t size) {
    auto* h = static_cast<FileStreamHolder*>(opaque);
    if (!h || !h->fp || size <= 0) return 0;
    const size_t n = std::fread(buf, 1, static_cast<size_t>(size), h->fp);
    if (n == 0 && std::ferror(h->fp)) return -1;
    return static_cast<int64_t>(n);
}

int64_t file_stream_seek(void* opaque, int64_t offset, int whence) {
    auto* h = static_cast<FileStreamHolder*>(opaque);
    if (!h || !h->fp) return -1;
    if (std::fseek(h->fp, static_cast<long>(offset), whence) != 0) return -1;
    return static_cast<int64_t>(std::ftell(h->fp));
}

int64_t file_stream_size(void* opaque) {
    auto* h = static_cast<FileStreamHolder*>(opaque);
    if (!h || !h->fp) return -1;
    const long cur = std::ftell(h->fp);
    if (std::fseek(h->fp, 0, SEEK_END) != 0) return -1;
    const long end = std::ftell(h->fp);
    std::fseek(h->fp, cur, SEEK_SET);
    return end >= 0 ? static_cast<int64_t>(end) : -1;
}

void file_stream_close(void* opaque) {
    auto* h = static_cast<FileStreamHolder*>(opaque);
    if (!h) return;
    if (h->fp) {
        std::fclose(h->fp);
        h->fp = nullptr;
    }
    if (h->closeCount) ++(*h->closeCount);
    delete h;  // opaque 本体也一并释放：若 core 之后误触碰 opaque 将直接暴露
}

core::StreamSource make_file_source(const std::string& path, int& closeCount, bool seekable) {
    FILE* fp = std::fopen(path.c_str(), "rb");
    REQUIRE(fp != nullptr);
    auto* h = new FileStreamHolder{fp, &closeCount};
    return core::StreamSource{h,
                              &file_stream_read,
                              seekable ? &file_stream_seek : nullptr,
                              &file_stream_size,
                              &file_stream_close};
}

}  // namespace

TEST_CASE("R11 FILE* stream wrapper plays synchronously to completion and closes exactly once") {
    const std::string path = write_test_wav(44100, 2, 1000);
    int closeCount = 0;
    const auto info = core::playStream(make_file_source(path, closeCount, true));
    if (info.result != core::PlayResult::DeviceInitFail
        && info.result != core::PlayResult::DeviceStartFail) {
        CHECK(info.result == core::PlayResult::Ok);
        CHECK(info.duration_ms >= 990);
        CHECK(info.duration_ms <= 1010);
        CHECK(info.played_ms >= 950);
        CHECK(info.played_ms <= 1050);
    }
    CHECK(closeCount == 1);

    // 流会话结束后槽位完全释放：立即用 playStream 再播一次也能正常播完
    int closeCount2 = 0;
    const auto info2 = core::playStream(make_file_source(path, closeCount2, true));
    if (info.result != core::PlayResult::DeviceInitFail) {
        CHECK(info2.result == core::PlayResult::Ok);
    }
    CHECK(closeCount2 == 1);
    std::filesystem::remove(path);  // 文件句柄已 fclose，Windows 下可立即删除
}

TEST_CASE("R11 playStreamAsync supports precise seek on seekable stream and plays to Ok") {
    const std::string path = write_test_wav(44100, 2, 3500);
    int closeCount = 0;
    InfoCaptureCtx ctx;
    const auto rc = core::playStreamAsync(make_file_source(path, closeCount, true),
                                          &info_capture_cb, &ctx);
    if (rc == core::PlayResult::DeviceInitFail || rc == core::PlayResult::DeviceStartFail) {
        CHECK(closeCount == 1);
        std::filesystem::remove(path);
        return;
    }
    REQUIRE(rc == core::PlayResult::Ok);
    for (int i = 0; i < 300 && !core::isPlaying(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    REQUIRE(core::isPlaying());

    core::seek(2500);  // 自定义 AVIO seek_cb → av_seek_frame → 精确裁剪
    REQUIRE(wait_position_in(2480, 2650, std::chrono::milliseconds(700)));

    core::PlaybackFinishedInfo finalInfo{};
    {
        std::unique_lock<std::mutex> lk(ctx.mtx);
        const bool done = ctx.cv.wait_for(lk, std::chrono::seconds(4), [&ctx]() { return ctx.cbCount == 1; });
        REQUIRE(done);
        finalInfo = ctx.info;
    }
    CHECK(finalInfo.result == core::PlayResult::Ok);
    CHECK(finalInfo.duration_ms >= 3490);
    CHECK(finalInfo.duration_ms <= 3510);
    // 发声时长 = 前段短播 + seek 后剩余约 1s（远小于整曲 3.5s，也大于 1s）
    CHECK(finalInfo.played_ms >= 950);
    CHECK(finalInfo.played_ms <= 1900);
    CHECK(closeCount == 1);
    std::filesystem::remove(path);
}

TEST_CASE("R11 non-seekable stream ignores seek() without jumping or interrupting playback") {
    const std::string path = write_test_wav(44100, 2, 2000);
    int closeCount = 0;
    R11CbWaitCtx ctx;
    const auto rc = core::playStreamAsync(make_file_source(path, closeCount, false),
                                          &r11_cb_wait, &ctx);
    if (rc == core::PlayResult::DeviceInitFail || rc == core::PlayResult::DeviceStartFail) {
        CHECK(closeCount == 1);
        std::filesystem::remove(path);
        return;
    }
    REQUIRE(rc == core::PlayResult::Ok);
    for (int i = 0; i < 300 && !core::isPlaying(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    REQUIRE(core::isPlaying());

    const int64_t playedBefore = core::getPlayedMs();
    core::seek(1500);  // 不可 seek 流：应被忽略，绝不能跳变到 1500 也不能中断播放
    std::this_thread::sleep_for(std::chrono::milliseconds(250));

    CHECK(core::isPlaying());
    const uint64_t posAfter = core::getPositionMs();
    MESSAGE("non-seekable after seek(1500): pos=" << posAfter << " playedBefore=" << playedBefore);
    CHECK(posAfter < 800);  // 位置仍在原 0~几百毫秒段自然前进，没跳到 1500
    CHECK(core::getPlayedMs() > playedBefore + 100);

    core::stop();
    {
        std::unique_lock<std::mutex> lk(ctx.mtx);
        const bool done = ctx.cv.wait_for(lk, std::chrono::milliseconds(1000), [&ctx]() { return ctx.cbCount == 1; });
        CHECK(done);
        CHECK(ctx.info.result == core::PlayResult::Stopped);
    }
    CHECK(closeCount == 1);
    std::filesystem::remove(path);
}

namespace {

// MPEG1 Layer III CBR 帧解析：夹具为 128kbps/44.1kHz 无 Xing 头的标准 CBR 流
struct Mp3FrameSpan {
    size_t off;
    size_t len;
};

std::vector<Mp3FrameSpan> parse_mp3_frames(const std::vector<uint8_t>& bytes) {
    static constexpr int kBitrateKbps[16] = {
        0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 0};
    std::vector<Mp3FrameSpan> out;
    size_t i = 0;
    while (i + 4 <= bytes.size()) {
        if (bytes[i] == 0xFF && (bytes[i + 1] & 0xE0) == 0xE0) {
            const int ver = (bytes[i + 1] >> 3) & 3;      // 3 = MPEG1
            const int layer = (bytes[i + 1] >> 1) & 3;    // 1 = Layer III
            const int brIdx = (bytes[i + 2] >> 4) & 0xF;
            const int srIdx = (bytes[i + 2] >> 2) & 3;
            const int pad = (bytes[i + 2] >> 1) & 1;
            if (ver == 3 && layer == 1 && brIdx > 0 && brIdx < 15 && srIdx < 3) {
                const int sr = (srIdx == 0 ? 44100 : (srIdx == 1 ? 48000 : 32000));
                const size_t len = static_cast<size_t>((144 * kBitrateKbps[brIdx] * 1000) / sr + pad);
                if (i + len <= bytes.size()) {
                    out.push_back({i, len});
                    i += len;
                    continue;
                }
            }
        }
        ++i;
    }
    return out;
}

std::vector<uint8_t> read_fixture_mp3_bytes() {
    const auto path = std::filesystem::path(__FILE__).parent_path()
        / "fixtures" / "test_cbr_tone.mp3";
    std::ifstream in(path, std::ios::binary);
    REQUIRE(in.good());
    return std::vector<uint8_t>(std::istreambuf_iterator<char>(in),
                                std::istreambuf_iterator<char>());
}

// 保留 MPEG 帧头完整，仅打乱 [startIdx, startIdx + count) 帧的音频负载：
// demuxer 仍按原帧边界切包，但 mp3 解码器对这些包返回 AVERROR_INVALIDDATA。
void scramble_mp3_frame_payloads(std::vector<uint8_t>& bytes,
                                 const std::vector<Mp3FrameSpan>& frames,
                                 size_t startIdx, size_t count) {
    REQUIRE(startIdx + count <= frames.size());
    for (size_t k = startIdx; k < startIdx + count; ++k) {
        for (size_t j = frames[k].off + 4; j < frames[k].off + frames[k].len; ++j) {
            bytes[j] = static_cast<uint8_t>((j * 73 + 19) & 0xFF);
        }
    }
}

}  // namespace

TEST_CASE("R12 MP3 burst of 8 corrupted frames (<32 threshold) is skipped and playback finishes Ok") {
    // 测试目的：验证连续 8 个坏压缩包触发 8 次 avcodec_send_packet 错误但未达 32 次熔断阈值时，
    // 解码器跳过坏包、继续解码后续约 3 秒的好音频，最终回调 Ok（不自杀）。
    std::vector<uint8_t> bytes = read_fixture_mp3_bytes();
    const auto frames = parse_mp3_frames(bytes);
    REQUIRE(frames.size() >= 120);  // 4s CBR 夹具约 155 帧

    // 从第 40 帧（约 1.05s 处）连续篡改 8 帧（持续约 0.21s 坏包）
    scramble_mp3_frame_payloads(bytes, frames, 40, 8);

    MemStream m;
    m.bytes = std::move(bytes);
    core::StreamSource src{&m, mem_stream_read, mem_stream_seek, mem_stream_size, mem_stream_close};
    InfoCaptureCtx ctx;
    const auto rc = core::playStreamAsync(src, &info_capture_cb, &ctx);
    if (rc == core::PlayResult::DeviceInitFail || rc == core::PlayResult::DeviceStartFail) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        return;
    }
    REQUIRE(rc == core::PlayResult::Ok);

    core::PlaybackFinishedInfo info{};
    {
        std::unique_lock<std::mutex> lk(ctx.mtx);
        const bool done = ctx.cv.wait_for(lk, std::chrono::seconds(6), [&ctx]() { return ctx.cbCount == 1; });
        REQUIRE(done);
        info = ctx.info;
    }
    MESSAGE("8-corrupt-burst MP3: result=" << static_cast<int>(info.result)
            << " played_ms=" << info.played_ms << " duration_ms=" << info.duration_ms);
    CHECK(info.result == core::PlayResult::Ok);
    CHECK(info.duration_ms >= 3950);
    CHECK(info.duration_ms <= 4150);
    // 坏包点在 ~1.05s：若中途自杀 played_ms 只会在 ~1s；能走到 >3s 说明跨过错帧继续播完了后续好音频
    CHECK(info.played_ms >= 3000);
    CHECK(info.played_ms < 4100);
    CHECK(m.closeCalls == 1);
}

TEST_CASE("R12 MP3 burst of 40 consecutive corrupted frames (>32 threshold) trips DecodeFail cleanly") {
    // 测试目的：连续篡改 40 帧（每帧都产生 avcodec_send_packet 的 AVERROR_INVALIDDATA 且中间无成功帧），
    // 第 32 次连续失败应触发熔断，返回 DecodeFail、停止后续播放、释放文件句柄和槽位，不影响下一首正常播放。
    std::vector<uint8_t> bytes = read_fixture_mp3_bytes();
    const auto frames = parse_mp3_frames(bytes);
    REQUIRE(frames.size() >= 120);
    scramble_mp3_frame_payloads(bytes, frames, 40, 40);

    auto badPath = std::filesystem::path(make_temp_wav_path("mp3_burst40"));
    badPath.replace_extension(".mp3");
    {
        std::ofstream out(badPath, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    }

    const auto t0 = std::chrono::steady_clock::now();
    const auto info = core::playFile(badPath.string().c_str());
    const double wallSec = std::chrono::duration<double>(
        std::chrono::steady_clock::now() - t0).count();
    MESSAGE("40-corrupt-burst MP3: result=" << static_cast<int>(info.result)
            << " played_ms=" << info.played_ms << " duration_ms=" << info.duration_ms
            << " wall_sec=" << wallSec);

    if (info.result == core::PlayResult::DeviceInitFail
        || info.result == core::PlayResult::DeviceStartFail) {
        std::filesystem::remove(badPath);
        return;
    }
    CHECK(info.result == core::PlayResult::DecodeFail);
    // 解码器填 ring 远快于声卡实时消耗：熔断发生在内容第 72 帧（约 1.88s 内容位置）之前，
    // 但 ring 里尚未播出的预填数据直接丢弃不走尾音，所以声卡实际播出的 played_ms 只有前段极短时间（远小于整曲 4s）。
    CHECK(info.played_ms < 2000);
    CHECK(wallSec < 4.0);
    CHECK_FALSE(core::isPlaying());

    // 文件句柄与槽位均已释放：临时 mp3 立即可删，紧随其后的正常播放不受影响
    std::filesystem::remove(badPath);
    const std::string goodWav = write_test_wav(44100, 2, 400);
    const auto goodInfo = core::playFile(goodWav.c_str());
    CHECK(goodInfo.result == core::PlayResult::Ok);
    CHECK(goodInfo.played_ms >= 350);
    std::filesystem::remove(goodWav);
}

TEST_CASE("Tuning getTuning defaults and setTuning clamping and restore") {
    const core::TuningConfig orig = core::getTuning();
    // 验证默认配置与旧内置调参完全一致
    CHECK(orig.ringBufferSeconds == 2);
    CHECK(orig.prebufferMs == 200);
    CHECK(orig.seekPrebufferMs == 200);
    CHECK(orig.prebufferMaxWaitMs == 3000);
    CHECK(orig.cvTimeoutMs == 50);
    CHECK(orig.maxConsecutiveErrors == 32);
    CHECK(orig.maxEagainRetries == 16);
    CHECK(orig.streamEagainWaitMs == 5);

    core::TuningConfig zero{};
    zero.ringBufferSeconds = 0;
    zero.prebufferMs = 0;
    zero.seekPrebufferMs = 0;
    zero.prebufferMaxWaitMs = 0;
    zero.cvTimeoutMs = 0;  // 最危险的 0：绝不能原样生效造成忙等
    zero.maxConsecutiveErrors = -10;
    zero.maxEagainRetries = 0;
    zero.streamEagainWaitMs = 0;
    core::setTuning(zero);
    const auto lowClamped = core::getTuning();
    CHECK(lowClamped.ringBufferSeconds == 1);
    CHECK(lowClamped.prebufferMs == 20);
    CHECK(lowClamped.seekPrebufferMs == 20);
    CHECK(lowClamped.prebufferMaxWaitMs == 50);
    CHECK(lowClamped.cvTimeoutMs == 10);
    CHECK(lowClamped.maxConsecutiveErrors == 1);
    CHECK(lowClamped.maxEagainRetries == 1);
    CHECK(lowClamped.streamEagainWaitMs == 1);

    core::TuningConfig huge{};
    huge.ringBufferSeconds = 999;
    huge.prebufferMs = 999999;
    huge.seekPrebufferMs = 999999;
    huge.prebufferMaxWaitMs = 9999999;
    huge.cvTimeoutMs = 999999;
    huge.maxConsecutiveErrors = 99999999;
    huge.maxEagainRetries = 999999;
    huge.streamEagainWaitMs = 999999;
    core::setTuning(huge);
    const auto highClamped = core::getTuning();
    CHECK(highClamped.ringBufferSeconds == 30);
    CHECK(highClamped.prebufferMs == 10000);
    CHECK(highClamped.seekPrebufferMs == 10000);
    CHECK(highClamped.prebufferMaxWaitMs == 60000);
    CHECK(highClamped.cvTimeoutMs == 2000);
    CHECK(highClamped.maxConsecutiveErrors == 100000);
    CHECK(highClamped.maxEagainRetries == 1000);
    CHECK(highClamped.streamEagainWaitMs == 500);

    core::setTuning(orig);
    CHECK(core::getTuning().cvTimeoutMs == orig.cvTimeoutMs);
}

TEST_CASE("Tuning prebufferMs larger than ring is capped so start never stalls on timeout") {
    // 外部把 ring 设到最小 1s，同时把预缓冲设到 10s：若无 ring 80% 上限保护，
    // 预填目标 10s 永远填不满，每次开播都会硬等满 prebufferMaxWaitMs（默认 3s）才放行。
    core::TuningConfig cfg = core::getTuning();
    const core::TuningConfig orig = cfg;
    cfg.ringBufferSeconds = 1;
    cfg.prebufferMs = 10000;
    cfg.prebufferMaxWaitMs = 3000;
    core::setTuning(cfg);

    const std::string path = write_test_wav(44100, 2, 1200);
    const auto t0 = std::chrono::steady_clock::now();
    const auto info = core::playFile(path.c_str());
    const double wallSec = std::chrono::duration<double>(
        std::chrono::steady_clock::now() - t0).count();
    core::setTuning(orig);

    if (info.result != core::PlayResult::DeviceInitFail
        && info.result != core::PlayResult::DeviceStartFail) {
        CHECK(info.result == core::PlayResult::Ok);
        // 1.2s 音频正常播放墙钟应约 1.2~2s；若预填卡满 3s 超时会超过 4s
        CHECK(wallSec < 3.0);
    }
    std::filesystem::remove(path);
}

TEST_CASE("Tuning live update during playback is thread-safe and persists for next track") {
    const std::string path = write_test_wav(44100, 2, 2500);
    const core::TuningConfig orig = core::getTuning();

    InfoCaptureCtx ctx;
    REQUIRE(core::playFileAsync(path.c_str(), &info_capture_cb, &ctx) == core::PlayResult::Ok);
    for (int i = 0; i < 300 && !core::isPlaying(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if (core::isPlaying()) {
        core::TuningConfig live = core::getTuning();
        live.seekPrebufferMs = 80;     // 实时生效旋钮
        live.maxConsecutiveErrors = 64; // 实时生效旋钮
        live.ringBufferSeconds = 3;    // 下一首生效旋钮：中途改不能弄坏当前 ring（当前 ring 仍是开播时的 2s）
        core::setTuning(live);
        const auto nowT = core::getTuning();
        CHECK(nowT.seekPrebufferMs == 80);
        CHECK(nowT.maxConsecutiveErrors == 64);

        core::seek(1500);  // 使用新 seekPrebufferMs(80ms) 完成本次 seek
        CHECK(wait_position_in(1480, 1620, std::chrono::milliseconds(800)));
    }

    core::stop();
    {
        std::unique_lock<std::mutex> lk(ctx.mtx);
        ctx.cv.wait_for(lk, std::chrono::seconds(3), [&ctx]() { return ctx.cbCount == 1; });
    }

    // 下一首开播应正常应用新的 ringBufferSeconds=3 / prebufferMs 等参数，不崩溃且正常播
    const std::string nextPath = write_test_wav(44100, 2, 500);
    const auto nextInfo = core::playFile(nextPath.c_str());
    if (nextInfo.result != core::PlayResult::DeviceInitFail
        && nextInfo.result != core::PlayResult::DeviceStartFail) {
        CHECK(nextInfo.result == core::PlayResult::Ok);
    }
    std::filesystem::remove(nextPath);

    core::setTuning(orig);
    std::filesystem::remove(path);
}

TEST_CASE("OutputInfo returns idle zeros and real output/source metrics during WAV and MP3 playback") {
    // 1) 空闲态：active=false，数值清零，格式 Unknown
    const auto idle = core::getOutputInfo();
    CHECK(!idle.active);
    CHECK(idle.sampleRate == 0);
    CHECK(idle.channels == 0);
    CHECK(idle.sampleFormat == core::SampleFormat::Unknown);
    CHECK(idle.sourceBitrateBps == 0);
    CHECK(idle.sourceCodecName.empty());

    // 2) 播放 44.1kHz WAV：输出被 miniaudio 重采样为 48kHz F32，而 source 信息保持 44.1kHz / 原始声道 / PCM 码率
    const std::string wavPath = write_test_wav(44100, 2, 2000);
    R11CbWaitCtx w1;
    REQUIRE(core::playFileAsync(wavPath.c_str(), &r11_cb_wait, &w1) == core::PlayResult::Ok);
    for (int i = 0; i < 300 && !core::isPlaying(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    core::OutputInfo wavInfo = core::getOutputInfo();
    if (wavInfo.active) {
        CHECK(wavInfo.sampleRate == 48000);
        CHECK(wavInfo.channels == 2);
        CHECK(wavInfo.sampleFormat == core::SampleFormat::F32);
        CHECK(wavInfo.outputBitrateBps == 48000LL * 2 * 32);

        // 等音源 openDecoder 完成（预缓冲后 sourceInfoReady 通常已就绪）
        for (int i = 0; i < 200 && wavInfo.sourceCodecName.empty(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            wavInfo = core::getOutputInfo();
        }
        CHECK(wavInfo.sourceSampleRate == 44100);
        CHECK(wavInfo.sourceChannels == 2);
        CHECK(wavInfo.sourceBitrateBps == 44100LL * 2 * 16);  // 16-bit PCM 码率 1411200 bps
        CHECK(wavInfo.sourceCodecName.find("pcm") != std::string::npos);
    }
    core::stop();
    {
        std::unique_lock<std::mutex> lk(w1.mtx);
        w1.cv.wait_for(lk, std::chrono::seconds(3), [&w1]() { return w1.cbCount == 1; });
    }
    std::filesystem::remove(wavPath);
    CHECK(!core::getOutputInfo().active);

    // 3) 播放 MP3 夹具：音源码率约 128kbps、解码器名含 mp3、音源采样率 44100
    const std::string mp3Path = (std::filesystem::path(__FILE__).parent_path()
        / "fixtures" / "test_cbr_tone.mp3").string();
    R11CbWaitCtx w2;
    REQUIRE(core::playFileAsync(mp3Path.c_str(), &r11_cb_wait, &w2) == core::PlayResult::Ok);
    for (int i = 0; i < 300 && !core::isPlaying(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    core::OutputInfo mp3Info = core::getOutputInfo();
    for (int i = 0; i < 200 && mp3Info.sourceCodecName.empty(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        mp3Info = core::getOutputInfo();
    }
    MESSAGE("MP3 OutputInfo: outSr=" << mp3Info.sampleRate << " outCh=" << mp3Info.channels
            << " srcSr=" << mp3Info.sourceSampleRate << " srcBr=" << mp3Info.sourceBitrateBps
            << " codec=" << mp3Info.sourceCodecName);
    if (mp3Info.active && !mp3Info.sourceCodecName.empty()) {
        CHECK(mp3Info.sampleRate == 48000);
        CHECK(mp3Info.channels == 2);
        CHECK(mp3Info.sampleFormat == core::SampleFormat::F32);
        CHECK(mp3Info.sourceSampleRate == 44100);
        CHECK(mp3Info.sourceChannels == 2);
        CHECK(mp3Info.sourceBitrateBps >= 100000);
        CHECK(mp3Info.sourceBitrateBps <= 160000);
        CHECK(mp3Info.sourceCodecName.find("mp3") != std::string::npos);
    }
    core::stop();
    {
        std::unique_lock<std::mutex> lk(w2.mtx);
        w2.cv.wait_for(lk, std::chrono::seconds(3), [&w2]() { return w2.cbCount == 1; });
    }
    CHECK(!core::getOutputInfo().active);
}

TEST_CASE("EQ live dynamic setEq crossfades, seek state reset and exact-once completion callback") {
    const std::string path = write_test_wav(44100, 2, 3500, 1000.0);
    REQUIRE_FALSE(path.empty());

    core::setEq(core::EqConfig{});
    core::setVolume(0.0f);

    CountingCbCtx ctx;
    const auto rc = core::playFileAsync(path.c_str(), &counting_cb, &ctx);
    if (rc != core::PlayResult::Ok) {
        CHECK((rc == core::PlayResult::DeviceInitFail || rc == core::PlayResult::DeviceStartFail));
        core::setEq(core::EqConfig{});
        std::filesystem::remove(path);
        return;
    }
    for (int i = 0; i < 300 && !core::isPlaying(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    REQUIRE(core::isPlaying());

    // 1) 播放中途开启 EQ（10 段中改 3 段不同曲线类型 + preamp + crossfade）
    core::EqConfig cfg;
    cfg.enabled = true;
    cfg.preampDb = -3.0f;
    cfg.crossfadeMs = 50;
    cfg.bands[0].gainDb = 9.0f;
    cfg.bands[1] = {core::EqBandType::LowShelf, 120.0, 6.0f, 0.8};
    cfg.bands[2] = {core::EqBandType::HighShelf, 6000.0, -4.0f, 1.2};
    core::setEq(cfg);
    CHECK(core::getEq().bands[0].gainDb == doctest::Approx(9.0f));
    std::this_thread::sleep_for(std::chrono::milliseconds(90));

    // 2) 缩减到 3 段并加长 crossfade 到 120ms
    cfg.preampDb = -6.0f;
    cfg.crossfadeMs = 120;
    cfg.bands.resize(3);
    cfg.bands[0].gainDb = -8.0f;
    core::setEq(cfg);
    std::this_thread::sleep_for(std::chrono::milliseconds(150));

    // 3) 切到 enabled=false（整体旁路）并淡化，随后用 enabled=true 但空 bands（等效旁路）+ crossfadeMs=0 直切
    cfg.enabled = false;
    cfg.crossfadeMs = 50;
    core::setEq(cfg);
    std::this_thread::sleep_for(std::chrono::milliseconds(90));
    cfg.enabled = true;
    cfg.bands.clear();
    cfg.crossfadeMs = 0;
    core::setEq(cfg);
    std::this_thread::sleep_for(std::chrono::milliseconds(40));

    // 4) 长 crossfade（400ms）进行中发起 seek（清空 ring 时回调内重置 z1/z2），
    //    不等待旧淡化完成立刻再下发 64 段新配置（测试淡化嵌套切换不崩、不错位）
    cfg.enabled = true;
    cfg.crossfadeMs = 400;
    cfg.bands.assign(10, {core::EqBandType::Peaking, 1000.0, 12.0f, 0.8});
    cfg.preampDb = -24.0f;
    core::setEq(cfg);
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    core::seek(2000);
    std::this_thread::sleep_for(std::chrono::milliseconds(10));

    cfg.bands.assign(64, {core::EqBandType::Peaking, 2500.0, -12.0f, 2.0});
    cfg.bands[3].type = core::EqBandType::LowPass;
    cfg.bands[7].type = core::EqBandType::HighPass;
    cfg.crossfadeMs = 500;
    core::setEq(cfg);
    CHECK(core::getEq().bands.size() == 64u);
    std::this_thread::sleep_for(std::chrono::milliseconds(80));

    // 5) 播放中灌入 NaN/越界参数：getEq 必须全部截断在合法范围内，播放继续
    cfg.preampDb = std::numeric_limits<float>::quiet_NaN();
    cfg.crossfadeMs = 100000;
    cfg.bands[0] = {static_cast<core::EqBandType>(99), 1.0, 50.0f, 0.001};
    core::setEq(cfg);
    const core::EqConfig afterNaN = core::getEq();
    CHECK(afterNaN.preampDb == 0.0f);
    CHECK(afterNaN.crossfadeMs == 500u);
    CHECK(afterNaN.bands[0].type == core::EqBandType::Peaking);
    CHECK(afterNaN.bands[0].freqHz == doctest::Approx(20.0));
    CHECK(afterNaN.bands[0].gainDb == doctest::Approx(12.0f));

    // 自然播完（2.0s 处 seek 后剩余约 1.5s）：应恰好回调 1 次且结果为 Ok
    bool finishedNaturally = false;
    {
        std::unique_lock<std::mutex> lk(ctx.mtx);
        finishedNaturally = ctx.cv.wait_for(lk, std::chrono::seconds(10), [&ctx]() { return ctx.cbCount == 1; });
        if (finishedNaturally) CHECK(ctx.lastResult == core::PlayResult::Ok);
    }
    if (!finishedNaturally) {
        core::stop();
        std::unique_lock<std::mutex> lk(ctx.mtx);
        ctx.cv.wait_for(lk, std::chrono::seconds(3), [&ctx]() { return ctx.cbCount == 1; });
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(120));
    {
        std::lock_guard<std::mutex> lk(ctx.mtx);
        CHECK(ctx.cbCount == 1);  // 绝不重复回调
    }
    CHECK(core::isPlaying() == false);

    core::setEq(core::EqConfig{});
    core::setVolume(0.0f);
    CHECK(core::getEq().enabled == false);
    CHECK(core::getEq().bands.size() == 10u);
    std::filesystem::remove(path);
}

TEST_CASE("EQ concurrent setEq/getEq storm from multiple threads during playback is race-free") {
    const std::string path = write_test_wav(48000, 2, 2500, 440.0);
    REQUIRE_FALSE(path.empty());

    core::setEq(core::EqConfig{});
    CountingCbCtx ctx;
    const auto rc = core::playFileAsync(path.c_str(), &counting_cb, &ctx);
    if (rc != core::PlayResult::Ok) {
        CHECK((rc == core::PlayResult::DeviceInitFail || rc == core::PlayResult::DeviceStartFail));
        core::setEq(core::EqConfig{});
        std::filesystem::remove(path);
        return;
    }
    for (int i = 0; i < 300 && !core::isPlaying(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    const std::size_t bandCounts[] = {0, 1, 3, 10, 64, 80};
    const uint32_t fades[] = {0, 1, 15, 60, 500};
    std::vector<std::thread> threads;
    std::atomic<int> badSnapshots{0};
    for (int t = 0; t < 4; ++t) {
        threads.emplace_back([t, &bandCounts, &fades, &badSnapshots]() {
            uint32_t lcg = static_cast<uint32_t>(12345 + t * 7777);
            for (int it = 0; it < 120; ++it) {
                lcg = lcg * 1664525u + 1013904223u;
                core::EqConfig c;
                c.enabled = ((lcg >> 8) & 1u) != 0;
                c.preampDb = static_cast<float>(static_cast<int>(lcg % 600) - 300) * 0.1f;
                c.crossfadeMs = fades[(lcg >> 12) % 5];
                const std::size_t nb = bandCounts[(lcg >> 16) % 6];
                c.bands.resize(nb);
                for (std::size_t i = 0; i < nb; ++i) {
                    lcg = lcg * 1664525u + 1013904223u;
                    c.bands[i].type = static_cast<core::EqBandType>((lcg >> 4) % 7);
                    c.bands[i].freqHz = static_cast<double>((lcg % 30000) - 5000);
                    c.bands[i].gainDb = static_cast<float>(static_cast<int>(lcg % 600) - 300) * 0.1f;
                    c.bands[i].q = 0.1 + static_cast<double>((lcg >> 10) % 200) * 0.1;
                }
                if (it % 25 == 0) c.preampDb = std::numeric_limits<float>::quiet_NaN();
                core::setEq(c);
                const core::EqConfig snap = core::getEq();
                if (snap.bands.size() > 64u || snap.preampDb < -24.0f || snap.preampDb > 0.0f
                    || snap.crossfadeMs > 500u) {
                    ++badSnapshots;
                }
            }
        });
    }
    for (auto& th : threads) th.join();
    CHECK(badSnapshots.load() == 0);

    core::stop();
    {
        std::unique_lock<std::mutex> lk(ctx.mtx);
        ctx.cv.wait_for(lk, std::chrono::seconds(3), [&ctx]() { return ctx.cbCount == 1; });
        CHECK(ctx.cbCount == 1);
    }

    core::setEq(core::EqConfig{});
    core::setVolume(0.0f);
    std::filesystem::remove(path);
}

TEST_CASE("Fade stop fades out before Stopped callback and stopImmediate and paused stop cut hard") {
    const std::string path = write_test_wav(44100, 2, 6000);
    REQUIRE_FALSE(path.empty());

    // 1) 正常播放中 stop()：非阻塞立即返回、isPlaying 立即 false、淡出期间 position/played 继续推进，
    //    约 fadeMs 后回调恰好一次且 result=Stopped，pause/resume/seek 在停止淡出窗口内不生效
    {
        core::FadeConfig fc;
        fc.fadeMs = 300;
        fc.curve = core::FadeCurve::Linear;
        core::setFadeConfig(fc);

        InfoCaptureCtx ctx{};
        REQUIRE(core::playFileAsync(path.c_str(), info_capture_cb, &ctx) == core::PlayResult::Ok);
        for (int i = 0; i < 300 && !core::isPlaying(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        REQUIRE(core::isPlaying());
        std::this_thread::sleep_for(std::chrono::milliseconds(120));

        const uint64_t playedAtStop = static_cast<uint64_t>(
            std::llround(core::getPositionMs()));
        const auto t0 = std::chrono::steady_clock::now();
        core::stop();
        const double stopCallMs = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - t0).count();
        CHECK(stopCallMs < 80.0);  // stop() 本身绝不阻塞等待淡出
        CHECK_FALSE(core::isPlaying());

        // 停止淡出已提交：resume/pause/seek 全部应为 no-op，不能把增益或暂停标志翻回去
        core::resume();
        core::pause();
        core::seek(50);

        bool cbOk = false;
        {
            std::unique_lock<std::mutex> lk(ctx.mtx);
            cbOk = ctx.cv.wait_for(lk, std::chrono::milliseconds(1200), [&ctx]() { return ctx.cbCount == 1; });
        }
        REQUIRE(cbOk);
        const double elapsedMs = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - t0).count();
        CHECK(elapsedMs >= 230.0);
        CHECK(elapsedMs < 700.0);
        CHECK(ctx.info.result == core::PlayResult::Stopped);
        CHECK(ctx.info.played_ms > static_cast<int64_t>(playedAtStop) + 180);
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        CHECK(ctx.cbCount == 1);
        CHECK_FALSE(core::isPlaying());
    }

    // 2) 播放中先 pause 再 stop()：已处于暂停淡出/静音路径，不叠第二层淡出，立即硬停收尾
    {
        core::FadeConfig fc;
        fc.fadeMs = 300;
        core::setFadeConfig(fc);

        InfoCaptureCtx ctx{};
        REQUIRE(core::playFileAsync(path.c_str(), info_capture_cb, &ctx) == core::PlayResult::Ok);
        for (int i = 0; i < 300 && !core::isPlaying(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        REQUIRE(core::isPlaying());
        core::pause();
        const auto t0 = std::chrono::steady_clock::now();
        core::stop();
        bool cbOk = false;
        {
            std::unique_lock<std::mutex> lk(ctx.mtx);
            cbOk = ctx.cv.wait_for(lk, std::chrono::milliseconds(500), [&ctx]() { return ctx.cbCount == 1; });
        }
        const double elapsedMs = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - t0).count();
        REQUIRE(cbOk);
        CHECK(elapsedMs < 200.0);
        CHECK(ctx.info.result == core::PlayResult::Stopped);
    }

    // 3) stopImmediate() 在播放中始终硬停，即使 fadeMs > 0 也不淡出
    {
        core::FadeConfig fc;
        fc.fadeMs = 1000;
        core::setFadeConfig(fc);

        InfoCaptureCtx ctx{};
        REQUIRE(core::playFileAsync(path.c_str(), info_capture_cb, &ctx) == core::PlayResult::Ok);
        for (int i = 0; i < 300 && !core::isPlaying(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        REQUIRE(core::isPlaying());
        const auto t0 = std::chrono::steady_clock::now();
        core::stopImmediate();
        bool cbOk = false;
        {
            std::unique_lock<std::mutex> lk(ctx.mtx);
            cbOk = ctx.cv.wait_for(lk, std::chrono::milliseconds(500), [&ctx]() { return ctx.cbCount == 1; });
        }
        const double elapsedMs = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - t0).count();
        REQUIRE(cbOk);
        CHECK(elapsedMs < 200.0);
        CHECK(ctx.info.result == core::PlayResult::Stopped);
    }

    // 4) fadeMs=0 时 stop() 完全回退硬停
    {
        core::FadeConfig fc;
        fc.fadeMs = 0;
        core::setFadeConfig(fc);

        InfoCaptureCtx ctx{};
        REQUIRE(core::playFileAsync(path.c_str(), info_capture_cb, &ctx) == core::PlayResult::Ok);
        for (int i = 0; i < 300 && !core::isPlaying(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        REQUIRE(core::isPlaying());
        const auto t0 = std::chrono::steady_clock::now();
        core::stop();
        bool cbOk = false;
        {
            std::unique_lock<std::mutex> lk(ctx.mtx);
            cbOk = ctx.cv.wait_for(lk, std::chrono::milliseconds(500), [&ctx]() { return ctx.cbCount == 1; });
        }
        const double elapsedMs = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - t0).count();
        REQUIRE(cbOk);
        CHECK(elapsedMs < 200.0);
        CHECK(ctx.info.result == core::PlayResult::Stopped);
    }

    core::setFadeConfig(core::FadeConfig{});
    std::filesystem::remove(path);
}
