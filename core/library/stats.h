#pragma once

#include <cstdint>
#include <string>

namespace core::library {

struct PlayHistoryRow {
    std::string uid;
    std::string work_key;
    int64_t     played_at = 0;
    int64_t     played_ms = 0;
    std::string title_snapshot;
    std::string artist_snapshot;
    std::string device_id;
    int         counted = 0;
};

struct PlayStatsRow {
    std::string stats_key;
    int64_t     play_count = 0;
    int64_t     total_played_ms = 0;
};

struct PlayStatsSummary {
    int64_t total_plays = 0;
    int64_t total_played_ms = 0;
    int64_t total_tracks = 0;
};

struct PlayDayStat {
    std::string day;              // "YYYY-MM-DD" 本地日期
    int64_t     plays = 0;        // 当天播放记录条数（含 counted=0）
    int64_t     total_played_ms = 0;
};

// 把 Unix ms 转为本地日期 "YYYY-MM-DD"（使用系统时区与 DST 规则）；失败返回空串。
std::string localDayOf(int64_t ms);

// 把 "YYYY-MM-DD" 解析为本地时区当天 [00:00, 次日 00:00) 的 Unix ms 区间（跨 DST 用本地日历日推算，非固定 +86400000）。
// day 格式非法返回 false。
bool localDayRangeMs(const std::string& day, int64_t& from_ms, int64_t& to_ms);

} // namespace core::library