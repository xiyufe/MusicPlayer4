#pragma once
// 内部音频热路径数学辅助（不进公开 core.h；纯内联/无分配，可安全用于实时音频回调）

#include <cstddef>
#include <cmath>

namespace core_detail {

inline constexpr float kMinVolumeDb = -60.0f;
inline constexpr float kMaxVolumeDb = 0.0f;

// 音量 dB 夹取：范围 [-60, 0] dB；NaN/负无穷/低于下限归 -60 dB，正无穷/高于上限归 0 dB
inline float clamp_volume_db(float db) noexcept {
    if (!(db >= kMinVolumeDb)) return kMinVolumeDb;
    if (db > kMaxVolumeDb) return kMaxVolumeDb;
    return db;
}

// dB 转线性增益：-60 dB（含被截断到下限的 NaN/-inf）直接静音归精确 0.0f；其余按 10^(dB/20)，0 dB 精确为 1.0f（位级直通）
inline float volume_db_to_gain(float db) noexcept {
    const float c = clamp_volume_db(db);
    if (c <= kMinVolumeDb) return 0.0f;
    return std::pow(10.0f, c / 20.0f);
}

// 音量夹取：范围 [0, 1]，负值/NaN/负无穷归 0，正无穷/>1 归 1
inline float clamp_gain(float g) noexcept {
    if (!(g > 0.0f)) return 0.0f;
    if (g > 1.0f) return 1.0f;
    return g;
}

// 对交错的 F32 采样做块内线性增益斜坡：最后一帧精确落在 to，避免块边界增益台阶产生爆音。
// unity（from == to == 1.0）直接跳过乘法以保持采样位级不变；无分配、无锁、无分支内除法。
inline void apply_gain_ramp_f32(float* samples, std::size_t frames, int channels,
                                float from, float to) noexcept {
    if (samples == nullptr || frames == 0 || channels <= 0) return;
    from = clamp_gain(from);
    to = clamp_gain(to);

    if (from == to) {
        if (to == 1.0f) return;  // 常见情况：音量 1.0 位级不变
        for (std::size_t i = 0, n = frames * static_cast<std::size_t>(channels); i < n; ++i) {
            samples[i] *= to;
        }
        return;
    }

    const float invFrames = 1.0f / static_cast<float>(frames);
    const float step = (to - from) * invFrames;
    float g = from;
    for (std::size_t f = 0; f < frames; ++f) {
        // 最后一帧强制写死为 to，消除多步浮点累加误差（B 的 gain.cpp 同款落点保证）
        g = (f + 1 == frames) ? to : (from + step * static_cast<float>(f + 1));
        for (int c = 0; c < channels; ++c) {
            samples[c] *= g;
        }
        samples += channels;
    }
}

}  // namespace core_detail
