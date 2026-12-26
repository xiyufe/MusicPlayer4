#include "lyrics.h"
#include "path_utils.h"
#include "store_util.h"

#include <utf8proc.h>

#include <fileref.h>
#include <tag.h>
#include <tpropertymap.h>
#include <tstringlist.h>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <utility>
#include <vector>

#ifndef _WIN32
#include <iconv.h>
#else
#include <windows.h>
#endif

namespace core::library {

namespace {

namespace fs = std::filesystem;
using detail::setErr;
using detail::clearErr;

void appendUtf8Codepoint(std::string& out, uint32_t cp) {
    if (cp <= 0x7F) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FF) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp <= 0xFFFF) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

std::string utf16UnitsToUtf8(const std::vector<uint16_t>& units) {
    std::string out;
    out.reserve(units.size() * 2);
    for (size_t i = 0; i < units.size(); ++i) {
        uint32_t u = units[i];
        if (u >= 0xD800 && u <= 0xDBFF) {
            if (i + 1 < units.size() && units[i + 1] >= 0xDC00 && units[i + 1] <= 0xDFFF) {
                uint32_t cp = 0x10000 + ((u - 0xD800) << 10) + (units[i + 1] - 0xDC00);
                appendUtf8Codepoint(out, cp);
                ++i;
            } else {
                appendUtf8Codepoint(out, 0xFFFD);
            }
        } else if (u >= 0xDC00 && u <= 0xDFFF) {
            appendUtf8Codepoint(out, 0xFFFD);
        } else {
            appendUtf8Codepoint(out, u);
        }
    }
    return out;
}

std::string normalizeNewlines(std::string s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '\r') {
            if (i + 1 < s.size() && s[i + 1] == '\n') ++i;
            out.push_back('\n');
        } else {
            out.push_back(s[i]);
        }
    }
    return out;
}

std::string trimAscii(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
    return s.substr(a, b - a);
}

// utf8proc 2.x 已移除 UTF8PROC_STRICT 选项，默认即严格拒绝非法 UTF-8（返回 UTF8PROC_ERROR_INVALIDUTF8）。
bool isValidStrictUtf8(const uint8_t* data, size_t len) {
    if (len == 0) return true;
    utf8proc_uint8_t* dst = nullptr;
    utf8proc_ssize_t n = utf8proc_map(
        reinterpret_cast<const utf8proc_uint8_t*>(data),
        static_cast<utf8proc_ssize_t>(len), &dst, 0);
    if (dst) utf8proc_free(dst);
    return n >= 0;
}

