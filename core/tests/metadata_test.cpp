#include <doctest.h>

#include "library/metadata.h"

#include <cstdio>
#include <filesystem>
#include <string>

using namespace core::library;
namespace fs = std::filesystem;

namespace {

// 测试资源目录：core/tests/data/
// 其中应至少包含：
//   tagged.mp3   — 带完整 ID3v2 标签的测试文件
//   untagged.mp3 — 无标签的 MP3
//   tagged.flac  — 带 Vorbis comment 的 FLAC
// 如果不存在，相关用例会被 SKIP（看下面的 SKIP 判断）。
std::string dataPath(const char* name) {
    fs::path p = fs::path("core") / "tests" / "data" / name;
    if (!fs::exists(p)) return "";
    auto u8 = p.u8string();
    return std::string(u8.begin(), u8.end());
}

} // namespace

TEST_CASE("readMetadata: nonexistent file returns false") {
    TrackMetadata m;
    CHECK_FALSE(readMetadata("Z:/definitely/not/a/file.mp3", m));
}

TEST_CASE("readMetadata: tagged MP3 fills all fields") {
    std::string p = dataPath("tagged.mp3");
    if (p.empty()) {
        MESSAGE("skip: core/tests/data/tagged.mp3 not found");
        return;
    }

    TrackMetadata m;
    REQUIRE(readMetadata(p, m));

    CHECK(m.title    == "Test Title");
    REQUIRE(m.artists.size() == 1);
    CHECK(m.artists[0] == "Test Artist");
    CHECK(m.album    == "Test Album");
    REQUIRE(m.genres.size() >= 1);
    CHECK(m.genres[0] == "Rock");
    CHECK(m.track_no == 3);
    CHECK(m.disc_no  == 1);
    CHECK(m.year     == 2024);
    CHECK(m.codec    == "mp3");
    CHECK(m.sample_rate == 44100);
    CHECK(m.channels == 2);
    CHECK(m.duration_ms > 0);
    CHECK(m.bitrate > 0);
}

TEST_CASE("readMetadata: untagged MP3 uses fallbacks") {
    std::string p = dataPath("untagged.mp3");
    if (p.empty()) {
        MESSAGE("skip: core/tests/data/untagged.mp3 not found");
        return;
    }

    TrackMetadata m;
    REQUIRE(readMetadata(p, m));

    // 兜底：title = 文件名去扩展名
    CHECK(m.title  == "untagged");
    REQUIRE(m.artists.size() == 1);
    CHECK(m.artists[0] == "未知艺术家");
    CHECK(m.album  == "未知专辑");
    CHECK(m.codec  == "mp3");
    CHECK(m.duration_ms > 0);
}

TEST_CASE("readMetadata: tagged FLAC fills fields") {
    std::string p = dataPath("tagged.flac");
    if (p.empty()) {
        MESSAGE("skip: core/tests/data/tagged.flac not found");
        return;
    }

    TrackMetadata m;
    REQUIRE(readMetadata(p, m));

    CHECK(m.title  == "Test Title");
    REQUIRE(m.artists.size() == 1);
    CHECK(m.artists[0] == "Test Artist");
    CHECK(m.album  == "Test Album");
    CHECK(m.codec  == "flac");
    CHECK(m.sample_rate > 0);
    CHECK(m.channels > 0);
    CHECK(m.duration_ms > 0);
}

TEST_CASE("readMetadata: multi-artist string is split") {
    std::string p = dataPath("multi_artist.mp3");
    if (p.empty()) { MESSAGE("skip"); return; }

    TrackMetadata m;
    REQUIRE(readMetadata(p, m));
    REQUIRE(m.artists.size() == 2);
    CHECK(m.artists[0] == "Artist A");
    CHECK(m.artists[1] == "Artist B");
}

TEST_CASE("readMetadata: multi-genre string is split") {
    std::string p = dataPath("multi_genre.mp3");
    if (p.empty()) { MESSAGE("skip"); return; }

    TrackMetadata m;
    REQUIRE(readMetadata(p, m));
    REQUIRE(m.genres.size() == 3);
    CHECK(m.genres[0] == "Rock");
    CHECK(m.genres[1] == "Pop");
    CHECK(m.genres[2] == "Jazz");
}

TEST_CASE("readMetadata: M4A distinguishes AAC from ALAC") {
    std::string aacPath = dataPath("aac.m4a");
    std::string alacPath = dataPath("alac.m4a");
    if (aacPath.empty() || alacPath.empty()) { MESSAGE("skip: m4a test data missing"); return; }

    TrackMetadata m;
    REQUIRE(readMetadata(aacPath, m));
    CHECK(m.codec == "aac");
    CHECK(m.title == "AAC Test");
    CHECK(m.duration_ms > 0);

    TrackMetadata m2;
    REQUIRE(readMetadata(alacPath, m2));
    CHECK(m2.codec == "alac");
    CHECK(m2.title == "ALAC Test");
    CHECK(m2.duration_ms > 0);
}

TEST_CASE("readMetadata: OGG container codec detection") {
    // Vorbis — 用已有的 ogg_short.ogg
    std::string vorbisPath = dataPath("ogg_short.ogg");
    if (!vorbisPath.empty()) {
        TrackMetadata m;
        REQUIRE(readMetadata(vorbisPath, m));
        CHECK(m.codec == "vorbis");
    }

    // Opus
    std::string opusPath = dataPath("opus_test.opus");
    if (!opusPath.empty()) {
        TrackMetadata m;
        REQUIRE(readMetadata(opusPath, m));
        CHECK(m.codec == "opus");
    }
}