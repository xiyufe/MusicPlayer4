#include "library/container.h"
#include <doctest.h>

#include "library/fingerprint.h"

extern "C" {
#include <libavutil/sha.h>
#include <libavutil/mem.h>
}

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <cstring>
#include <string>
#include <vector>

using namespace core::library;
namespace fs = std::filesystem;

namespace {

std::string makeTempFile(const char* name, const std::vector<uint8_t>& content) {
    auto p = fs::temp_directory_path() / name;
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    if (!content.empty()) {
        f.write(reinterpret_cast<const char*>(content.data()),
                static_cast<std::streamsize>(content.size()));
    }
    f.close();
    auto u8 = p.u8string();
    return std::string(u8.begin(), u8.end());
}

void removeTempFile(const std::string& utf8Path) {
    std::error_code ec;
    fs::remove(fs::path(std::u8string(
        reinterpret_cast<const char8_t*>(utf8Path.data()),
        utf8Path.size())), ec);
}

std::string dataFile(const char* name) {
    fs::path p = fs::path("core") / "tests" / "data" / name;
    if (!fs::exists(p)) return "";
    auto u8 = p.u8string();
    return std::string(u8.begin(), u8.end());
}

} // namespace

TEST_CASE("computeFingerprint: same file gives same hash") {
    std::vector<uint8_t> content(1024);
    for (size_t i = 0; i < content.size(); ++i)
        content[i] = static_cast<uint8_t>(i);

    auto p = makeTempFile("fp_test_same.bin", content);
    auto r1 = computeFingerprint(p);
    auto r2 = computeFingerprint(p);

    CHECK(r1.hash.size() == 64);
    CHECK(r1.hash == r2.hash);

    removeTempFile(p);
}

TEST_CASE("computeFingerprint: different content gives different hash") {
    auto p1 = makeTempFile("fp_test_a.bin", std::vector<uint8_t>(1024, 0xAA));
    auto p2 = makeTempFile("fp_test_b.bin", std::vector<uint8_t>(1024, 0xBB));

    auto r1 = computeFingerprint(p1);
    auto r2 = computeFingerprint(p2);

    CHECK(r1.hash.size() == 64);
    CHECK(r2.hash.size() == 64);
    CHECK(r1.hash != r2.hash);

    removeTempFile(p1);
    removeTempFile(p2);
}

TEST_CASE("computeFingerprint: mutating middle bytes does not change hash") {
    std::vector<uint8_t> content(600 * 1024, 0x42);
    auto p1 = makeTempFile("fp_test_mid1.bin", content);
    auto r1 = computeFingerprint(p1);

    content[300 * 1024] ^= 0xFF;
    auto p2 = makeTempFile("fp_test_mid2.bin", content);
    auto r2 = computeFingerprint(p2);

    CHECK(r1.hash == r2.hash);

    removeTempFile(p1);
    removeTempFile(p2);
}

TEST_CASE("computeFingerprint: changing head byte changes hash") {
    std::vector<uint8_t> content(1024, 0x42);
    auto p1 = makeTempFile("fp_test_head1.bin", content);
    auto r1 = computeFingerprint(p1);

    content[0] ^= 0xFF;
    auto p2 = makeTempFile("fp_test_head2.bin", content);
    auto r2 = computeFingerprint(p2);

    CHECK(r1.hash != r2.hash);

    removeTempFile(p1);
    removeTempFile(p2);
}

TEST_CASE("computeFingerprint: changing tail byte changes hash") {
    std::vector<uint8_t> content(1024, 0x42);
    auto p1 = makeTempFile("fp_test_tail1.bin", content);
    auto r1 = computeFingerprint(p1);

    content.back() ^= 0xFF;
    auto p2 = makeTempFile("fp_test_tail2.bin", content);
    auto r2 = computeFingerprint(p2);

    CHECK(r1.hash != r2.hash);

    removeTempFile(p1);
    removeTempFile(p2);
}

TEST_CASE("computeFingerprint: different size gives different hash") {
    std::vector<uint8_t> content(1024, 0x42);
    auto p1 = makeTempFile("fp_test_size1.bin", content);
    auto r1 = computeFingerprint(p1);

    content.push_back(0x42);
    auto p2 = makeTempFile("fp_test_size2.bin", content);
    auto r2 = computeFingerprint(p2);

    CHECK(r1.hash != r2.hash);

    removeTempFile(p1);
    removeTempFile(p2);
}

