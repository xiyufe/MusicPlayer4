#pragma once
// 播放队列（play_queue）与播放列表条目（playlist_items）共用的稀疏 order_key 计算工具。
// 纯内存计算、不依赖 SQLite，由调用方在同一事务内落盘（队列只改 order_key，列表同步改 updated_at/updated_by）。

#include <cstddef>
#include <cstdint>
#include <limits>
#include <vector>

namespace core::library {

constexpr int64_t kOrderKeyStep = 65536;

struct OrderKeyPlan {
    bool need_rebalance = false;
    int64_t single_key = 0;          // need_rebalance=false 时：新插入行/被移动行要写入的 order_key
    std::vector<int64_t> all_keys;   // need_rebalance=true 时：最终顺序下全部行的新 order_key（长度 = 其它行数 + 1，步长 65536）
};

namespace detail_order {

inline OrderKeyPlan makePlan(const std::vector<int64_t>& others_keys, size_t pos) {
    if (pos > others_keys.size()) pos = others_keys.size();
    const size_t n = others_keys.size();
    OrderKeyPlan plan;

    const bool has_prev = pos > 0;
    const bool has_next = pos < n;
    const int64_t prev = has_prev ? others_keys[pos - 1] : 0;
    const int64_t next = has_next ? others_keys[pos] : 0;

    if (has_prev && has_next) {
        // 间隙 < 2 时前后已无整数可插，触发整表重排（与文档 §1.5:288 一致）
        if (next - prev >= 2) {
            plan.single_key = prev + (next - prev) / 2;
            return plan;
        }
    } else if (has_prev) {
        if (prev <= std::numeric_limits<int64_t>::max() - kOrderKeyStep) {
            plan.single_key = prev + kOrderKeyStep;
            return plan;
        }
    } else if (has_next) {
        if (next >= std::numeric_limits<int64_t>::min() + kOrderKeyStep) {
            plan.single_key = next - kOrderKeyStep;
            return plan;
        }
    } else {
        plan.single_key = kOrderKeyStep;
        return plan;
    }

    plan.need_rebalance = true;
    plan.all_keys.resize(n + 1);
    for (size_t i = 0; i < n + 1; ++i) {
        plan.all_keys[i] = static_cast<int64_t>(i + 1) * kOrderKeyStep;
    }
    return plan;
}

} // namespace detail_order

// 在 existing_keys_asc（已按升序排列的现有 order_key）的第 index 个位置插入一个新键（index 会夹取到 [0, size]）。
inline OrderKeyPlan planInsertOrderKey(const std::vector<int64_t>& existing_keys_asc, size_t index) {
    return detail_order::makePlan(existing_keys_asc, index);
}

// 把某一行移动到 others_keys_in_final_order（已剔除被移动行、按移动后顺序排列的其余行 order_key）的 new_index 位置。
inline OrderKeyPlan planMoveOrderKey(const std::vector<int64_t>& others_keys_in_final_order,
                                    size_t new_index) {
    return detail_order::makePlan(others_keys_in_final_order, new_index);
}

} // namespace core::library
