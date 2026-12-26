#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace core::library {

class LibraryStore;

// 枚举阶段产出的文件条目
struct ScannedFile {
    std::string path;        // UTF-8 绝对路径
    std::string folder;      // UTF-8 绝对目录路径
    std::string name;        // 含扩展名的文件名（UTF-8）
    int64_t     size = 0;    // 文件大小（字节）
    int64_t     mtime_ms = 0; // 修改时间（Unix 毫秒）
};

struct ScanStats {
    int enumerated = 0;    // 枚举到的音频文件数
    int inserted   = 0;    // 新插入的 tracks 行
    int linked     = 0;    // 指纹命中已有 track，只新增/更新 track_files
    int skipped    = 0;    // track_files 已存在且 size/mtime 未变，只置 present=1
    int failed     = 0;    // 读元数据/指纹失败的文件数
    bool cancelled = false; // 因 cancel 回调返回 true 而中断
};

// 进度回调参数：stage 1 = 枚举阶段，2 = 入库阶段
struct ScanProgress {
    int stage = 0;
    int processed = 0;
    int total = 0;
    std::string current_path;
};

// 返回 true 表示请求取消。回调不持有 LibraryStore 锁。
using ScanCancelCallback = std::function<bool()>;
// 阶段开始/结束必发，中间按约 200ms 节流。回调不持有 LibraryStore 锁。
using ScanProgressCallback = std::function<void(const ScanProgress&)>;

// 曲库扫描器：外部唯一入口是 scanLibrary。
// enumerate / ingest 只在 scanner.cpp 内部使用，不作为公开接口暴露。
class LibraryScanner {
public:
    // 完整扫描 library_folders 中 checked=1 的根（排除 checked=0 子树）并入库。
    // 完整跑完（未取消）才结算缺席：把不在本次枚举清单里的 track_files 置 present=0；
    // 中途取消（stats.cancelled=true）时保留已处理文件的入库结果，不结算缺席。
    static ScanStats scanLibrary(LibraryStore& store,
                                 const ScanCancelCallback& cancel = {},
                                 const ScanProgressCallback& progress = {},
                                 std::string* err = nullptr);
};

} // namespace core::library