TEST_CASE("computeFingerprint: small file (< 256 KiB) works") {
    std::vector<uint8_t> content(1000, 0x42);
    auto p = makeTempFile("fp_test_small.bin", content);
    auto r = computeFingerprint(p);
    CHECK(r.hash.size() == 64);
    removeTempFile(p);
}

TEST_CASE("computeFingerprint: empty file works") {
    auto p = makeTempFile("fp_test_empty.bin", {});
    auto r = computeFingerprint(p);
    CHECK(r.hash.size() == 64);
    removeTempFile(p);
}

TEST_CASE("computeFingerprint: nonexistent file returns empty") {
    auto r = computeFingerprint("Z:/definitely/not/a/file.bin");
    CHECK(r.hash.empty());
}

// ---------- 剥标签测试 ----------

TEST_CASE("fingerprint: MP3 with different ID3v2 length has same hash") {
    std::string s = dataFile("id3_short.mp3");
    std::string l = dataFile("id3_long.mp3");
    if (s.empty() || l.empty()) { MESSAGE("skip: id3 test data missing"); return; }

    auto rs = computeFingerprint(s);
    auto rl = computeFingerprint(l);

    CHECK(rs.hash.size() == 64);
    CHECK(rl.hash.size() == 64);
    CHECK(rs.hash == rl.hash);   // 只改标签、音频相同 → 指纹相同
}

TEST_CASE("fingerprint: FLAC with different Vorbis comment has same hash") {
    std::string s = dataFile("flac_short.flac");
    std::string l = dataFile("flac_long.flac");
    if (s.empty() || l.empty()) { MESSAGE("skip: flac test data missing"); return; }

    auto rs = computeFingerprint(s);
    auto rl = computeFingerprint(l);

    CHECK(rs.hash == rl.hash);
}

TEST_CASE("fingerprint: M4A with different metadata has same hash") {
    std::string s = dataFile("m4a_short.m4a");
    std::string l = dataFile("m4a_long.m4a");
    if (s.empty() || l.empty()) { MESSAGE("skip: m4a test data missing"); return; }

    auto rs = computeFingerprint(s);
    auto rl = computeFingerprint(l);

    CHECK(rs.hash == rl.hash);
}

TEST_CASE("fingerprint: OGG Vorbis with different comment has same hash") {
    std::string s = dataFile("ogg_short.ogg");
    std::string l = dataFile("ogg_long.ogg");
    if (s.empty() || l.empty()) { MESSAGE("skip: ogg test data missing"); return; }

    auto rs = computeFingerprint(s);
    auto rl = computeFingerprint(l);

    CHECK(rs.hash.size() == 64);
    CHECK(rl.hash.size() == 64);
    CHECK(rs.hash == rl.hash);
}
namespace {

// 改动前的「先整曲重组到内存 buffer，再算 SHA-256」实现作为参照真值
std::string oldBufferReferenceFingerprint(const std::string& path) {
    std::error_code ec;
    const int64_t fileSize = static_cast<int64_t>(fs::file_size(path, ec));
    AudioPayload payload = locateAudioPayload(path, fileSize);
    if (!payload.parsed) {
        payload.offset = 0;
        payload.length = fileSize;
    }
    AVSHA* sha = av_sha_alloc();
    if (!sha || av_sha_init(sha, 256) < 0) { if (sha) av_free(sha); return ""; }

    uint8_t sizeBytes[8];
    const uint64_t sz = static_cast<uint64_t>(payload.length);
    for (int i = 0; i < 8; ++i) sizeBytes[i] = static_cast<uint8_t>((sz >> (8 * i)) & 0xFFu);
    av_sha_update(sha, sizeBytes, 8);

    const size_t kChunk = 256 * 1024;
    if (!payload.buffer.empty()) {
        const size_t total = payload.buffer.size();
        const size_t n = std::min(kChunk, total);
        av_sha_update(sha, payload.buffer.data(), n);
        av_sha_update(sha, payload.buffer.data() + (total - n), n);
    } else {
        std::ifstream f(fs::u8path(std::u8string(reinterpret_cast<const char8_t*>(path.data()), path.size())),
                        std::ios::binary);
        std::vector<uint8_t> buf(kChunk);
        const int64_t n = std::min<int64_t>(static_cast<int64_t>(kChunk), payload.length);
        if (n > 0) {
            f.seekg(payload.offset);
            f.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(n));
            if (f.gcount() > 0) av_sha_update(sha, buf.data(), static_cast<size_t>(f.gcount()));
            f.seekg(payload.offset + payload.length - n);
            f.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(n));
            if (f.gcount() > 0) av_sha_update(sha, buf.data(), static_cast<size_t>(f.gcount()));
        }
    }
    uint8_t digest[32];
    av_sha_final(sha, digest);
    av_free(sha);
    static const char* hex = "0123456789abcdef";
    std::string out(64, '0');
    for (int i = 0; i < 32; ++i) {
        out[i * 2] = hex[digest[i] >> 4];
        out[i * 2 + 1] = hex[digest[i] & 0xF];
    }
    return out;
}

