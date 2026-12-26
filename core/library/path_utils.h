#pragma once

#include <filesystem>
#include <string>

namespace core::library {

// UTF-8 std::string -> std::filesystem::path（不做路径归一化）
std::filesystem::path pathFromUtf8(const std::string& utf8);

// std::filesystem::path -> UTF-8 std::string
std::string pathToUtf8(const std::filesystem::path& p);

// 轻量词法归一化：折叠 '.' / '..'、分隔符统一为 '/'、Windows 盘符大写、
// 去末尾 '/'（根目录 "/" 或 "C:/" 除外）。不访问文件系统，
// 用于已规范化根目录下的枚举子路径。
std::string normalizePathLexical(const std::string& utf8);

// 曲库路径统一归一化入口（library_folders.path、track_files.file_path / folder_path）：
// 绝对化 + weakly_canonical（已存在路径解析真实路径，纯 std::filesystem，无 Win32 API）
// + normalizePathLexical。幂等；空字符串返回空字符串。
std::string normalizePath(const std::string& utf8);

// path 是否等于 dir 或位于 dir 子树内（两者需已归一化；Windows 下忽略 ASCII 大小写）。
bool isPathInside(const std::string& path, const std::string& dir);

// 从归一化后的绝对 file_path 拆出 folder_path（盘符根 "C:/" 保留斜杠）与 file_name，
// 保证 track_files 的 file_path ↔ folder_path / file_name 冗余一致。
void splitNormalizedPath(const std::string& norm_file,
                         std::string& out_folder,
                         std::string& out_name);

} // namespace core::library

// SQLite 路径比较使用的 COLLATE 名（Windows NOCASE 兜底大小写差异，其他平台 BINARY）
#ifdef _WIN32
#define CORE_LIBRARY_PATH_COLLATE "NOCASE"
#else
#define CORE_LIBRARY_PATH_COLLATE "BINARY"
#endif
