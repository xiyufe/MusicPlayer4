#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace core::library {

enum class LyricsSource {
    None = 0,        // 无歌词（UI 显示 kNoLyricsPlaceholder）
    Embedded = 1,    // 内嵌歌词
    ExternalLrc = 2  // 同目录同名外部 .lrc
};

struct LrcCue {
    int64_t     time_ms = 0;
    std::string text;
};

struct LyricsResult {
    LyricsSource     source = LyricsSource::None;
    std::string      text;              // UTF-8，换行统一为 '\n'；无歌词时为空串
    std::vector<LrcCue> cues;           // 含 [mm:ss.xx] 标签的行解析出的时间轴（升序）
    std::string      detected_encoding; // 仅外部 .lrc 填写，如 UTF-8 / GB18030 / Shift-JIS / CP1252 / Latin-1
};

inline constexpr const char* kNoLyricsPlaceholder = "暂无歌词";

// 外部 .lrc 字节流编码识别与解码（§2.1 两阶段候选打分）。失败返回 false。
bool decodeLrcBytes(const std::vector<uint8_t>& bytes,
                    std::string& outUtf8,
                    std::string* detectedCharset = nullptr);

// 从 UTF-8 LRC 文本提取 [mm:ss(.xx/.xxx)] 时间轴（两遍扫描应用 [offset:ms]，按 time_ms 稳定升序）。
std::vector<LrcCue> parseLrcCues(const std::string& utf8Lrc);

// 按 §2.1 顺序读取歌词：1 内嵌歌词 → 2 同目录同名 .lrc（仅 externalLrcEnabled=true）→ 3 None。
// 歌词不进数据库。文件本身打不开返回 false 并写 err；只是没有歌词返回 true 且 source=None。
bool readLyrics(const std::string& audioFilePathUtf8,
                bool externalLrcEnabled,
                LyricsResult& out,
                std::string* err = nullptr);

} // namespace core::library
