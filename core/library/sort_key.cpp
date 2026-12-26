#include "sort_key.h"
#include "pinyin_table.h"

#include <cstdint>
#include <utility>

namespace core::library {

namespace {

// 解码 UTF-8 字符串的第一个字符；返回 {码点, 字节长度}。
// 空字符串或非法 UTF-8 首字节按 0/1 处理（不抛异常，尽力而为）。
std::pair<uint32_t, int> decodeFirstUtf8(const std::string& s) {
    if (s.empty()) return {0, 0};

    const auto b0 = static_cast<unsigned char>(s[0]);

    if (b0 < 0x80) {
        return {b0, 1};
    }
    if ((b0 & 0xE0) == 0xC0 && s.size() >= 2) {
        const auto b1 = static_cast<unsigned char>(s[1]);
        const uint32_t cp = ((b0 & 0x1Fu) << 6) | (b1 & 0x3Fu);
        return {cp, 2};
    }
    if ((b0 & 0xF0) == 0xE0 && s.size() >= 3) {
        const auto b1 = static_cast<unsigned char>(s[1]);
        const auto b2 = static_cast<unsigned char>(s[2]);
        const uint32_t cp = ((b0 & 0x0Fu) << 12) | ((b1 & 0x3Fu) << 6) | (b2 & 0x3Fu);
        return {cp, 3};
    }
    if ((b0 & 0xF8) == 0xF0 && s.size() >= 4) {
        const auto b1 = static_cast<unsigned char>(s[1]);
        const auto b2 = static_cast<unsigned char>(s[2]);
        const auto b3 = static_cast<unsigned char>(s[3]);
        const uint32_t cp = ((b0 & 0x07u) << 18) | ((b1 & 0x3Fu) << 12)
                          | ((b2 & 0x3Fu) << 6)  | (b3 & 0x3Fu);
        return {cp, 4};
    }
    // 非法首字节（续字节、截断、过长编码等）：按 1 字节跳过
    return {b0, 1};
}

bool isCjk(uint32_t cp) {
    if (cp >= 0x4E00 && cp <= 0x9FFF) return true;   // CJK Unified Ideographs（最常用）
    if (cp >= 0x3400 && cp <= 0x4DBF) return true;   // CJK Extension A
    if (cp >= 0xF900 && cp <= 0xFAFF) return true;   // CJK Compatibility Ideographs
    return false;
}

// 从 pos 开始解码一个 UTF-8 字符。避免 substr 拷贝。
std::pair<uint32_t, int> decodeCharAt(const std::string& s, size_t pos) {
    if (pos >= s.size()) return {0, 0};
    const auto b0 = static_cast<unsigned char>(s[pos]);
    if (b0 < 0x80) return {b0, 1};
    if ((b0 & 0xE0) == 0xC0 && pos + 1 < s.size()) {
        const auto b1 = static_cast<unsigned char>(s[pos + 1]);
        return {((b0 & 0x1Fu) << 6) | (b1 & 0x3Fu), 2};
    }
    if ((b0 & 0xF0) == 0xE0 && pos + 2 < s.size()) {
        const auto b1 = static_cast<unsigned char>(s[pos + 1]);
        const auto b2 = static_cast<unsigned char>(s[pos + 2]);
        return {((b0 & 0x0Fu) << 12) | ((b1 & 0x3Fu) << 6) | (b2 & 0x3Fu), 3};
    }
    if ((b0 & 0xF8) == 0xF0 && pos + 3 < s.size()) {
        const auto b1 = static_cast<unsigned char>(s[pos + 1]);
        const auto b2 = static_cast<unsigned char>(s[pos + 2]);
        const auto b3 = static_cast<unsigned char>(s[pos + 3]);
        return {((b0 & 0x07u) << 18) | ((b1 & 0x3Fu) << 12)
              | ((b2 & 0x3Fu) << 6)  | (b3 & 0x3Fu), 4};
    }
    return {b0, 1};
}

// 把字符串里的 CJK 汉字转拼音（小写无声调），每字后加 '#'。
// 非汉字保留原样；表里查不到的汉字保留原字。
std::string toPinyinString(const std::string& utf8) {
    std::string out;
    out.reserve(utf8.size() * 4);

    size_t i = 0;
    while (i < utf8.size()) {
        auto [cp, len] = decodeCharAt(utf8, i);
        if (len == 0) break;

        if (isCjk(cp)) {
            const char* py = lookupHanziPinyin(cp);
            if (py) {
                out += py;
                out += '#';
            } else {
                out.append(utf8, i, static_cast<size_t>(len));   // 未知字保留
            }
        } else {
            out.append(utf8, i, static_cast<size_t>(len));
        }
        i += static_cast<size_t>(len);
    }
    return out;
}

// 只转 ASCII 大写字母为小写；UTF-8 多字节字节不受影响。
std::string toLowerAscii(std::string s) {
    for (auto& c : s) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return s;
}

} // namespace

std::string makeSortKey(const std::string& utf8Text) {
    if (utf8Text.empty()) return "3";

    const auto [cp, len] = decodeFirstUtf8(utf8Text);
    (void)len;

    if (cp >= '0' && cp <= '9') {
        return "0" + toLowerAscii(utf8Text);
    }
    if ((cp >= 'A' && cp <= 'Z') || (cp >= 'a' && cp <= 'z')) {
        return "1" + toLowerAscii(utf8Text);
    }
    if (isCjk(cp)) {
        return "2" + toPinyinString(utf8Text);
    }
    return "3" + utf8Text;
}

std::string normalizeName(const std::string& utf8Text) {
    std::string out;
    out.reserve(utf8Text.size());

    bool prevWasSpace = true;   // 开始视为"前面有空白"，这样前导空白会被丢弃

    for (unsigned char c : utf8Text) {
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
            if (!prevWasSpace) {
                out.push_back(' ');
                prevWasSpace = true;
            }
        } else {
            if (c >= 'A' && c <= 'Z') {
                c = static_cast<unsigned char>(c - 'A' + 'a');
            }
            out.push_back(static_cast<char>(c));
            prevWasSpace = false;
        }
    }

    if (!out.empty() && out.back() == ' ') {
        out.pop_back();
    }
    return out;
}

std::string makeUnknownWorkKey(const std::string& fingerprint) {
    return std::string("未知\x1f") + fingerprint;
}

std::string makeWorkKey(const std::string& artist, const std::string& title,
                        const std::string& fingerprint) {
    if (artist.empty() || title.empty()) {
        return makeUnknownWorkKey(fingerprint);
    }
    return artist + '\x1f' + title;
}

} // namespace core::library