void putPage(std::vector<uint8_t>& file, const std::vector<uint8_t>& payload,
             const std::vector<uint8_t>& lacing, uint32_t seq, bool continued) {
    const uint8_t hdr[27] = {
        'O', 'g', 'g', 'S', 0,
        static_cast<uint8_t>((seq == 0 ? 0x02 : 0) | (continued ? 0x01 : 0)),
        0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
        static_cast<uint8_t>(seq & 0xFF),
        static_cast<uint8_t>((seq >> 8) & 0xFF),
        0, 0, 0, 0,
        static_cast<uint8_t>(lacing.size())
    };
    file.insert(file.end(), hdr, hdr + 27);
    file.insert(file.end(), lacing.begin(), lacing.end());
    file.insert(file.end(), payload.begin(), payload.end());
}

// 把若干 packet 切成 lacing 段（每 255 字节一段，结尾补 <255 段，255 整数倍补 0 段）后分页，
// 每页最多 40 段，刻意让长 packet 跨页（含 255 满段续包）。
std::vector<uint8_t> buildOggFile(const std::vector<std::vector<uint8_t>>& packets) {
    struct Seg { size_t pktIdx; size_t off; uint8_t len; };
    std::vector<Seg> segs;
    for (size_t p = 0; p < packets.size(); ++p) {
        size_t rem = packets[p].size();
        size_t off = 0;
        while (rem >= 255) {
            segs.push_back({p, off, 255});
            off += 255;
            rem -= 255;
        }
        segs.push_back({p, off, static_cast<uint8_t>(rem)});
    }

    std::vector<uint8_t> out;
    uint32_t seq = 0;
    size_t i = 0;
    bool prevContinued = false;
    while (i < segs.size()) {
        const size_t pageEnd = std::min(segs.size(), i + 40);
        std::vector<uint8_t> payload;
        std::vector<uint8_t> lacing;
        bool firstSegOfPageContinuesPrev = (i > 0 && packets[segs[i].pktIdx].size() > 0 &&
                                            segs[i - 1].len == 255);
        for (size_t k = i; k < pageEnd; ++k) {
            const Seg& s = segs[k];
            lacing.push_back(s.len);
            const auto& pkt = packets[s.pktIdx];
            payload.insert(payload.end(), pkt.begin() + s.off, pkt.begin() + s.off + s.len);
        }
        putPage(out, payload, lacing, seq, prevContinued);
        prevContinued = (lacing.back() == 255);
        (void)firstSegOfPageContinuesPrev;
        i = pageEnd;
        ++seq;
    }
    return out;
}

std::vector<uint8_t> synthBytes(size_t n, uint32_t seed) {
    std::vector<uint8_t> v(n);
    uint32_t x = seed ? seed : 1;
    for (size_t i = 0; i < n; ++i) {
        x = x * 1664525u + 1013904223u;
        v[i] = static_cast<uint8_t>((x >> 24) & 0xFF);
    }
    return v;
}

} // namespace

TEST_CASE("fingerprint: streaming OGG/Opus hash matches previous whole-buffer formula") {
    for (const char* name : {"ogg_short.ogg", "ogg_long.ogg", "opus_test.opus"}) {
        std::string p = dataFile(name);
        if (p.empty()) { MESSAGE("missing fixture: ", name); continue; }
        const std::string fp = computeFingerprint(p).hash;
        const std::string ref = oldBufferReferenceFingerprint(p);
        CHECK(fp.size() == 64);
        CHECK_FALSE(ref.empty());
        CHECK(fp == ref);
    }
}

