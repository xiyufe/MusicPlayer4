#include <doctest.h>

#include "library/fingerprint.h"

#include <cstdint>
#include <filesystem>
#include <fstream>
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
    CHECK(r1.version == 1);   // .bin 未知扩展名 -> 退化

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
    CHECK(r.version == 1);
}

// ---------- v2: 剥标签测试 ----------

TEST_CASE("fingerprint v2: MP3 with different ID3v2 length has same hash") {
    std::string s = dataFile("id3_short.mp3");
    std::string l = dataFile("id3_long.mp3");
    if (s.empty() || l.empty()) { MESSAGE("skip: id3 test data missing"); return; }

    auto rs = computeFingerprint(s);
    auto rl = computeFingerprint(l);

    CHECK(rs.version == 2);
    CHECK(rl.version == 2);
    CHECK(rs.hash.size() == 64);
    CHECK(rl.hash.size() == 64);
    CHECK(rs.hash == rl.hash);   // 只改标签、音频相同 → 指纹相同
}

TEST_CASE("fingerprint v2: FLAC with different Vorbis comment has same hash") {
    std::string s = dataFile("flac_short.flac");
    std::string l = dataFile("flac_long.flac");
    if (s.empty() || l.empty()) { MESSAGE("skip: flac test data missing"); return; }

    auto rs = computeFingerprint(s);
    auto rl = computeFingerprint(l);

    CHECK(rs.version == 2);
    CHECK(rl.version == 2);
    CHECK(rs.hash == rl.hash);
}

TEST_CASE("fingerprint v2: M4A with different metadata has same hash") {
    std::string s = dataFile("m4a_short.m4a");
    std::string l = dataFile("m4a_long.m4a");
    if (s.empty() || l.empty()) { MESSAGE("skip: m4a test data missing"); return; }

    auto rs = computeFingerprint(s);
    auto rl = computeFingerprint(l);

    CHECK(rs.version == 2);
    CHECK(rl.version == 2);
    CHECK(rs.hash == rl.hash);
}

TEST_CASE("fingerprint v2: OGG Vorbis with different comment has same hash") {
    std::string s = dataFile("ogg_short.ogg");
    std::string l = dataFile("ogg_long.ogg");
    if (s.empty() || l.empty()) { MESSAGE("skip: ogg test data missing"); return; }

    auto rs = computeFingerprint(s);
    auto rl = computeFingerprint(l);

    CHECK(rs.version == 2);
    CHECK(rl.version == 2);
    CHECK(rs.hash.size() == 64);
    CHECK(rl.hash.size() == 64);
    CHECK(rs.hash == rl.hash);
}