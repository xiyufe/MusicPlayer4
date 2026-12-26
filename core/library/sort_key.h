#pragma once

#include <string>

namespace core::library {

// 生成排序键：首字符分类前缀 + 小写化（数字/英文段）或原样（中文/其他段）。
//
// 前缀规则：
//   "0"  ASCII 数字开头
//   "1"  ASCII 英文字母开头
//   "2"  汉字开头（CJK Unified Ideographs / 扩展 A / 兼容汉字）
//   "3"  其他（符号、emoji、非 ASCII 拉丁等；空字符串也归此）
//
// 用于 artists.sort_name / albums.sort_name / tracks.title_sort / artist_sort / album_sort。
// 保证 SQLite 默认 BINARY 排序下：数字 → 英文 → 汉字 → 其他。
std::string makeSortKey(const std::string& utf8Text);

// 归一化名称用于去重：ASCII 小写 + 去首尾空白 + 折叠内部连续空白为单个空格。
// 用于 genres.normalized_name。
std::string normalizeName(const std::string& utf8Text);

// 统计聚合键（原样拼接，不转小写）：
//   artist 与 title 均非空时：artist + '\x1f' + title（换编码版本仍聚合到一起）；
//   缺任意一个时："未知\x1f" + fingerprint（未知作品按文件指纹独立聚合，不互相合并、也不进次数排行）。
// 用于 tracks.work_key / track_ratings.work_key / play_history.work_key / play_stats.stats_key。
std::string makeWorkKey(const std::string& artist, const std::string& title,
                        const std::string& fingerprint = std::string());
std::string makeUnknownWorkKey(const std::string& fingerprint);

} // namespace core::library