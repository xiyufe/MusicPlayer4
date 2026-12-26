#pragma once

#include <string>

namespace core::library {

struct FingerprintResult {
    std::string hash;      // 64 字符小写 hex；失败为空
};

// 计算文件指纹。
//   剥标签（parsed）: SHA-256( payload.length_le8 ‖ first 256 KiB of payload ‖ last 256 KiB of payload )
//   退化（fallback）: SHA-256( fileSize_le8        ‖ first 256 KiB of file    ‖ last 256 KiB of file    )
// 文件打不开或读取失败时 hash 为空。
FingerprintResult computeFingerprint(const std::string& utf8Path);

} // namespace core::library