#pragma once
// 内部自写 RBJ biquad 均衡器辅助（不进公开 core.h；系数计算/截断/分配在控制线程完成，process 无分配无锁可进音频回调）

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

#include "core.h"

namespace core_detail {

inline constexpr double   kEqMinFreqHz        = 20.0;
inline constexpr double   kEqMaxFreqHz        = 20000.0;
inline constexpr double   kEqDefaultFreqHz    = 1000.0;
inline constexpr float    kEqMinGainDb        = -12.0f;
inline constexpr float    kEqMaxGainDb        = 12.0f;
inline constexpr double   kEqMinQ             = 0.3;
inline constexpr double   kEqMaxQ             = 10.0;
inline constexpr double   kEqDefaultQ         = 1.0;
inline constexpr float    kEqMinPreampDb      = -24.0f;
inline constexpr float    kEqMaxPreampDb      = 0.0f;
inline constexpr uint32_t kEqMaxCrossfadeMs   = 500;
inline constexpr std::size_t kEqMaxBands      = 64;
inline constexpr double   kPi                 = 3.14159265358979323846264338327950288;

// 单个频段参数截断：越界收回到范围边界；NaN/inf（!isfinite）归默认值。LowPass/HighPass 保留截断后的 gainDb 但计算时不使用。
inline void clamp_eq_band(core::EqBand& b) noexcept {
    switch (b.type) {
        case core::EqBandType::Peaking:
        case core::EqBandType::LowShelf:
        case core::EqBandType::HighShelf:
        case core::EqBandType::LowPass:
        case core::EqBandType::HighPass:
            break;
        default:
            b.type = core::EqBandType::Peaking;
            break;
    }
    if (!std::isfinite(b.freqHz)) b.freqHz = kEqDefaultFreqHz;
    if (b.freqHz < kEqMinFreqHz) b.freqHz = kEqMinFreqHz;
    if (b.freqHz > kEqMaxFreqHz) b.freqHz = kEqMaxFreqHz;

    if (!std::isfinite(b.gainDb)) b.gainDb = 0.0f;
    if (b.gainDb < kEqMinGainDb) b.gainDb = kEqMinGainDb;
    if (b.gainDb > kEqMaxGainDb) b.gainDb = kEqMaxGainDb;

    if (!std::isfinite(b.q)) b.q = kEqDefaultQ;
    if (b.q < kEqMinQ) b.q = kEqMinQ;
    if (b.q > kEqMaxQ) b.q = kEqMaxQ;
}

// 整份配置截断（控制线程调用，会拷贝 vector）：preampDb [-24,0]、crossfadeMs [0,500]、bands 最多 64 段。
inline core::EqConfig clamp_eq_config(const core::EqConfig& cfg) {
    core::EqConfig out = cfg;
    if (!std::isfinite(out.preampDb)) out.preampDb = 0.0f;
    if (out.preampDb < kEqMinPreampDb) out.preampDb = kEqMinPreampDb;
    if (out.preampDb > kEqMaxPreampDb) out.preampDb = kEqMaxPreampDb;
    if (out.crossfadeMs > kEqMaxCrossfadeMs) out.crossfadeMs = kEqMaxCrossfadeMs;
    if (out.bands.size() > kEqMaxBands) out.bands.resize(kEqMaxBands);
    for (auto& b : out.bands) clamp_eq_band(b);
    return out;
}

// 归一化 biquad 系数（H(z) = (b0 + b1 z^-1 + b2 z^-2) / (1 + a1 z^-1 + a2 z^-2)，故 a0 恒为 1）
struct EqBiquadCoeffs {
    double b0 = 1.0;
    double b1 = 0.0;
    double b2 = 0.0;
    double a1 = 0.0;
    double a2 = 0.0;
};

// RBJ Audio EQ Cookbook 系数计算；输入应先经 clamp_eq_band 截断。采样率 <=0 时回退 48000，频率另按 0.45*sampleRate 做 Nyquist 保护。
inline EqBiquadCoeffs compute_eq_biquad(const core::EqBand& band, uint32_t sampleRate) noexcept {
    const double sr = sampleRate > 0 ? static_cast<double>(sampleRate) : 48000.0;
    double f = band.freqHz;
    const double nyquistCap = 0.45 * sr;
    if (f > nyquistCap) f = nyquistCap;
    if (f < 1.0) f = 1.0;

    const double w0 = 2.0 * kPi * f / sr;
    const double cosw0 = std::cos(w0);
    const double sinw0 = std::sin(w0);
    const double q = band.q;
    const double alpha = sinw0 / (2.0 * q);

    double b0 = 1.0, b1 = 0.0, b2 = 0.0, a0 = 1.0, a1 = 0.0, a2 = 0.0;
    switch (band.type) {
        case core::EqBandType::Peaking: {
            const double A = std::pow(10.0, static_cast<double>(band.gainDb) / 40.0);
            b0 = 1.0 + alpha * A;
            b1 = -2.0 * cosw0;
            b2 = 1.0 - alpha * A;
            a0 = 1.0 + alpha / A;
            a1 = -2.0 * cosw0;
            a2 = 1.0 - alpha / A;
            break;
        }
        case core::EqBandType::LowShelf: {
            const double A = std::pow(10.0, static_cast<double>(band.gainDb) / 40.0);
            const double twoSqrtAAlpha = 2.0 * std::sqrt(A) * alpha;
            b0 = A * ((A + 1.0) - (A - 1.0) * cosw0 + twoSqrtAAlpha);
            b1 = 2.0 * A * ((A - 1.0) - (A + 1.0) * cosw0);
            b2 = A * ((A + 1.0) - (A - 1.0) * cosw0 - twoSqrtAAlpha);
            a0 = (A + 1.0) + (A - 1.0) * cosw0 + twoSqrtAAlpha;
            a1 = -2.0 * ((A - 1.0) + (A + 1.0) * cosw0);
            a2 = (A + 1.0) + (A - 1.0) * cosw0 - twoSqrtAAlpha;
            break;
        }
        case core::EqBandType::HighShelf: {
            const double A = std::pow(10.0, static_cast<double>(band.gainDb) / 40.0);
            const double twoSqrtAAlpha = 2.0 * std::sqrt(A) * alpha;
            b0 = A * ((A + 1.0) + (A - 1.0) * cosw0 + twoSqrtAAlpha);
            b1 = -2.0 * A * ((A - 1.0) + (A + 1.0) * cosw0);
            b2 = A * ((A + 1.0) + (A - 1.0) * cosw0 - twoSqrtAAlpha);
            a0 = (A + 1.0) - (A - 1.0) * cosw0 + twoSqrtAAlpha;
            a1 = 2.0 * ((A - 1.0) - (A + 1.0) * cosw0);
            a2 = (A + 1.0) - (A - 1.0) * cosw0 - twoSqrtAAlpha;
            break;
        }
        case core::EqBandType::LowPass:
            b0 = (1.0 - cosw0) * 0.5;
            b1 = 1.0 - cosw0;
            b2 = (1.0 - cosw0) * 0.5;
            a0 = 1.0 + alpha;
            a1 = -2.0 * cosw0;
            a2 = 1.0 - alpha;
            break;
        case core::EqBandType::HighPass:
            b0 = (1.0 + cosw0) * 0.5;
            b1 = -(1.0 + cosw0);
            b2 = (1.0 + cosw0) * 0.5;
            a0 = 1.0 + alpha;
            a1 = -2.0 * cosw0;
            a2 = 1.0 - alpha;
            break;
    }

    EqBiquadCoeffs out;
    if (!(a0 > 1e-12)) {
        // 数值保护：正常范围内不会触发，异常时退化为直通
        return out;
    }
    out.b0 = b0 / a0;
    out.b1 = b1 / a0;
    out.b2 = b2 / a0;
    out.a1 = a1 / a0;
    out.a2 = a2 / a0;
    return out;
}

// 一组完整的串联 EQ（或旁路）滤波器组：系数不可变共享，延迟状态 z1/z2 归当前持有者使用。
// 发布给音频回调后，z1/z2 只允许在音频回调线程（或 seek 清空分支）被 process/resetStates 修改。
struct EqFilterBank {
    int channels = 2;
    bool bypass = true;           // true = 完全直通（忽略 preampGain 与 coeffs），保证位级不变
    double preampGain = 1.0;      // 前置线性增益（preampDb 换算而来）
    uint32_t crossfadeMs = 15;    // 切到本滤波器组时使用的交叉淡化毫秒数
    std::vector<EqBiquadCoeffs> coeffs;  // size = 实际串联段数
    std::vector<double> z1;              // size = coeffs.size() * channels，Direct Form II Transposed 状态
    std::vector<double> z2;

