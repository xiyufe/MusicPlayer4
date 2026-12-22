#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace core::library {

// 从音频文件读出的元数据。
// 空标签字段按兜底规则填充（title=文件名去扩展名, artist="未知艺术家", album="未知专辑"）。
// 所有文本字段保证是 UTF-8。
struct TrackMetadata {
    std::string title;
    std::vector<std::string> artists;
    std::string album;
    std::string album_artist;
    std::vector<std::string> genres;           // 原始流派字符串（可能含分隔符，拆分在 scanner 做）

    int    track_no    = 0;
    int    disc_no     = 0;
    int    year        = 0;

    int64_t duration_ms = 0;
    std::string codec;           // "mp3" | "flac" | "aac" | ...；无法识别时为空
    int    sample_rate = 0;
    int    channels    = 0;
    int    bitrate     = 0;      // bps
};

// 读元数据到 out。
// 成功返回 true；文件打不开 / 解析失败返回 false（错误打印到 stderr）。
// 空的标签字段会被兜底填充（见 TrackMetadata 注释）。
bool readMetadata(const std::string& utf8Path, TrackMetadata& out);

} // namespace core::library