#include "metadata.h"

#include <taglib/fileref.h>
#include <taglib/tag.h>
#include <taglib/tpropertymap.h>
#include <taglib/audioproperties.h>
#include <taglib/mp4/mp4file.h>
#include <taglib/mp4/mp4properties.h>
#include <taglib/matroska/matroskafile.h>
#include <taglib/matroska/matroskaproperties.h>

#include <fstream>
#include <vector>
#include <cctype>
#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <string>
#include <cstring>

namespace core::library {

namespace {

// 从 PropertyMap 取第一个值转 UTF-8；不存在或空返回 ""。
// PropertyMap 的 key 是规范化的字符串（如 "TITLE"、"ALBUMARTIST"），
// TagLib 内部会把不同格式的标签统一映射到这些规范键上。
std::string firstProp(const TagLib::PropertyMap& props, const char* key) {
    auto it = props.find(key);
    if (it == props.end() || it->second.isEmpty()) return "";
    return it->second.front().to8Bit(true);   // true = UTF-8
}

// 解析 "3"、"3/12"、"003" 这类字符串的首个整数；失败返回 0
int parseIntOrZero(const std::string& s) {
    if (s.empty()) return 0;
    auto slash = s.find('/');
    std::string head = (slash == std::string::npos) ? s : s.substr(0, slash);
    // 跳前导空白
    size_t i = 0;
    while (i < head.size() && std::isspace(static_cast<unsigned char>(head[i]))) ++i;
    if (i == head.size()) return 0;
    try {
        return std::stoi(head.substr(i));
    } catch (...) {
        return 0;
    }
}

std::string toLowerAscii(std::string s) {
    for (auto& c : s) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return s;
}

std::filesystem::path makePath(const std::string& utf8) {
    return std::filesystem::path(std::u8string(
        reinterpret_cast<const char8_t*>(utf8.data()), utf8.size()));
}

std::string codecFromExtension(const std::string& utf8Path) {
    // std::filesystem::path 在 C++20 下的构造函数可以从 char* 按本地代码页解析，
    // 但我们要 UTF-8 语义，直接用 u8string 往返更稳。
    std::filesystem::path p = makePath(utf8Path);
    std::string ext = p.extension().string();   // 含点，如 ".mp3"
    ext = toLowerAscii(ext);
    if (ext == ".mp3")  return "mp3";
    if (ext == ".mp2")  return "mp2";
    if (ext == ".flac") return "flac";
    if (ext == ".m4a" || ext == ".mp4" || ext == ".aac") return "aac";
    if (ext == ".ogg" || ext == ".oga") return "vorbis";  // Ogg 魔数探测失败时的回退
    if (ext == ".opus") return "opus";
    if (ext == ".wav" || ext == ".aiff" || ext == ".aif") return "pcm";
    if (ext == ".wma" || ext == ".asf") return "wma";
    if (ext == ".ape")  return "ape";
    if (ext == ".wv")   return "wavpack";
    if (ext == ".tta")  return "tta";
    if (ext == ".dsf")  return "dsd";
    if (ext == ".mka" || ext == ".mkv" || ext == ".webm") return "matroska";
    if (ext.empty()) return "";
    return ext.substr(1);   // 去掉点
}

// 读 OGG page 0 的第一 packet，用 magic 区分 Vorbis / Opus / Speex / FLAC-in-Ogg / Theora。
// 无法识别返回 ""（调用方 fallback 到 "ogg"）。
std::string detectOggCodec(const std::string& utf8Path) {
    std::ifstream f(makePath(utf8Path), std::ios::binary);
    if (!f) return "";

    uint8_t hdr[27];
    f.read(reinterpret_cast<char*>(hdr), 27);
    if (f.gcount() != 27) return "";
    if (hdr[0] != 'O' || hdr[1] != 'g' || hdr[2] != 'g' || hdr[3] != 'S') return "";

    const uint8_t nSegs = hdr[26];
    if (nSegs == 0) return "";

    std::vector<uint8_t> segTable(nSegs);
    f.read(reinterpret_cast<char*>(segTable.data()), nSegs);
    if (f.gcount() != nSegs) return "";

    int firstPacketLen = 0;
    for (int i = 0; i < nSegs; ++i) {
        firstPacketLen += segTable[i];
        if (segTable[i] < 255) break;
    }
    if (firstPacketLen < 8) return "";

    uint8_t magic[8];
    f.read(reinterpret_cast<char*>(magic), 8);
    if (f.gcount() != 8) return "";

    if (magic[0] == 0x01 && std::memcmp(magic + 1, "vorbis", 6) == 0) return "vorbis";
    if (std::memcmp(magic, "OpusHead", 8) == 0)  return "opus";
    if (std::memcmp(magic, "Speex   ", 8) == 0)  return "speex";
    if (magic[0] == 0x7F && std::memcmp(magic + 1, "FLAC", 4) == 0) return "flac";
    if (magic[0] == 0x80 && std::memcmp(magic + 1, "theora", 6) == 0) return "theora";
    return "";
}

// 优先用 TagLib 的内容探测拿具体编码；拿不到则 fallback 到扩展名。
// 当前对 MP4（AAC/ALAC）和 Matroska（按 CodecID）容器做细化，Ogg 系另有魔数探测，其他格式扩展名足够。
std::string detectCodec(TagLib::FileRef& file, const std::string& utf8Path) {
    // MP4 容器 —— AAC / ALAC
    if (auto* mp4File = dynamic_cast<TagLib::MP4::File*>(file.file())) {
        if (auto* mp4Props = mp4File->audioProperties()) {
            switch (mp4Props->codec()) {
                case TagLib::MP4::Properties::ALAC: return "alac";
                case TagLib::MP4::Properties::AAC:  return "aac";
                default: break;
            }
        }
    }

    // Matroska 容器（.mka / .mkv / .webm）—— 按 CodecID 细化音频编码
    if (auto* mkvFile = dynamic_cast<TagLib::Matroska::File*>(file.file())) {
        if (auto* mkvProps = mkvFile->audioProperties()) {
            std::string id = mkvProps->codecName().to8Bit(true);
            for (auto& c : id) {
                if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
            }
            auto startsWith = [&id](const char* prefix) {
                return id.rfind(prefix, 0) == 0;
            };
            if (startsWith("A_MPEG/L3")) return "mp3";
            if (startsWith("A_MPEG/L2")) return "mp2";
            if (startsWith("A_MPEG/L1")) return "mp1";
            if (startsWith("A_AAC"))     return "aac";
            if (startsWith("A_ALAC"))    return "alac";
            if (startsWith("A_FLAC"))    return "flac";
            if (startsWith("A_OPUS"))    return "opus";
            if (startsWith("A_VORBIS"))  return "vorbis";
            if (startsWith("A_AC3"))     return "ac3";
            if (startsWith("A_EAC3"))    return "eac3";
            if (startsWith("A_DTS"))     return "dca";
            if (startsWith("A_WAVPACK")) return "wavpack";
            if (startsWith("A_APE"))     return "ape";
            if (startsWith("A_TTA"))     return "tta";
            if (startsWith("A_PCM"))     return "pcm";
        }
    }

    // OGG 容器 —— Vorbis / Opus / Speex / FLAC-in-Ogg / Theora
    auto dotPos = utf8Path.find_last_of('.');
    std::string rawExt;
    if (dotPos != std::string::npos) {
        rawExt = toLowerAscii(utf8Path.substr(dotPos + 1));
    }
    if (rawExt == "ogg" || rawExt == "oga" || rawExt == "opus" || rawExt == "spx") {
        std::string oggCodec = detectOggCodec(utf8Path);
        if (!oggCodec.empty()) return oggCodec;
    }

    return codecFromExtension(utf8Path);
}

std::string filenameStem(const std::string& utf8Path) {
    std::filesystem::path p = makePath(utf8Path);
    auto u8 = p.stem().u8string();   // 去扩展名，保留 UTF-8
    return std::string(u8.begin(), u8.end());
}

// 通用：按多个分隔符（每个可以是单字节或多字节 UTF-8）切分，去首尾 ASCII 空白，丢弃空 token。
// 分隔符之间有长短时，长的优先匹配（防止短分隔符先截断长分隔符）。
std::vector<std::string> splitByDelimiters(const std::string& s,
                                           const std::vector<std::string>& delims) {
    // 长分隔符排前面，匹配时优先尝试
    std::vector<std::string> sorted = delims;
    std::sort(sorted.begin(), sorted.end(),
              [](const std::string& a, const std::string& b) {
                  return a.size() > b.size();
              });

    std::vector<std::string> out;
    std::string current;
    auto flush = [&]() {
        size_t a = 0, b = current.size();
        while (a < b && (current[a] == ' ' || current[a] == '\t')) ++a;
        while (b > a && (current[b - 1] == ' ' || current[b - 1] == '\t')) --b;
        if (b > a) out.emplace_back(current.substr(a, b - a));
        current.clear();
    };

    size_t i = 0;
    while (i < s.size()) {
        bool matched = false;
        for (const auto& d : sorted) {
            if (i + d.size() <= s.size() &&
                s.compare(i, d.size(), d) == 0) {
                flush();
                i += d.size();
                matched = true;
                break;
            }
        }
        if (!matched) {
            current.push_back(s[i]);
            ++i;
        }
    }
    flush();
    return out;
}

std::vector<std::string> splitArtists(const std::string& s) {
    static const std::vector<std::string> kDelims = {
        " featuring ", " Featuring ",
        " feat. ", " Feat. ",
        " ft. ", " Ft. ",
        "/", "&", ";", "、", "×"
    };
    return splitByDelimiters(s, kDelims);
}

// 按段拆分艺术家并标记客串：feat./ft./featuring 之后的段落为 featured，其余为 main。
std::vector<std::pair<std::string, bool>> splitArtistsWithRole(const std::string& s) {
    static const std::vector<std::string> kFeatDelims = {
        " featuring ", " Featuring ",
        " feat. ", " Feat. ",
        " ft. ", " Ft. "
    };
    static const std::vector<std::string> kMainDelims = {
        "/", "&", ";", "、", "×"
    };
    std::vector<std::pair<std::string, bool>> out;
    auto featSegs = splitByDelimiters(s, kFeatDelims);
    for (size_t seg = 0; seg < featSegs.size(); ++seg) {
        bool isFeat = (seg > 0);
        for (auto& name : splitByDelimiters(featSegs[seg], kMainDelims)) {
            if (!name.empty()) out.emplace_back(std::move(name), isFeat);
        }
    }
    return out;
}

std::vector<std::string> splitGenres(const std::string& s) {
    static const std::vector<std::string> kDelims = {
        "/", ";", ",", "、", "|"
    };
    return splitByDelimiters(s, kDelims);
}

} // namespace

bool readMetadata(const std::string& utf8Path, TrackMetadata& out) {
    out = TrackMetadata{};

    // TagLib::FileRef 的构造函数接收本地编码字符串；
    // Windows 下它内部走 _wfopen（宽字符），所以传 UTF-8 反而可能在中文路径上出错。
    // 用 FileRef(const char*, bool) 这个重载时 TagLib 期望本地编码——但 TagLib 的
    // Windows 构建在 MinGW 下通常接受 UTF-8；如果后续发现中文路径读标签失败，
    // 再换成 FileRef(wchar_t*) 或先转 ACP 传进来。

    std::filesystem::path fsPath = makePath(utf8Path);
    TagLib::FileRef file(fsPath.c_str(), true, TagLib::AudioProperties::Average);
    if (file.isNull() || !file.file() || !file.tag()) {
        std::fprintf(stderr, "readMetadata: cannot open %s\n", utf8Path.c_str());
        return false;
    }

    TagLib::Tag* tag = file.tag();
    const TagLib::PropertyMap props = tag->properties();

    // ---------- 文本字段 ----------
    out.title = firstProp(props, "TITLE");
    // 读 ARTIST + ARTISTS：PropertyMap 可能有多项；每项内部还可能有分隔符。
    // ARTIST 是标准 TPE1；ARTISTS 是 TXXX:ARTISTS（ID3v2.4 的"多艺术家"约定）。
    // 两者都拆，结果合并去重。
    {
        auto addFromStringList = [&](const TagLib::StringList& list) {
            for (const auto& v : list) {
                std::string s = v.to8Bit(true);
                auto parts = splitArtistsWithRole(s);
                for (auto& [name, isFeat] : parts) {
                    if (name.empty()) continue;
                    bool found = false;
                    for (size_t i = 0; i < out.artists.size(); ++i) {
                        if (out.artists[i] == name) {
                            // 同名既出现在主段又出现在客串段时以 main 为准
                            out.artist_is_featured[i] = out.artist_is_featured[i] && isFeat;
                            found = true;
                            break;
                        }
                    }
                    if (!found) {
                        out.artists.push_back(name);
                        out.artist_is_featured.push_back(isFeat);
                    }
                }
            }
        };

        if (auto it = props.find("ARTIST"); it != props.end()) {
            addFromStringList(it->second);
        }
        // TagLib 2.x 通常把 TXXX:ARTISTS 映射为 "ARTISTS"；某些版本可能是 "TXXX:ARTISTS"
        for (const char* key : {"ARTISTS", "TXXX:ARTISTS"}) {
            if (auto it = props.find(key); it != props.end()) {
                addFromStringList(it->second);
            }
        }
    }
    out.album        = firstProp(props, "ALBUM");
    out.album_artist = firstProp(props, "ALBUMARTIST");

    // COMPOSER (TCOM) / REMIXER (TPE4) 单独进对应 role，不混入 tracks.primary_artist_id
    auto collectNames = [&](const char* key, std::vector<std::string>& dst) {
        if (auto it = props.find(key); it != props.end()) {
            for (const auto& v : it->second) {
                for (auto& p : splitArtists(v.to8Bit(true))) {
                    if (p.empty()) continue;
                    if (std::find(dst.begin(), dst.end(), p) == dst.end()) dst.push_back(std::move(p));
                }
            }
        }
    };
    collectNames("COMPOSER", out.composers);
    collectNames("REMIXER", out.remixers);
    collectNames("TXXX:REMIXER", out.remixers);
    // 读 GENRE：PropertyMap 可能有多项，每项内部还可能有分隔符
    {
        auto it = props.find("GENRE");
        if (it != props.end()) {
            for (const auto& v : it->second) {
                std::string s = v.to8Bit(true);
                auto parts = splitGenres(s);
                for (auto& p : parts) {
                    if (!p.empty()) out.genres.push_back(std::move(p));
                }
            }
        }
    }

    // ---------- 数字字段 ----------
    out.track_no = parseIntOrZero(firstProp(props, "TRACKNUMBER"));
    out.disc_no  = parseIntOrZero(firstProp(props, "DISCNUMBER"));
    out.year     = parseIntOrZero(firstProp(props, "DATE"));
    if (out.year == 0) out.year = static_cast<int>(tag->year());

    // ---------- 音频属性 ----------
    if (const TagLib::AudioProperties* ap = file.audioProperties()) {
        out.duration_ms = static_cast<int64_t>(ap->lengthInMilliseconds());
        out.sample_rate = ap->sampleRate();
        out.channels    = ap->channels();
        // TagLib 返回 kbps，转 bps；大多数后端返回的是整数码率
        out.bitrate     = ap->bitrate() * 1000;
    }

    out.codec = detectCodec(file, utf8Path);

    // ---------- 兜底 ----------
    out.title_tag_missing = out.title.empty();
    out.artist_tag_missing = out.artists.empty();
    if (out.title.empty()) out.title = filenameStem(utf8Path);
    if (out.artists.empty()) {
        out.artists.push_back("未知艺术家");
        out.artist_is_featured.push_back(false);
    }
    if (out.album.empty())  out.album  = "未知专辑";
    // album_artist / genre 允许为空，由 scanner 决定怎么填
    return true;
}

} // namespace core::library
