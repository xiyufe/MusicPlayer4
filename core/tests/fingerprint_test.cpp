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

} // namespace

TEST_CASE("computeFingerprint: same file gives same hash") {
    std::vector<uint8_t> content(1024);
    for (size_t i = 0; i < content.size(); ++i)
        content[i] = static_cast<uint8_t>(i);

    auto p = makeTempFile("fp_test_same.bin", content);
    auto h1 = computeFingerprint(p);
    auto h2 = computeFingerprint(p);

    CHECK(h1.size() == 64);
    CHECK(h1 == h2);

    removeTempFile(p);
}

TEST_CASE("computeFingerprint: different content gives different hash") {
    auto p1 = makeTempFile("fp_test_a.bin", std::vector<uint8_t>(1024, 0xAA));
    auto p2 = makeTempFile("fp_test_b.bin", std::vector<uint8_t>(1024, 0xBB));

    auto h1 = computeFingerprint(p1);
    auto h2 = computeFingerprint(p2);

    CHECK(h1.size() == 64);
    CHECK(h2.size() == 64);
    CHECK(h1 != h2);

    removeTempFile(p1);
    removeTempFile(p2);
}

TEST_CASE("computeFingerprint: mutating middle bytes does not change hash") {
    // 简化版指纹只读头尾 256 KiB —— 中间修改不影响指纹
    std::vector<uint8_t> content(600 * 1024, 0x42);
    auto p1 = makeTempFile("fp_test_mid1.bin", content);
    auto h1 = computeFingerprint(p1);

    content[300 * 1024] ^= 0xFF;   // 改中间一个字节
    auto p2 = makeTempFile("fp_test_mid2.bin", content);
    auto h2 = computeFingerprint(p2);

    CHECK(h1 == h2);

    removeTempFile(p1);
    removeTempFile(p2);
}

TEST_CASE("computeFingerprint: changing head byte changes hash") {
    std::vector<uint8_t> content(1024, 0x42);
    auto p1 = makeTempFile("fp_test_head1.bin", content);
    auto h1 = computeFingerprint(p1);

    content[0] ^= 0xFF;
    auto p2 = makeTempFile("fp_test_head2.bin", content);
    auto h2 = computeFingerprint(p2);

    CHECK(h1 != h2);

    removeTempFile(p1);
    removeTempFile(p2);
}

TEST_CASE("computeFingerprint: changing tail byte changes hash") {
    std::vector<uint8_t> content(1024, 0x42);
    auto p1 = makeTempFile("fp_test_tail1.bin", content);
    auto h1 = computeFingerprint(p1);

    content.back() ^= 0xFF;
    auto p2 = makeTempFile("fp_test_tail2.bin", content);
    auto h2 = computeFingerprint(p2);

    CHECK(h1 != h2);

    removeTempFile(p1);
    removeTempFile(p2);
}

TEST_CASE("computeFingerprint: different size gives different hash") {
    std::vector<uint8_t> content(1024, 0x42);
    auto p1 = makeTempFile("fp_test_size1.bin", content);
    auto h1 = computeFingerprint(p1);

    content.push_back(0x42);   // 多一个字节
    auto p2 = makeTempFile("fp_test_size2.bin", content);
    auto h2 = computeFingerprint(p2);

    CHECK(h1 != h2);

    removeTempFile(p1);
    removeTempFile(p2);
}

TEST_CASE("computeFingerprint: small file (< 256 KiB) works") {
    // first 256K 和 last 256K 都是整个文件，重叠内容被 update 两次
    std::vector<uint8_t> content(1000, 0x42);
    auto p = makeTempFile("fp_test_small.bin", content);
    auto h = computeFingerprint(p);
    CHECK(h.size() == 64);
    removeTempFile(p);
}

TEST_CASE("computeFingerprint: empty file works") {
    auto p = makeTempFile("fp_test_empty.bin", {});
    auto h = computeFingerprint(p);
    CHECK(h.size() == 64);
    removeTempFile(p);
}

TEST_CASE("computeFingerprint: nonexistent file returns empty string") {
    auto h = computeFingerprint("Z:/definitely/not/a/file.bin");
    CHECK(h.empty());
}