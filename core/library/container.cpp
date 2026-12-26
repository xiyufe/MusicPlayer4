#include "container.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>


namespace core::library {

namespace {

uint32_t readBE32(const uint8_t* p) {
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16)
         | (uint32_t(p[2]) << 8)  |  uint32_t(p[3]);
}
uint32_t readLE32(const uint8_t* p) {
    return p[0] | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16)
         | (uint32_t(p[3]) << 24);
}
uint64_t readBE64(const uint8_t* p) {
    return (uint64_t(readBE32(p)) << 32) | readBE32(p + 4);
}

std::string toLower(std::string s) {
    for (auto& c : s) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return s;
}

std::string extensionOf(const std::string& utf8Path) {
    std::filesystem::path p(std::u8string(
        reinterpret_cast<const char8_t*>(utf8Path.data()), utf8Path.size()));
    std::string ext = toLower(p.extension().string());
    if (!ext.empty() && ext[0] == '.') ext = ext.substr(1);
    return ext;
}

std::filesystem::path makePath(const std::string& utf8) {
    return std::filesystem::path(std::u8string(
        reinterpret_cast<const char8_t*>(utf8.data()), utf8.size()));
}

// ---------- MP3 / MP2 / AAC(ADTS) / APE / WavPack ----------

AudioPayload locateId3Mp3(std::ifstream& f, int64_t fileSize) {
    // head: ID3v2
    int64_t head = 0;
    if (fileSize >= 10) {
        uint8_t buf[10];
        f.seekg(0);
        f.read(reinterpret_cast<char*>(buf), 10);
        if (f.gcount() == 10
            && buf[0] == 'I' && buf[1] == 'D' && buf[2] == '3') {
            const uint8_t flags = buf[5];
            const uint32_t size =
                (uint32_t(buf[6] & 0x7F) << 21)
              | (uint32_t(buf[7] & 0x7F) << 14)
              | (uint32_t(buf[8] & 0x7F) << 7)
              |  uint32_t(buf[9] & 0x7F);
            const bool hasFooter = (flags & 0x10) != 0;
            head = 10 + int64_t(size) + (hasFooter ? 10 : 0);
            if (head < 0 || head > fileSize) head = 0;
        }
    }

    // tail: ID3v1 / APEv2 循环剥
    int64_t tail = fileSize;
    for (int iter = 0; iter < 8; ++iter) {
        if (tail < 128) break;

        // ID3v1 at end: "TAG" + 128 bytes
        {
            uint8_t tag[3];
            f.seekg(tail - 128);
            f.read(reinterpret_cast<char*>(tag), 3);
            if (f.gcount() == 3 && tag[0] == 'T' && tag[1] == 'A' && tag[2] == 'G') {
                tail -= 128;
                continue;
            }
        }

        // APEv2 at end: 32-byte footer beginning with "APETAGEX"
        if (tail >= 32) {
            uint8_t footer[32];
            f.seekg(tail - 32);
            f.read(reinterpret_cast<char*>(footer), 32);
            if (f.gcount() == 32 && std::memcmp(footer, "APETAGEX", 8) == 0) {
                const uint32_t itemSize = readLE32(footer + 12);
                const uint32_t flags    = readLE32(footer + 20);
                const bool hasHeader = (flags & 0x80000000u) != 0;
                int64_t len = int64_t(itemSize) + 32 + (hasHeader ? 32 : 0);
                if (len > 0 && len <= tail) {
                    tail -= len;
                    continue;
                }
            }
        }

        break;
    }

    if (head >= tail) return {0, fileSize, false};
    return {head, tail - head, true};
}

// ---------- FLAC ----------

AudioPayload locateFlac(std::ifstream& f, int64_t fileSize) {
    if (fileSize < 8) return {0, fileSize, false};

    uint8_t magic[4];
    f.seekg(0);
    f.read(reinterpret_cast<char*>(magic), 4);
    if (f.gcount() != 4 || std::memcmp(magic, "fLaC", 4) != 0) {
        return {0, fileSize, false};
    }

    int64_t offset = 4;
    while (offset + 4 <= fileSize) {
        uint8_t hdr[4];
        f.seekg(offset);
        f.read(reinterpret_cast<char*>(hdr), 4);
        if (f.gcount() != 4) return {0, fileSize, false};

        const bool isLast = (hdr[0] & 0x80) != 0;
        const uint32_t length =
            (uint32_t(hdr[1]) << 16) | (uint32_t(hdr[2]) << 8) | hdr[3];

        offset += 4 + int64_t(length);
        if (offset > fileSize) return {0, fileSize, false};
        if (isLast) {
            return {offset, fileSize - offset, true};
        }
    }
    return {0, fileSize, false};
}