TEST_CASE("fingerprint: large OGG with multi-MB cross-page packets streams to identical hash") {
    const size_t kHeaderPayloadBase = 1800 * 255;  // 第 2 个头 packet 跨 9 页以上
    std::vector<std::vector<uint8_t>> audioPkts;
    size_t totalAudio = 0;
    for (int i = 0; i < 900; ++i) {
        const size_t len = 1200 + (i * 37) % 2600;
        audioPkts.push_back(synthBytes(len, 1000u + static_cast<uint32_t>(i)));
        totalAudio += len;
    }
    CHECK(totalAudio > 2 * 1024 * 1024);   // 超过 2 MiB，远大于 256 KiB 窗口

    auto makeWithComment = [&](size_t commentLen, uint32_t commentSeed) {
        std::vector<uint8_t> h0 = synthBytes(64, 7); h0[0] = 0x01;
        std::memcpy(h0.data() + 1, "vorbis", 6);
        std::vector<uint8_t> h1(commentLen, 'C');
        h1[0] = 0x03; std::memcpy(h1.data() + 1, "vorbis", 6);
        for (size_t j = 7; j < h1.size(); ++j) h1[j] = static_cast<uint8_t>((commentSeed + j * 31) & 0xFF);
        h1.back() = 0x01;   // framing bit
        std::vector<uint8_t> h2 = synthBytes(512, 11); h2[0] = 0x05;
        std::memcpy(h2.data() + 1, "vorbis", 6);

        std::vector<std::vector<uint8_t>> all{h0, h1, h2};
        all.insert(all.end(), audioPkts.begin(), audioPkts.end());
        auto bytes = buildOggFile(all);
        auto p = fs::temp_directory_path() / ("ogg_stream_big_" + std::to_string(commentLen) + ".ogg");
        std::ofstream f(p, std::ios::binary | std::ios::trunc);
        f.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        f.close();
        return p;
    };

    (void)kHeaderPayloadBase;
    auto shortPath = makeWithComment(1200, 3);
    auto longPath  = makeWithComment(1800 * 255 + 17, 99);   // 注释 > 455 KB，跨多页

    const std::string s1 = computeFingerprint(shortPath.string()).hash;
    const std::string s2 = computeFingerprint(longPath.string()).hash;
    const std::string ref1 = oldBufferReferenceFingerprint(shortPath.string());
    const std::string ref2 = oldBufferReferenceFingerprint(longPath.string());

    CHECK(s1.size() == 64);
    CHECK(s1 == ref1);   // 流式结果与旧整曲 buffer 公式逐字节一致
    CHECK(s2 == ref2);
    CHECK(s1 == s2);     // 改标签长度/内容后指纹不变

    fs::remove(shortPath);
    fs::remove(longPath);
}