// 严格按代码页解码字节流；任何解码错误或 U+FFFD 都返回 false。
bool decodeByCodePage(const std::vector<uint8_t>& bytes, unsigned int codePage, std::string& outUtf8) {
    // Windows MultiByteToWideChar(1252) 会把 CP1252 未定义的 0x81/0x8D/0x8F/0x90/0x9D 映射成 U+0081 等控制符；
    // 严格 CP1252 语义需将这 5 个未定义字节判为解码失败（Latin-1 则允许 0x00–0xFF 全部字节）。
    if (codePage == 1252) {
        for (uint8_t b : bytes) {
            if (b == 0x81 || b == 0x8D || b == 0x8F || b == 0x90 || b == 0x9D) return false;
        }
    }
#ifdef _WIN32
    if (bytes.empty()) { outUtf8.clear(); return true; }
    const DWORD flags = MB_ERR_INVALID_CHARS;
    int wlen = MultiByteToWideChar(static_cast<UINT>(codePage), flags,
                                  reinterpret_cast<const char*>(bytes.data()),
                                  static_cast<int>(bytes.size()), nullptr, 0);
    if (wlen <= 0) return false;
    std::wstring w(static_cast<size_t>(wlen), L'\0');
    int wlen2 = MultiByteToWideChar(static_cast<UINT>(codePage), flags,
                                   reinterpret_cast<const char*>(bytes.data()),
                                   static_cast<int>(bytes.size()), &w[0], wlen);
    if (wlen2 != wlen) return false;
    std::vector<uint16_t> units;
    units.reserve(w.size());
    for (wchar_t wc : w) {
        uint32_t u = static_cast<uint32_t>(wc);
        if (u == 0xFFFD) return false;
        if (u > 0xFFFF) {
            u -= 0x10000;
            units.push_back(static_cast<uint16_t>(0xD800 + (u >> 10)));
            units.push_back(static_cast<uint16_t>(0xDC00 + (u & 0x3FF)));
        } else {
            units.push_back(static_cast<uint16_t>(u));
        }
    }
    outUtf8 = utf16UnitsToUtf8(units);
    return true;
#else
    const char* fromName = codePage == 54936 ? "GB18030" : (codePage == 932 ? "CP932" : "WINDOWS-1252");
    iconv_t cd = iconv_open("UTF-8", fromName);
    if (cd == reinterpret_cast<iconv_t>(-1)) return false;
    std::string in(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    char* inPtr = in.data();
    size_t inLeft = in.size();
    std::vector<char> outBuf(bytes.size() * 4 + 16);
    char* outPtr = outBuf.data();
    size_t outLeft = outBuf.size();
    size_t rc = iconv(cd, &inPtr, &inLeft, &outPtr, &outLeft);
    iconv_close(cd);
    if (rc == static_cast<size_t>(-1) || inLeft != 0) return false;
    outUtf8.assign(outBuf.data(), outBuf.size() - outLeft);
    if (outUtf8.find("\xEF\xBF\xBD") != std::string::npos) return false;
    return true;
#endif
}

bool decodeLatin1(const std::vector<uint8_t>& bytes, std::string& outUtf8) {
    outUtf8.clear();
    outUtf8.reserve(bytes.size());
    for (uint8_t b : bytes) {
        appendUtf8Codepoint(outUtf8, static_cast<uint32_t>(b));
    }
    return true;
}

// 解码成 Unicode codepoint 序列用于纯 Unicode 打分（UTF-8 已经过严格校验，解析不会失败）
std::vector<uint32_t> toCodepoints(const std::string& utf8) {
    std::vector<uint32_t> out;
    size_t i = 0, n = utf8.size();
    while (i < n) {
        uint8_t b = static_cast<uint8_t>(utf8[i]);
        if (b < 0x80) { out.push_back(b); ++i; }
        else if ((b & 0xE0) == 0xC0 && i + 1 < n) {
            out.push_back(((b & 0x1F) << 6) | (static_cast<uint8_t>(utf8[i + 1]) & 0x3F)); i += 2;
        } else if ((b & 0xF0) == 0xE0 && i + 2 < n) {
            out.push_back(((b & 0x0F) << 12) | ((static_cast<uint8_t>(utf8[i + 1]) & 0x3F) << 6)
                          | (static_cast<uint8_t>(utf8[i + 2]) & 0x3F)); i += 3;
        } else if ((b & 0xF8) == 0xF0 && i + 3 < n) {
            out.push_back(((b & 0x07) << 18) | ((static_cast<uint8_t>(utf8[i + 1]) & 0x3F) << 12)
                          | ((static_cast<uint8_t>(utf8[i + 2]) & 0x3F) << 6)
                          | (static_cast<uint8_t>(utf8[i + 3]) & 0x3F)); i += 4;
        } else { ++i; }
    }
    return out;
}

bool isAsciiAlpha(uint32_t c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'); }
bool isAsciiDigit(uint32_t c) { return c >= '0' && c <= '9'; }
bool isCjk(uint32_t c) { return c >= 0x4E00 && c <= 0x9FFF; }

// 判断一行是否以完整 LRC 标签开头（[mm:ss.xx]/[mm:ss] 或 [ti:...]/[ar:...] 等）
bool startsWithLrcTag(const std::vector<uint32_t>& line, size_t start) {
    if (start >= line.size() || line[start] != '[') return false;
    size_t i = start + 1;
    if (i >= line.size()) return false;
    if (isAsciiDigit(line[i])) {
        size_t d = 0;
        while (i < line.size() && isAsciiDigit(line[i])) { ++i; ++d; }
        if (d == 0 || i >= line.size() || line[i] != ':') return false;
        ++i;
        size_t secDigits = 0;
        while (i < line.size() && isAsciiDigit(line[i])) { ++i; ++secDigits; }
        if (secDigits == 0 || secDigits > 2 || i >= line.size()) return false;
        if (line[i] == '.' || line[i] == ':') {
            ++i;
            size_t fracDigits = 0;
            while (i < line.size() && isAsciiDigit(line[i])) { ++i; ++fracDigits; }
            if (fracDigits == 0 || fracDigits > 3) return false;
        }
        return i < line.size() && line[i] == ']';
    }
    size_t letters = 0;
    while (i < line.size() && ((line[i] >= 'a' && line[i] <= 'z') || (line[i] >= 'A' && line[i] <= 'Z') ||
                               line[i] == '_' || line[i] == '#')) { ++i; ++letters; }
    return letters > 0 && i < line.size() && line[i] == ':';
}

int64_t scoreCandidateText(const std::string& utf8) {
    auto cp = toCodepoints(utf8);
    int64_t kana = 0, c1 = 0, ctrl = 0, pua = 0, cjkLatinBoundary = 0;
    int64_t nonEmptyLines = 0, tagLines = 0;
    size_t pos = 0;

    while (pos <= cp.size()) {
        size_t end = pos;
        while (end < cp.size() && cp[end] != '\n') ++end;
        size_t firstNonSpace = pos;
        while (firstNonSpace < end && (cp[firstNonSpace] == ' ' || cp[firstNonSpace] == '\t')) ++firstNonSpace;
        if (firstNonSpace < end) {
            ++nonEmptyLines;
            if (startsWithLrcTag(cp, firstNonSpace)) ++tagLines;
        }
        pos = end + 1;
    }

    for (size_t i = 0; i < cp.size(); ++i) {
        uint32_t u = cp[i];
        if (u >= 0x3040 && u <= 0x309F) ++kana;            // 平假名
        else if (u >= 0x30A0 && u <= 0x30FF) ++kana;       // 片假名
        if (u >= 0x80 && u <= 0x9F) ++c1;                 // C1 控制字符（Latin-1 把 CP1252 弯引号解成这个）
        else if (u < 0x20 && u != '\n' && u != '\t') ++ctrl;
        else if (u >= 0xE000 && u <= 0xF8FF) ++pua;
        else if (u == 0xFFFD) { c1 += 100; }

        // 西文单词被双字节吞字：CJK 字直接与 ASCII 字母紧贴无空格（如 élan 被 GBK 解成 <汉字>an）
        if (isCjk(u)) {
            if (i > 0 && isAsciiAlpha(cp[i - 1])) ++cjkLatinBoundary;
            if (i + 1 < cp.size() && isAsciiAlpha(cp[i + 1])) ++cjkLatinBoundary;
        }
    }

    const int64_t ratioScore = nonEmptyLines > 0 ? (tagLines * 10000) / nonEmptyLines : 0;
    return ratioScore
         + kana * 5
         - c1 * 150
         - ctrl * 200
         - pua * 60
         - cjkLatinBoundary * 40;
}

bool decodeUtf16WithBom(const std::vector<uint8_t>& bytes, size_t offset, bool littleEndian, std::string& outUtf8) {
    if ((bytes.size() - offset) % 2 != 0) return false;
    std::vector<uint16_t> units;
    units.reserve((bytes.size() - offset) / 2);
    for (size_t i = offset; i + 1 < bytes.size(); i += 2) {
        uint16_t u = littleEndian
            ? static_cast<uint16_t>(bytes[i] | (bytes[i + 1] << 8))
            : static_cast<uint16_t>((bytes[i] << 8) | bytes[i + 1]);
        units.push_back(u);
    }
    outUtf8 = utf16UnitsToUtf8(units);
    return true;
}

} // namespace

bool decodeLrcBytes(const std::vector<uint8_t>& bytes, std::string& outUtf8, std::string* detectedCharset) {
    outUtf8.clear();
    if (detectedCharset) detectedCharset->clear();

    // ---------- 阶段一：BOM / 严格 UTF-8 ----------
    if (bytes.size() >= 3 && bytes[0] == 0xEF && bytes[1] == 0xBB && bytes[2] == 0xBF) {
        std::vector<uint8_t> body(bytes.begin() + 3, bytes.end());
        std::string tmp;
        if (!isValidStrictUtf8(body.data(), body.size())) return false;
        tmp.assign(reinterpret_cast<const char*>(body.data()), body.size());
        outUtf8 = normalizeNewlines(tmp);
        if (detectedCharset) *detectedCharset = "UTF-8";
        return true;
    }
    if (bytes.size() >= 2 && bytes[0] == 0xFF && bytes[1] == 0xFE) {
        std::string tmp;
        if (!decodeUtf16WithBom(bytes, 2, true, tmp)) return false;
        outUtf8 = normalizeNewlines(tmp);
        if (detectedCharset) *detectedCharset = "UTF-16LE";
        return true;
    }
    if (bytes.size() >= 2 && bytes[0] == 0xFE && bytes[1] == 0xFF) {
        std::string tmp;
        if (!decodeUtf16WithBom(bytes, 2, false, tmp)) return false;
        outUtf8 = normalizeNewlines(tmp);
        if (detectedCharset) *detectedCharset = "UTF-16BE";
        return true;
    }
    if (isValidStrictUtf8(bytes.data(), bytes.size())) {
        outUtf8 = normalizeNewlines(std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size()));
        if (detectedCharset) *detectedCharset = "UTF-8";
        return true;
    }

    // ---------- 阶段二：GB18030 / Shift-JIS(CP932) / CP1252 / Latin-1 严格试解 + 打分 ----------
    struct Candidate { const char* name; bool latin1; unsigned int cp; };
    // 固定顺序即平分兜底顺序：GB18030 → Shift-JIS → CP1252 → Latin-1
    static const Candidate kCandidates[] = {
        {"GB18030",   false, 54936},
        {"Shift-JIS", false, 932},
        {"CP1252",    false, 1252},
        {"Latin-1",   true,  0},
    };

    bool found = false;
    int64_t bestScore = 0;
    std::string bestUtf8;
    std::string bestName;

    for (const auto& c : kCandidates) {
        std::string decoded;
        bool ok = c.latin1 ? decodeLatin1(bytes, decoded) : decodeByCodePage(bytes, c.cp, decoded);
        if (!ok) continue;
        int64_t sc = scoreCandidateText(decoded);
        if (!found || sc > bestScore) {
            found = true;
            bestScore = sc;
            bestUtf8 = std::move(decoded);
            bestName = c.name;
        }
    }

    if (!found) return false;
    outUtf8 = normalizeNewlines(std::move(bestUtf8));
    if (detectedCharset) *detectedCharset = bestName;
    return true;
}

