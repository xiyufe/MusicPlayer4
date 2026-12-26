#pragma once

#include <optional>
#include <string>
#include <vector>

namespace core::library {

// 曲目标签编辑字段：只修改其中 std::optional 有值的字段，未填写的保持源文件原标签不动。
// 清空规则：
//   title / album / album_artist 传空字符串 → 删除对应标签（读取时按规则走文件名/未知兜底）；
//   artists / featured_artists / composers / remixers / genres 传空 vector → 清空对应标签；
//   year / track_no / disc_no 传 <= 0 → 清空对应标签，传正数 → 写入新值。
// artists 为主演唱艺术家（role='main'），featured_artists 为客串演唱（role='featured'）。
// 若只传 artists 或 featured_artists 其中一个，另一侧保留文件当前标签里的值。
struct TagEditFields {
    std::optional<std::string> title;
    std::optional<std::vector<std::string>> artists;
    std::optional<std::vector<std::string>> featured_artists;
    std::optional<std::vector<std::string>> composers;
    std::optional<std::vector<std::string>> remixers;
    std::optional<std::string> album;
    std::optional<std::string> album_artist;
    std::optional<std::vector<std::string>> genres;
    std::optional<int> year;
    std::optional<int> track_no;
    std::optional<int> disc_no;
};

} // namespace core::library
