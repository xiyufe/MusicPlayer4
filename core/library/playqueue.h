#pragma once

#include <cstdint>
#include <string>

namespace core::library {

struct PlayQueueItem {
    int64_t     id = 0;
    std::string uid;
    int64_t     order_key = 0;
    int64_t     track_id = -1;      // -1 = NULL（曲库无此曲，退到 sources 兜底）
    std::string origin;             // "user" | "play_next" | "context" | "shuffle"
    int64_t     added_at = 0;

    // 展开自 tracks（track_id >= 0 时有效）
    std::string title;
    std::string artist_name;
    std::string album_title;
    int64_t     duration_ms = 0;
    int         has_local_file = 0;
    // 若 track_id == -1 但存在 sources 行，则 source_path 非空
    std::string source_path;
};

struct PlayQueueCurrent {
    std::string uid;         // 空字符串 = 没有 current
    int64_t     position_ms = 0;
};

} // namespace core::library