// ---------- MP4 / M4A ----------

AudioPayload locateMp4(std::ifstream& f, int64_t fileSize) {
    int64_t offset = 0;
    while (offset + 8 <= fileSize) {
        uint8_t hdr[8];
        f.seekg(offset);
        f.read(reinterpret_cast<char*>(hdr), 8);
        if (f.gcount() != 8) return {0, fileSize, false};

        uint32_t size32 = readBE32(hdr);
        int64_t headerSize = 8;
        int64_t boxEnd;

        if (size32 == 0) {
            boxEnd = fileSize;
        } else if (size32 == 1) {
            uint8_t big[8];
            f.read(reinterpret_cast<char*>(big), 8);
            if (f.gcount() != 8) return {0, fileSize, false};
            uint64_t largeSize = readBE64(big);
            headerSize = 16;
            boxEnd = offset + int64_t(largeSize);
        } else {
            boxEnd = offset + int64_t(size32);
        }

        if (boxEnd <= offset || boxEnd > fileSize) return {0, fileSize, false};

        if (hdr[4] == 'm' && hdr[5] == 'd' && hdr[6] == 'a' && hdr[7] == 't') {
            int64_t payloadOffset = offset + headerSize;
            int64_t payloadLength = boxEnd - payloadOffset;
            if (payloadLength <= 0) return {0, fileSize, false};
            return {payloadOffset, payloadLength, true};
        }

        offset = boxEnd;
    }
    return {0, fileSize, false};
}

// ---------- OGG / Vorbis / Opus ----------
// 跳过 page header + segment table，把 audio packet 的字节流重组到 buffer。
// Speex / FLAC-in-OGG / Theora 等暂不支持（退化到 v1）。

struct OggPageInfo {
    uint8_t  headerType = 0;
    uint8_t  nSegs = 0;
    uint8_t  segTable[255] = {};
    int64_t  dataStart = 0;
    int64_t  dataLength = 0;
};

bool readOggPage(std::ifstream& f, int64_t offset, int64_t fileSize, OggPageInfo& out) {
    if (offset + 27 > fileSize) return false;
    uint8_t hdr[27];
    f.seekg(offset);
    f.read(reinterpret_cast<char*>(hdr), 27);
    if (f.gcount() != 27) return false;
    if (hdr[0] != 'O' || hdr[1] != 'g' || hdr[2] != 'g' || hdr[3] != 'S') return false;

    out.headerType = hdr[5];
    out.nSegs = hdr[26];
    if (offset + 27 + out.nSegs > fileSize) return false;

    f.read(reinterpret_cast<char*>(out.segTable), out.nSegs);
    if (f.gcount() != out.nSegs) return false;

    int64_t dataLen = 0;
    for (int i = 0; i < out.nSegs; ++i) dataLen += out.segTable[i];
    out.dataStart = offset + 27 + out.nSegs;
    out.dataLength = dataLen;
    return out.dataStart + out.dataLength <= fileSize;
}

AudioPayload locateOgg(std::ifstream& f, int64_t fileSize) {
    OggPageInfo p0;
    if (!readOggPage(f, 0, fileSize, p0)) return {0, fileSize, false};
    if (p0.dataLength < 8) return {0, fileSize, false};

    f.seekg(p0.dataStart);
    uint8_t firstPacket[8];
    f.read(reinterpret_cast<char*>(firstPacket), 8);
    if (f.gcount() != 8) return {0, fileSize, false};

    int headerPackets = 0;
    if (firstPacket[0] == 0x01 && std::memcmp(firstPacket + 1, "vorbis", 6) == 0) {
        headerPackets = 3;   // Vorbis
    } else if (std::memcmp(firstPacket, "OpusHead", 8) == 0) {
        headerPackets = 2;   // Opus
    } else {
        return {0, fileSize, false};
    }

    std::vector<uint8_t> audioBuf;
    int packetIndex = 0;
    int64_t offset = 0;

    while (offset < fileSize) {
        OggPageInfo page;
        if (!readOggPage(f, offset, fileSize, page)) break;

        if (page.dataLength > 0) {
            std::vector<uint8_t> pageData(static_cast<size_t>(page.dataLength));
            f.seekg(page.dataStart);
            f.read(reinterpret_cast<char*>(pageData.data()),
                   static_cast<std::streamsize>(page.dataLength));
            if (f.gcount() != static_cast<std::streamsize>(page.dataLength)) break;

            int64_t cursor = 0;
            for (int i = 0; i < page.nSegs; ++i) {
                const int segLen = page.segTable[i];
                if (packetIndex >= headerPackets && segLen > 0) {
                    audioBuf.insert(audioBuf.end(),
                                    pageData.begin() + cursor,
                                    pageData.begin() + cursor + segLen);
                }
                cursor += segLen;
                if (segLen < 255) {
                    packetIndex++;
                }
            }
        }

        int64_t nextOffset = page.dataStart + page.dataLength;
        if (nextOffset <= offset) break;
        offset = nextOffset;
    }

    if (audioBuf.empty()) return {0, fileSize, false};

    AudioPayload result;
    result.parsed = true;
    result.length = static_cast<int64_t>(audioBuf.size());
    result.buffer = std::move(audioBuf);
    return result;
}

