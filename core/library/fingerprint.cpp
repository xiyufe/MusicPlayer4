#include "fingerprint.h"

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

constexpr size_t kChunkSize = 256 * 1024;   // 256 KiB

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

std::string computeFingerprint(const std::string& utf8Path) {
    auto path = makePath(utf8Path);

    std::error_code ec;
    auto fileSize = std::filesystem::file_size(path, ec);
    if (ec) {
        std::fprintf(stderr, "computeFingerprint: stat failed: %s (%s)\n",
                     ec.message().c_str(), utf8Path.c_str());
        return "";
    }

    std::ifstream f(path, std::ios::binary);
    if (!f) {
        std::fprintf(stderr, "computeFingerprint: cannot open %s\n", utf8Path.c_str());
        return "";
    }

    AVSHA* sha = av_sha_alloc();
    if (!sha) {
        std::fprintf(stderr, "computeFingerprint: av_sha_alloc failed\n");
        return "";
    }
    if (av_sha_init(sha, 256) < 0) {
        std::fprintf(stderr, "computeFingerprint: av_sha_init failed\n");
        av_free(sha);
        return "";
    }

    // 1. 8 字节 little-endian 的 file_size
    uint8_t sizeBytes[8];
    const uint64_t sz = static_cast<uint64_t>(fileSize);
    for (int i = 0; i < 8; ++i) {
        sizeBytes[i] = static_cast<uint8_t>((sz >> (8 * i)) & 0xFFu);
    }
    av_sha_update(sha, sizeBytes, 8);

    // 2. first 256 KiB
    std::vector<uint8_t> buf(kChunkSize);
    {
        const size_t toRead = static_cast<size_t>(
            std::min<uint64_t>(kChunkSize, fileSize));
        f.seekg(0, std::ios::beg);
        f.read(reinterpret_cast<char*>(buf.data()),
               static_cast<std::streamsize>(toRead));
        if (f.gcount() > 0) {
            av_sha_update(sha, buf.data(), static_cast<size_t>(f.gcount()));
        }
    }

    // 3. last 256 KiB
    {
        const size_t toRead = static_cast<size_t>(
            std::min<uint64_t>(kChunkSize, fileSize));
        const std::streamoff offset =
            static_cast<std::streamoff>(fileSize) -
            static_cast<std::streamoff>(toRead);
        f.seekg(offset, std::ios::beg);
        f.read(reinterpret_cast<char*>(buf.data()),
               static_cast<std::streamsize>(toRead));
        if (f.gcount() > 0) {
            av_sha_update(sha, buf.data(), static_cast<size_t>(f.gcount()));
        }
    }

    uint8_t digest[32];
    av_sha_final(sha, digest);
    av_free(sha);

    return toHex(digest, 32);
}

} // namespace core::library