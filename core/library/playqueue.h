#pragma once

#include <cstdint>
#include <string>

namespace core::library {

struct PlayQueueItem {
    int64_t     id = 0;
    std::string uid;
    int64_t     order_key = 0;
    int64_t     track_id = -1;      // -1 = NULL
    std::string origin;             // "user" | "play_next" | "context" | "shuffle"
    int64_t     added_at = 0;

    // 展开自 tracks（track_id >= 0 时有效）
    std::string title;
    std::string artist_name;
    std::string album_title;
    int64_t     duration_ms = 0;
    int         has_local_file = 0;
    std::string file_path;

    std::string file_name;   // 入队时写入的文件名快照（track_id 为 -1/NULL 时兜底显示）
};

struct PlayQueueCurrent {
    std::string uid;         // 空字符串 = 没有 current
    int64_t     position_ms = 0;
};

} // namespace core::library