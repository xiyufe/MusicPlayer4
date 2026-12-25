#pragma once
// 内部淡入淡出/顺序式交叉淡变数学与配置截断辅助（不进公开 core.h 函数定义；纯函数、无分配，可安全用于实时音频回调）

#include "core.h"

#include <cmath>
#include <cstdint>
#include <cstring>

namespace core_detail {

inline constexpr uint32_t kMaxFadeMs = 5000;
inline constexpr uint32_t kMinCrossfadeMs = 100;
inline constexpr uint32_t kMaxCrossfadeMs = 10000;

// 越界截断：fadeMs 范围 [0, 5000]（0 = 关闭淡出/淡入回退硬切）；未知曲线枚举归 Smooth
inline core::FadeConfig clamp_fade_config(const core::FadeConfig& cfg) noexcept {
    core::FadeConfig out = cfg;
    if (out.fadeMs > kMaxFadeMs) out.fadeMs = kMaxFadeMs;
    if (out.curve != core::FadeCurve::Smooth && out.curve != core::FadeCurve::Linear) {
        out.curve = core::FadeCurve::Smooth;
    }
    return out;
}

// 越界截断：durationMs 范围 [100, 10000] ms
inline core::CrossfadeConfig clamp_crossfade_config(const core::CrossfadeConfig& cfg) noexcept {
    core::CrossfadeConfig out = cfg;
    if (out.durationMs < kMinCrossfadeMs) out.durationMs = kMinCrossfadeMs;
    if (out.durationMs > kMaxCrossfadeMs) out.durationMs = kMaxCrossfadeMs;
    return out;
}

// 曲线映射：u 先夹到 [0, 1]（NaN 归 0）；Linear 返回 u，Smooth 返回 t*t*(3-2t)，纯乘加不算三角函数
inline float fade_curve_value(float u, core::FadeCurve curve) noexcept {
    if (!(u > 0.0f)) u = 0.0f;
    if (u > 1.0f) u = 1.0f;
    if (curve == core::FadeCurve::Linear) return u;
    const double d = static_cast<double>(u);
    return static_cast<float>(d * d * (3.0 - 2.0 * d));
}

// 计算某帧位置处的精确包络增益：首帧精确为 startGain、末帧精确为 targetGain，中间按曲线插值
inline float fade_gain_at(float startGain, float targetGain, uint64_t doneFrames,
                          uint64_t totalFrames, core::FadeCurve curve) noexcept {
    if (totalFrames == 0 || doneFrames >= totalFrames) return targetGain;
    if (doneFrames == 0) return startGain;
    const double u = static_cast<double>(doneFrames) / static_cast<double>(totalFrames);
    const double t = (curve == core::FadeCurve::Linear)
        ? u
        : (u * u * (3.0 - 2.0 * u));
    const double g = static_cast<double>(startGain)
        + (static_cast<double>(targetGain) - static_cast<double>(startGain)) * t;
    return static_cast<float>(g);
}

// 按比例折算过渡时长（单位帧）：时长 = 完整时长(durationMs) * 增益距离 |target - from|。
// 对 S 曲线求导可知其峰值斜率 |dG/dt| 最大值只与 1/T 有关、与 ΔG 无关，因此按比例折算后
// 中途反悔回升或半途再次淡出都不会产生比完整淡出更陡的斜率。totalFrames 为 0 时直接到位。
inline uint64_t fade_duration_frames(uint32_t durationMs, float fromGain, float targetGain,
                                     uint32_t sampleRate) noexcept {
    if (durationMs == 0 || sampleRate == 0) return 0;
    float dist = std::fabs(targetGain - fromGain);
    if (!(dist > 0.0f)) return 0;
    if (dist > 1.0f) dist = 1.0f;
    const double baseFrames = static_cast<double>(durationMs)
        * static_cast<double>(sampleRate) / 1000.0;
    return static_cast<uint64_t>(baseFrames * static_cast<double>(dist) + 0.5);
}

// 过渡命令字（单原子 uint64_t 一次装载，绝不撕裂、无需锁或 seqlock）：
// bits[0..31] targetGain float 位模式；bits[32..45] durationMs（14 位，覆盖 0..16383，兼容未来 crossfade 10000ms）；
// bit[46] curve（0=Smooth, 1=Linear）；bit[47] immediate（true 时本块首帧直接到位、不做斜坡，保证 fadeMs=0 位级硬切）。
// 重复发布完全相同的目标/时长/曲线是幂等的，回调比较命令字是否变化即可识别新命令。
struct FadeCommand {
    float targetGain = 1.0f;
    uint32_t durationMs = 0;
    core::FadeCurve curve = core::FadeCurve::Smooth;
    bool immediate = false;
};

inline uint64_t pack_fade_command(float targetGain, uint32_t durationMs,
                                  core::FadeCurve curve, bool immediate) noexcept {
    uint32_t gainBits = 0;
    std::memcpy(&gainBits, &targetGain, sizeof(uint32_t));
    uint64_t word = static_cast<uint64_t>(gainBits);
    word |= static_cast<uint64_t>(durationMs & 0x3FFFu) << 32;
    if (curve == core::FadeCurve::Linear) word |= (1ULL << 46);
    if (immediate) word |= (1ULL << 47);
    return word;
}

inline FadeCommand decode_fade_command(uint64_t word) noexcept {
    FadeCommand cmd;
    const uint32_t gainBits = static_cast<uint32_t>(word & 0xFFFFFFFFu);
    std::memcpy(&cmd.targetGain, &gainBits, sizeof(float));
    if (!(cmd.targetGain >= 0.0f)) cmd.targetGain = 0.0f;
    if (cmd.targetGain > 1.0f) cmd.targetGain = 1.0f;
    cmd.durationMs = static_cast<uint32_t>((word >> 32) & 0x3FFFu);
    cmd.curve = ((word >> 46) & 1ULL) ? core::FadeCurve::Linear : core::FadeCurve::Smooth;
    cmd.immediate = ((word >> 47) & 1ULL) != 0;
    return cmd;
}

}  // namespace core_detail