std::vector<LrcCue> parseLrcCues(const std::string& utf8Lrc) {
    std::vector<LrcCue> raw;
    int64_t offsetMs = 0;

    // 两遍：先找 [offset:...]，再收集时间标签
    auto forEachLine = [&](auto&& fn) {
        size_t pos = 0;
        while (pos <= utf8Lrc.size()) {
            size_t end = utf8Lrc.find('\n', pos);
            if (end == std::string::npos) end = utf8Lrc.size();
            fn(utf8Lrc.substr(pos, end - pos));
            if (end >= utf8Lrc.size()) break;
            pos = end + 1;
        }
    };

    forEachLine([&](const std::string& line) {
        size_t i = 0;
        while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) ++i;
        while (i < line.size() && line[i] == '[') {
            size_t close = line.find(']', i + 1);
            if (close == std::string::npos) break;
            std::string tag = trimAscii(line.substr(i + 1, close - i - 1));
            if (tag.size() > 7 && tag.compare(0, 7, "offset:") == 0) {
                try { offsetMs = std::stoll(trimAscii(tag.substr(7))); } catch (...) {}
            }
            i = close + 1;
            while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) ++i;
        }
    });

    forEachLine([&](const std::string& line) {
        std::vector<int64_t> stamps;
        size_t i = 0;
        while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) ++i;
        while (i < line.size() && line[i] == '[') {
            size_t close = line.find(']', i + 1);
            if (close == std::string::npos) break;
            std::string tag = trimAscii(line.substr(i + 1, close - i - 1));
            // 匹配 mm:ss / mm:ss.xx / mm:ss:xx
            size_t colon = tag.find(':');
            bool validTime = colon != std::string::npos && colon >= 1 && colon <= 3 && tag.size() > colon + 2;
            if (validTime) {
                for (size_t k = 0; k < tag.size(); ++k) {
                    char c = tag[k];
                    if (c == ':' || c == '.') continue;
                    if (!std::isdigit(static_cast<unsigned char>(c))) { validTime = false; break; }
                }
            }
            if (validTime) {
                long long mm = 0, ss = 0, fracMs = 0;
                try {
                    mm = std::stoll(tag.substr(0, colon));
                    std::string rest = tag.substr(colon + 1);
                    size_t dot = rest.find_first_of(".:");
                    std::string ssPart = (dot == std::string::npos) ? rest : rest.substr(0, dot);
                    std::string fracPart = (dot == std::string::npos) ? "" : rest.substr(dot + 1);
                    ss = std::stoll(ssPart);
                    if (!fracPart.empty()) {
                        long long v = std::stoll(fracPart);
                        if (fracPart.size() == 1) fracMs = v * 100;
                        else if (fracPart.size() == 2) fracMs = v * 10;
                        else fracMs = v;
                    }
                } catch (...) { validTime = false; }
                if (validTime) stamps.push_back((mm * 60 + ss) * 1000 + fracMs);
            }
            i = close + 1;
        }
        if (!stamps.empty()) {
            std::string content = trimAscii(line.substr(i));
            for (int64_t t : stamps) {
                int64_t shifted = t + offsetMs;
                if (shifted < 0) shifted = 0;
                raw.push_back({shifted, content});
            }
        }
    });

    std::stable_sort(raw.begin(), raw.end(), [](const LrcCue& a, const LrcCue& b) { return a.time_ms < b.time_ms; });
    return raw;
}

