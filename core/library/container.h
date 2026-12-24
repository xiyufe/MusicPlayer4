#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace core::library {

// 音频区间的定位结果。
//   buffer 非空       -> 使用 buffer 的字节流（OGG 这类需要重组的格式）
//   buffer 空 + parsed -> 使用 [offset, offset+length) 的文件区间（MP3/FLAC/MP4）
//   parsed == false   -> 退化：offset=0, length=fileSize（整文件头尾）
struct AudioPayload {
    int64_t offset = 0;
    int64_t length = 0;
    bool    parsed = false;
    std::vector<uint8_t> buffer;
};

// 定位音频区间的起止位置。不修改任何内容，只读文件的头部和尾部。
//  - 成功解析格式头部标签 -> parsed = true
//  - 无法解析 / 未知格式 -> parsed = false，退化为整文件
// 不抛异常；文件打不开返回 {0, 0, false}。
AudioPayload locateAudioPayload(const std::string& utf8Path, int64_t fileSize);

} // namespace core::library