namespace {

void putLE32(std::vector<uint8_t>& v, uint32_t x) {
    for (int i = 0; i < 4; ++i) v.push_back(static_cast<uint8_t>((x >> (8 * i)) & 0xFFu));
}
void putBE32(std::vector<uint8_t>& v, uint32_t x) {
    for (int i = 0; i < 4; ++i) v.push_back(static_cast<uint8_t>((x >> (24 - 8 * i)) & 0xFFu));
}
void putBytes(std::vector<uint8_t>& v, const char* s) {
    for (const char* p = s; *p; ++p) v.push_back(static_cast<uint8_t>(*p));
}
void putLE16(std::vector<uint8_t>& v, uint16_t x) {
    v.push_back(static_cast<uint8_t>(x & 0xFFu));
    v.push_back(static_cast<uint8_t>((x >> 8) & 0xFFu));
}
std::vector<uint8_t> makePcmBytes(size_t n, uint32_t seed) {
    std::vector<uint8_t> out(n);
    uint32_t x = seed;
    for (size_t i = 0; i < n; ++i) {
        x = x * 1664525u + 1013904223u;
        out[i] = static_cast<uint8_t>((x >> 16) & 0xFFu);
    }
    return out;
}
void addWavChunk(std::vector<uint8_t>& v, const char* id, const std::vector<uint8_t>& body) {
    putBytes(v, id);
    putLE32(v, static_cast<uint32_t>(body.size()));
    v.insert(v.end(), body.begin(), body.end());
    if (body.size() % 2 != 0) v.push_back(0);
}
std::vector<uint8_t> buildWav(const std::vector<uint8_t>& pcm, bool withTag) {
    std::vector<uint8_t> body;
    putBytes(body, "WAVE");
    std::vector<uint8_t> fmt;
    putLE16(fmt, 1); putLE16(fmt, 2); putLE32(fmt, 44100);
    putLE32(fmt, 176400); putLE16(fmt, 4); putLE16(fmt, 16);
    addWavChunk(body, "fmt ", fmt);
    if (withTag) addWavChunk(body, "LIST", std::vector<uint8_t>(3000, 0x54));
    addWavChunk(body, "data", pcm);
    std::vector<uint8_t> out;
    putBytes(out, "RIFF");
    putLE32(out, static_cast<uint32_t>(body.size()));
    out.insert(out.end(), body.begin(), body.end());
    return out;
}
void addAiffChunk(std::vector<uint8_t>& v, const char* id, const std::vector<uint8_t>& body) {
    putBytes(v, id);
    putBE32(v, static_cast<uint32_t>(body.size()));
    v.insert(v.end(), body.begin(), body.end());
    if (body.size() % 2 != 0) v.push_back(0);
}
std::vector<uint8_t> buildAiff(const std::vector<uint8_t>& pcm, bool withTag) {
    std::vector<uint8_t> body;
    putBytes(body, "AIFF");
    std::vector<uint8_t> comm(18, 0);
    comm[2] = 0; comm[3] = 2;
    addAiffChunk(body, "COMM", comm);
    std::vector<uint8_t> ssnd;
    putBE32(ssnd, 0); putBE32(ssnd, 0);
    ssnd.insert(ssnd.end(), pcm.begin(), pcm.end());
    addAiffChunk(body, "SSND", ssnd);
    if (withTag) addAiffChunk(body, "ID3 ", std::vector<uint8_t>(2501, 0x49));
    std::vector<uint8_t> out;
    putBytes(out, "FORM");
    putBE32(out, static_cast<uint32_t>(body.size()));
    out.insert(out.end(), body.begin(), body.end());
    return out;
}

} // namespace

TEST_CASE("locateAudioPayload / computeFingerprint: WAV and AIFF strip tag chunks") {
    const auto pcm = makePcmBytes(400 * 1024, 7u);
    const auto pcm2 = makePcmBytes(400 * 1024, 99u);

    const std::string w1 = makeTempFile("fp_wav_plain.wav", buildWav(pcm, false));
    const std::string w2 = makeTempFile("fp_wav_tagged.wav", buildWav(pcm, true));
    const std::string w3 = makeTempFile("fp_wav_other.wav", buildWav(pcm2, false));
    auto pa1 = locateAudioPayload(w1, static_cast<int64_t>(buildWav(pcm, false).size()));
    auto pa2 = locateAudioPayload(w2, static_cast<int64_t>(buildWav(pcm, true).size()));
    REQUIRE(pa1.parsed);
    REQUIRE(pa2.parsed);
    CHECK(pa1.length == static_cast<int64_t>(pcm.size()));
    CHECK(pa2.length == static_cast<int64_t>(pcm.size()));
    CHECK(computeFingerprint(w1).hash == computeFingerprint(w2).hash);
    CHECK(computeFingerprint(w1).hash != computeFingerprint(w3).hash);

    const std::string a1 = makeTempFile("fp_aiff_plain.aiff", buildAiff(pcm, false));
    const std::string a2 = makeTempFile("fp_aiff_tagged.aif", buildAiff(pcm, true));
    auto pb1 = locateAudioPayload(a1, static_cast<int64_t>(buildAiff(pcm, false).size()));
    auto pb2 = locateAudioPayload(a2, static_cast<int64_t>(buildAiff(pcm, true).size()));
    REQUIRE(pb1.parsed);
    REQUIRE(pb2.parsed);
    CHECK(pb1.length == static_cast<int64_t>(pcm.size()));
    CHECK(pb2.length == static_cast<int64_t>(pcm.size()));
    CHECK(computeFingerprint(a1).hash == computeFingerprint(a2).hash);

    removeTempFile(w1); removeTempFile(w2); removeTempFile(w3);
    removeTempFile(a1); removeTempFile(a2);
}
