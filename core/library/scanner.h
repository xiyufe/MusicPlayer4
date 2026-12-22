#pragma once

#include <cstdint>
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
};

// 枚举 root 下所有音频文件（只 stat，不打开文件内容）。
// excludePaths 里的路径子树，每项是归一化后的绝对路径。
std::vector<ScannedFile> enumerateFiles(
    const std::string& utf8Root,
    const std::vector<std::string>& excludePaths = {});

// 扫描整个曲库：读 library_folders 里 checked=1 的根，
// 排除 checked=0 的子树；多 root 重叠时按 path 去重。
// 没有 checked=1 的根时返回空 ScanStats 并打印提示。
ScanStats scanLibrary(LibraryStore& store);



// 把 enumerate 的结果入库。
// 包含：所有 track_files.present 置 0 → 逐个文件处理 → 重算 tracks.has_local_file。
ScanStats ingestFiles(LibraryStore& store, const std::vector<ScannedFile>& files);

// 串联：枚举 + 入库
ScanStats scanDirectory(LibraryStore& store, const std::string& utf8Root);

} // namespace core::library