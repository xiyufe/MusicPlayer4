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

    AudioPayload payload = locateAudioPayload(utf8Path, static_cast<int64_t>(fileSize));
    if (!payload.parsed) {
        payload.offset = 0;
        payload.length = static_cast<int64_t>(fileSize);
        out.version = 1;
    } else {
        out.version = 2;
    }

    AVSHA* sha = av_sha_alloc();
    if (!sha) {
        std::fprintf(stderr, "computeFingerprint: av_sha_alloc failed\n");
        out.version = 1;
        return out;
    }
    if (av_sha_init(sha, 256) < 0) {
        std::fprintf(stderr, "computeFingerprint: av_sha_init failed\n");
        av_free(sha);
        out.version = 1;
        return out;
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
        // Buffer 路径（OGG 等）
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
            out.version = 1;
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