// ---------- WAV (RIFF/WAVE) / AIFF ----------

AudioPayload locateWav(std::ifstream& f, int64_t fileSize) {
    if (fileSize < 12) return {0, fileSize, false};
    uint8_t hdr[12];
    f.seekg(0);
    f.read(reinterpret_cast<char*>(hdr), 12);
    if (f.gcount() != 12 || std::memcmp(hdr, "RIFF", 4) != 0 || std::memcmp(hdr + 8, "WAVE", 4) != 0) {
        return {0, fileSize, false};
    }
    // RIFF chunk: 8 字节头 + size 字节负载 +（奇数 size 时 1 字节对齐填充）
    // 标签（LIST/INFO、id3 / ID3 等）都在 data chunk 外，只返回首个有效 data chunk 的音频载荷。
    int64_t pos = 12;
    while (pos + 8 <= fileSize) {
        uint8_t ch[8];
        f.seekg(pos);
        f.read(reinterpret_cast<char*>(ch), 8);
        if (f.gcount() != 8) return {0, fileSize, false};
        const uint64_t sz = readLE32(ch + 4);
        const uint64_t payloadStart = static_cast<uint64_t>(pos) + 8;
        if (std::memcmp(ch, "data", 4) == 0) {
            if (sz == 0 || payloadStart + sz > static_cast<uint64_t>(fileSize)) {
                return {0, fileSize, false};
            }
            return {static_cast<int64_t>(payloadStart), static_cast<int64_t>(sz), true};
        }
        if (payloadStart + sz + (sz & 1u) > static_cast<uint64_t>(fileSize)) break;
        pos += 8 + static_cast<int64_t>(sz) + static_cast<int64_t>(sz & 1u);
    }
    return {0, fileSize, false};
}

AudioPayload locateAiff(std::ifstream& f, int64_t fileSize) {
    if (fileSize < 12) return {0, fileSize, false};
    uint8_t hdr[12];
    f.seekg(0);
    f.read(reinterpret_cast<char*>(hdr), 12);
    if (f.gcount() != 12 || std::memcmp(hdr, "FORM", 4) != 0 ||
        (std::memcmp(hdr + 8, "AIFF", 4) != 0 && std::memcmp(hdr + 8, "AIFC", 4) != 0)) {
        return {0, fileSize, false};
    }
    // AIFF chunk: 4 字节 id + 4 字节大端 size + 负载 +（奇数 size 时 1 字节填充）。
    // SSND 负载前 8 字节是 offset(大端 4) + blockSize(大端 4)，其后才是 PCM 音频。
    int64_t pos = 12;
    while (pos + 8 <= fileSize) {
        uint8_t ch[8];
        f.seekg(pos);
        f.read(reinterpret_cast<char*>(ch), 8);
        if (f.gcount() != 8) return {0, fileSize, false};
        const uint64_t sz = readBE32(ch + 4);
        const uint64_t payloadStart = static_cast<uint64_t>(pos) + 8;
        if (std::memcmp(ch, "SSND", 4) == 0) {
            if (sz <= 8 || payloadStart + sz > static_cast<uint64_t>(fileSize)) {
                return {0, fileSize, false};
            }
            uint8_t ssnd[8];
            f.seekg(static_cast<std::streamoff>(payloadStart));
            f.read(reinterpret_cast<char*>(ssnd), 8);
            if (f.gcount() != 8) return {0, fileSize, false};
            const uint64_t dataOffset = readBE32(ssnd);
            if (8 + dataOffset >= sz) return {0, fileSize, false};
            const uint64_t dataStart = payloadStart + 8 + dataOffset;
            const uint64_t dataLen = sz - 8 - dataOffset;
            return {static_cast<int64_t>(dataStart), static_cast<int64_t>(dataLen), true};
        }
        if (payloadStart + sz + (sz & 1u) > static_cast<uint64_t>(fileSize)) break;
        pos += 8 + static_cast<int64_t>(sz) + static_cast<int64_t>(sz & 1u);
    }
    return {0, fileSize, false};
}

