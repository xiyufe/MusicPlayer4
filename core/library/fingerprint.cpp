#include "fingerprint.h"
#include "container.h"

extern "C" {
#include <libavutil/sha.h>
#include <libavutil/mem.h>
}

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

namespace core::library {

namespace {

constexpr int64_t kChunkSize = 256 * 1024;

std::string toHex(const uint8_t* data, size_t len) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.resize(len * 2);
    for (size_t i = 0; i < len; ++i) {
        out[i * 2]     = kHex[(data[i] >> 4) & 0xF];
        out[i * 2 + 1] = kHex[data[i] & 0xF];
    }
    return out;
}

std::filesystem::path makePath(const std::string& utf8) {
    return std::filesystem::path(std::u8string(
        reinterpret_cast<const char8_t*>(utf8.data()), utf8.size()));
}

} // namespace

FingerprintResult computeFingerprint(const std::string& utf8Path) {
    FingerprintResult out;
    auto path = makePath(utf8Path);

    std::error_code ec;
    auto fileSize = std::filesystem::file_size(path, ec);
    if (ec) {
        std::fprintf(stderr, "computeFingerprint: stat failed: %s (%s)\n",
                     ec.message().c_str(), utf8Path.c_str());
        return out;
    }

    AVSHA* sha = av_sha_alloc();
    if (!sha) {
        std::fprintf(stderr, "computeFingerprint: av_sha_alloc failed\n");
        return out;
    }
    if (av_sha_init(sha, 256) < 0) {
        std::fprintf(stderr, "computeFingerprint: av_sha_init failed\n");
        av_free(sha);
        return out;
    }

    // 1) OGG / Opus：流式收集「头 256 KiB」与「尾 256 KiB 环形窗口」，
    //    内存固定 ~512 KiB + 单页缓冲（<= 65 KB），不随曲长增长；指纹公式不变。
    {
        int64_t totalAudio = 0;
        size_t headFilled = 0;
        std::vector<uint8_t> headBuf(static_cast<size_t>(kChunkSize));
        std::vector<uint8_t> ring(static_cast<size_t>(kChunkSize));
        size_t ringPos = 0;

        const bool oggOk = forEachOggAudioChunk(
            utf8Path, static_cast<int64_t>(fileSize),
            [&](const uint8_t* data, size_t len) {
                // 填充前 256 KiB head 窗口
                if (headFilled < headBuf.size()) {
                    const size_t take = std::min(headBuf.size() - headFilled, len);
                    std::memcpy(headBuf.data() + headFilled, data, take);
                    headFilled += take;
                    data += take;
                    len -= take;
                }
                // 剩余字节写入尾部环形窗口
                while (len > 0) {
                    const size_t space = ring.size() - ringPos;
                    const size_t take = std::min(space, len);
                    std::memcpy(ring.data() + ringPos, data, take);
                    ringPos = (ringPos + take) % ring.size();
                    data += take;
                    len -= take;
                }
                return true;
            },
            totalAudio);

        if (oggOk) {
            uint8_t sizeBytes[8];
            const uint64_t sz = static_cast<uint64_t>(totalAudio);
            for (int i = 0; i < 8; ++i) {
                sizeBytes[i] = static_cast<uint8_t>((sz >> (8 * i)) & 0xFFu);
            }
            av_sha_update(sha, sizeBytes, 8);

            av_sha_update(sha, headBuf.data(), headFilled);
            const size_t tailLen = std::min(static_cast<size_t>(kChunkSize),
                                            static_cast<size_t>(totalAudio));
            if (totalAudio <= kChunkSize) {
                // 不足 256 KiB 时全部音频都在 headBuf 中，首尾窗口重叠部分按公式再喂一次
                av_sha_update(sha, headBuf.data(), tailLen);
            } else {
                // 超过 256 KiB 时 ring 里恰好是末尾 256 KiB（ringPos 为写指针/起点）
                const size_t tailStart = (ringPos + ring.size() - tailLen) % ring.size();
                const size_t firstPart = std::min(tailLen, ring.size() - tailStart);
                av_sha_update(sha, ring.data() + tailStart, firstPart);
                if (tailLen > firstPart) {
                    av_sha_update(sha, ring.data(), tailLen - firstPart);
                }
            }

            uint8_t digest[32];
            av_sha_final(sha, digest);
            av_free(sha);
            out.hash = toHex(digest, 32);
            return out;
        }
    }

    // 2) 非 OGG（或 OGG 退化整文件）：按文件区间 seek 读头尾，不把音频整块读入内存。
    AudioPayload payload = locateAudioPayload(utf8Path, static_cast<int64_t>(fileSize));
    if (!payload.parsed) {
        payload.offset = 0;
        payload.length = static_cast<int64_t>(fileSize);
    }

    // 1. 8 字节 LE 的 payload.length
    uint8_t sizeBytes[8];
    const uint64_t sz = static_cast<uint64_t>(payload.length);
    for (int i = 0; i < 8; ++i) {
        sizeBytes[i] = static_cast<uint8_t>((sz >> (8 * i)) & 0xFFu);
    }
    av_sha_update(sha, sizeBytes, 8);

    // 2. head 256 KiB + tail 256 KiB
    if (!payload.buffer.empty()) {
        const size_t total = payload.buffer.size();
        const size_t headLen = std::min<size_t>(
            static_cast<size_t>(kChunkSize), total);
        av_sha_update(sha, payload.buffer.data(), headLen);

        const size_t tailLen = std::min<size_t>(
            static_cast<size_t>(kChunkSize), total);
        if (tailLen > 0) {
            av_sha_update(sha, payload.buffer.data() + (total - tailLen), tailLen);
        }
    } else {
        // File 路径（MP3 / FLAC / MP4 / 退化）
        std::ifstream f(path, std::ios::binary);
        if (!f) {
            std::fprintf(stderr, "computeFingerprint: cannot open %s\n", utf8Path.c_str());
            av_free(sha);
            return out;
        }

        std::vector<uint8_t> buf(static_cast<size_t>(kChunkSize));

        const int64_t toRead = std::min<int64_t>(kChunkSize, payload.length);
        if (toRead > 0) {
            f.seekg(payload.offset);
            f.read(reinterpret_cast<char*>(buf.data()),
                   static_cast<std::streamsize>(toRead));
            if (f.gcount() > 0) {
                av_sha_update(sha, buf.data(), static_cast<size_t>(f.gcount()));
            }
        }

        if (toRead > 0) {
            const int64_t tailOffset = payload.offset + payload.length - toRead;
            f.seekg(tailOffset);
            f.read(reinterpret_cast<char*>(buf.data()),
                   static_cast<std::streamsize>(toRead));
            if (f.gcount() > 0) {
                av_sha_update(sha, buf.data(), static_cast<size_t>(f.gcount()));
            }
        }
    }

    uint8_t digest[32];
    av_sha_final(sha, digest);
    av_free(sha);

    out.hash = toHex(digest, 32);
    return out;
}

} // namespace core::library