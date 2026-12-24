#pragma once

#include <cstdint>

namespace core::library {

// 查汉字的拼音（小写、无声调）。找不到返回 nullptr。
// 表覆盖 CJK 基本区（U+4E00–U+9FFF）+ 扩展 A（U+3400–U+4DBF）。
// 多音字返回常用读音（pinyin-data 的第一个读音）。
const char* lookupHanziPinyin(uint32_t codepoint);

} // namespace core::library