// ---------- 分发 ----------

AudioPayload locateByExt(std::ifstream& f, int64_t fileSize, const std::string& ext) {
    // MP3 家族 + APE/WavPack
    if (ext == "mp3" || ext == "mp2" || ext == "aac" || ext == "ape" || ext == "wv") {
        return locateId3Mp3(f, fileSize);
    }
    if (ext == "flac") return locateFlac(f, fileSize);
    if (ext == "m4a" || ext == "mp4") return locateMp4(f, fileSize);
    if (ext == "ogg" || ext == "oga" || ext == "opus" || ext == "spx") return locateOgg(f, fileSize);
    if (ext == "wav") return locateWav(f, fileSize);
    if (ext == "aiff" || ext == "aif" || ext == "aifc") return locateAiff(f, fileSize);
    // wma / asf / mpc —— 暂不做剥标签，退化到整文件头尾
    return {0, fileSize, false};
}

} // namespace

bool forEachOggAudioChunk(const std::string& utf8Path,
                          int64_t fileSize,
                          const std::function<bool(const uint8_t* data, size_t len)>& consume,
                          int64_t& outTotalBytes) {
    outTotalBytes = 0;
    if (fileSize <= 0 || !consume) return false;

    const std::string ext = extensionOf(utf8Path);
    if (ext != "ogg" && ext != "oga" && ext != "opus" && ext != "spx") return false;

    auto path = makePath(utf8Path);
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;

    OggPageInfo p0;
    if (!readOggPage(f, 0, fileSize, p0)) return false;
    if (p0.dataLength < 8) return false;

    f.seekg(p0.dataStart);
    uint8_t firstPacket[8];
    f.read(reinterpret_cast<char*>(firstPacket), 8);
    if (f.gcount() != 8) return false;

    int headerPackets = 0;
    if (firstPacket[0] == 0x01 && std::memcmp(firstPacket + 1, "vorbis", 6) == 0) {
        headerPackets = 3;   // Vorbis
    } else if (std::memcmp(firstPacket, "OpusHead", 8) == 0) {
        headerPackets = 2;   // Opus
    } else {
        return false;
    }

    int packetIndex = 0;
    int64_t total = 0;
    int64_t offset = 0;
    bool aborted = false;

    while (offset < fileSize) {
        OggPageInfo page;
        if (!readOggPage(f, offset, fileSize, page)) break;

        if (page.dataLength > 0) {
            std::vector<uint8_t> pageData(static_cast<size_t>(page.dataLength));
            f.seekg(page.dataStart);
            f.read(reinterpret_cast<char*>(pageData.data()),
                   static_cast<std::streamsize>(page.dataLength));
            if (f.gcount() != static_cast<std::streamsize>(page.dataLength)) break;

            int64_t cursor = 0;
            for (int i = 0; i < page.nSegs; ++i) {
                const int segLen = page.segTable[i];
                if (packetIndex >= headerPackets && segLen > 0) {
                    if (!consume(pageData.data() + cursor, static_cast<size_t>(segLen))) {
                        aborted = true;
                        break;
                    }
                    total += segLen;
                }
                cursor += segLen;
                if (segLen < 255) packetIndex++;
            }
            if (aborted) break;
        }

        int64_t nextOffset = page.dataStart + page.dataLength;
        if (nextOffset <= offset) break;
        offset = nextOffset;
    }

    outTotalBytes = total;
    return !aborted && total > 0;
}

AudioPayload locateAudioPayload(const std::string& utf8Path, int64_t fileSize) {
    if (fileSize <= 0) return {0, fileSize, false};

    auto path = makePath(utf8Path);
    std::ifstream f(path, std::ios::binary);
    if (!f) return {0, fileSize, false};

    std::string ext = extensionOf(utf8Path);
    return locateByExt(f, fileSize, ext);
}

} // namespace core::library