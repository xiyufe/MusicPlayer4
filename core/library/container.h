#pragma once

#include <cstdint>
#include <functional>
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
//  - 成功解析格式并定位到纯音频载荷（MP3/MP2/AAC/APE/WV、FLAC、MP4/M4A、OGG/Opus/SPX、WAV、AIFF/AIFC） -> parsed = true
//  - 无法解析 / 未知格式 -> parsed = false，退化为整文件
// 不抛异常；文件打不开返回 {0, 0, false}。
AudioPayload locateAudioPayload(const std::string& utf8Path, int64_t fileSize);

// 流式读取 OGG Vorbis / Opus 的音频 packet 重组字节流（跳过页头与头部 3/2 个 packet），
// 不在内存中累积整曲音频数据。每段音频字节调用一次 consume（consume 返回 false 可提前中止）。
// 返回 true：文件是可识别的 OGG Vorbis/Opus、音频字节非空，且回调全部消费完成（outTotalBytes > 0）。
// 返回 false：非 OGG Vorbis/Opus、音频为空、打开/读取失败或回调主动中止（调用方可退回整文件或 locateAudioPayload）。
bool forEachOggAudioChunk(const std::string& utf8Path,
                          int64_t fileSize,
                          const std::function<bool(const uint8_t* data, size_t len)>& consume,
                          int64_t& outTotalBytes);

} // namespace core::library