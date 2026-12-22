#pragma once

#include <string>

namespace core::library {

// 计算简化版文件指纹：
//   SHA-256( file_size_LE_8bytes ‖ first 256 KiB of file ‖ last 256 KiB of file )
//
// 返回 64 字符小写 hex 字符串；失败返回空字符串（错误打印到 stderr）。
//
// 注意：这是第一版的简化指纹，未剥除标签区。同一音频换标签会得到不同指纹。
// 后续升级到"剥标签"版时，配合 tracks.fingerprint_version 分批重算。
std::string computeFingerprint(const std::string& utf8Path);

} // namespace core::library