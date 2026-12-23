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
    int         identified = 1;
    int64_t     play_count = 0;
    int64_t     total_played_ms = 0;
};

struct PlayStatsSummary {
    int64_t total_plays = 0;
    int64_t total_played_ms = 0;
    int64_t total_tracks = 0;
};

} // namespace core::library