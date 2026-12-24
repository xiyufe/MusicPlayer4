#pragma once

#include <cstdint>
#include <string>

namespace core::library {

struct PlaylistInfo {
    int64_t     id = 0;
    std::string uid;
    std::string name;
    std::string description;
    std::string kind;            // "manual" | "smart"
    int         item_count = 0;  // 未删除的条目数
    int64_t     created_at = 0;
    int64_t     updated_at = 0;
};

struct PlaylistItemRow {
    int64_t     id = 0;
    std::string uid;
    int64_t     order_key = 0;
    int64_t     track_id = -1;   // -1 = NULL（缺失，退到 ref_* 显示）
    std::string ref_fingerprint;
    std::string ref_file_name;
    int64_t     added_at = 0;

    // 展开自 tracks（track_id >= 0 时有效）
    std::string title;
    std::string artist_name;
    std::string album_title;
    int64_t     duration_ms = 0;
    int         has_local_file = 0;
};

struct ReconcileStats {
    int scanned = 0;      // 检查了多少条待解析条目（track_id IS NULL 且 ref_fingerprint 非空）
    int resolved = 0;     // 成功填回 track_id
    int unresolved = 0;   // 没查到对应 track（track_id 保持 NULL）
};

} // namespace core::library