bool readLyrics(const std::string& audioFilePathUtf8, bool externalLrcEnabled,
                LyricsResult& out, std::string* err) {
    clearErr(err);
    out = LyricsResult{};
    if (audioFilePathUtf8.empty()) {
        setErr(err, "readLyrics: empty audio file path");
        return false;
    }

    const fs::path audioFs = pathFromUtf8(audioFilePathUtf8);
    std::error_code ec;
    if (!fs::exists(audioFs, ec)) {
        setErr(err, "readLyrics: audio file does not exist: " + audioFilePathUtf8);
        return false;
    }

    // 1. 内嵌歌词：TagLib 按容器声明解码为 Unicode，不做字节编码探测
    {
        TagLib::FileRef f(audioFs.c_str(), false);
        if (!f.isNull() && f.file() && f.tag()) {
            TagLib::PropertyMap props = f.tag()->properties();
            auto it = props.find("LYRICS");
            if (it != props.end()) {
                std::string combined;
                for (const auto& v : it->second) {
                    std::string s = trimAscii(v.to8Bit(true));
                    // 去掉字符串里可能残留的开头 BOM
                    if (s.size() >= 3 && static_cast<unsigned char>(s[0]) == 0xEF &&
                        static_cast<unsigned char>(s[1]) == 0xBB && static_cast<unsigned char>(s[2]) == 0xBF) {
                        s = s.substr(3);
                    }
                    if (s.empty()) continue;
                    if (!combined.empty()) combined += '\n';
                    combined += s;
                }
                combined = normalizeNewlines(combined);
                if (!trimAscii(combined).empty()) {
                    out.source = LyricsSource::Embedded;
                    out.text = combined;
                    out.cues = parseLrcCues(out.text);
                    return true;
                }
            }
        }
    }

    // 2. 同目录同名 .lrc（仅当 externalLrcEnabled 打开）
    if (externalLrcEnabled) {
        fs::path lrcFs = audioFs;
        lrcFs.replace_extension(pathFromUtf8(".lrc"));
        std::ifstream in(lrcFs, std::ios::binary);
        if (in.is_open()) {
            std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            in.close();
            std::string decoded, charset;
            if (!decodeLrcBytes(bytes, decoded, &charset)) {
                setErr(err, std::string("readLyrics: failed to decode external .lrc: ") + pathToUtf8(lrcFs));
                return false;
            }
            if (!trimAscii(decoded).empty()) {
                out.source = LyricsSource::ExternalLrc;
                out.text = decoded;
                out.cues = parseLrcCues(out.text);
                out.detected_encoding = charset;
                return true;
            }
        }
    }

    // 3. 没有歌词
    out.source = LyricsSource::None;
    return true;
}

} // namespace core::library