    void resetStates() noexcept {
        std::fill(z1.begin(), z1.end(), 0.0);
        std::fill(z2.begin(), z2.end(), 0.0);
    }

    // 原地对交错 F32 样本做 preamp + 各段 biquad 串联；无分配、无锁。旁路时原样不动（位级一致）。
    void process(float* samples, std::size_t frames) noexcept {
        if (bypass || samples == nullptr || frames == 0 || channels <= 0 || coeffs.empty()) return;
        const std::size_t chCount = static_cast<std::size_t>(channels);
        if (preampGain != 1.0) {
            const double pg = preampGain;
            const std::size_t total = frames * chCount;
            for (std::size_t i = 0; i < total; ++i) {
                samples[i] = static_cast<float>(static_cast<double>(samples[i]) * pg);
            }
        }
        for (std::size_t b = 0; b < coeffs.size(); ++b) {
            const EqBiquadCoeffs& c = coeffs[b];
            const std::size_t base = b * chCount;
            for (std::size_t ch = 0; ch < chCount; ++ch) {
                double s1 = z1[base + ch];
                double s2 = z2[base + ch];
                std::size_t idx = ch;
                for (std::size_t f = 0; f < frames; ++f, idx += chCount) {
                    const double x = static_cast<double>(samples[idx]);
                    const double y = c.b0 * x + s1;
                    const double next1 = c.b1 * x - c.a1 * y + s2;
                    const double next2 = c.b2 * x - c.a2 * y;
                    s1 = next1;
                    s2 = next2;
                    samples[idx] = static_cast<float>(y);
                }
                z1[base + ch] = s1;
                z2[base + ch] = s2;
            }
        }
    }
};

// 由已截断配置构建滤波器组（分配内存与算系数都在调用方线程完成，绝不进音频回调调用）。
inline std::shared_ptr<EqFilterBank> make_eq_filter_bank(const core::EqConfig& clampedCfg,
                                                         uint32_t sampleRate,
                                                         int channels) {
    auto bank = std::make_shared<EqFilterBank>();
    bank->channels = channels > 0 ? channels : 2;
    bank->crossfadeMs = clampedCfg.crossfadeMs;
    bank->bypass = (!clampedCfg.enabled || clampedCfg.bands.empty());
    bank->preampGain = bank->bypass ? 1.0 : std::pow(10.0, static_cast<double>(clampedCfg.preampDb) / 20.0);
    if (!bank->bypass) {
        bank->coeffs.reserve(clampedCfg.bands.size());
        for (const auto& b : clampedCfg.bands) {
            bank->coeffs.push_back(compute_eq_biquad(b, sampleRate));
        }
        const std::size_t stateCount = bank->coeffs.size() * static_cast<std::size_t>(bank->channels);
        bank->z1.assign(stateCount, 0.0);
        bank->z2.assign(stateCount, 0.0);
    }
    return bank;
}

// 交叉淡化块内混音：newOut 已是新滤波器组处理结果，oldOut 是同一输入经旧滤波器组处理的结果。
// 第 f 帧权重 t = min(1, (fadeDoneFrames + f + 1) / fadeTotalFrames)，最后一帧（含已超出总帧数）t 精确为 1.0f，
// 此时 newOut 原样保留，保证淡化结束后逐位等于新滤波器组输出。fadeTotalFrames == 0 表示直接切换，无需混音。
inline void mix_eq_crossfade(float* newOut, const float* oldOut, std::size_t frames, int channels,
                             uint64_t fadeTotalFrames, uint64_t fadeDoneFrames) noexcept {
    if (newOut == nullptr || oldOut == nullptr || frames == 0 || channels <= 0 || fadeTotalFrames == 0) return;
    for (std::size_t f = 0; f < frames; ++f) {
        const uint64_t done = fadeDoneFrames + f + 1;
        const float t = (done >= fadeTotalFrames)
                            ? 1.0f
                            : static_cast<float>(done) / static_cast<float>(fadeTotalFrames);
        const std::size_t row = f * static_cast<std::size_t>(channels);
        for (int c = 0; c < channels; ++c) {
            const std::size_t i = row + static_cast<std::size_t>(c);
            // t == 1.0f 时不写回，保留新滤波器组输出的精确位模式
            if (t != 1.0f) {
                newOut[i] = oldOut[i] + (newOut[i] - oldOut[i]) * t;
            }
        }
    }
}

}  // namespace core_detail
