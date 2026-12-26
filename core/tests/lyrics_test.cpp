#include "doctest.h"
#include "lyrics.h"
#include "metadata.h"
#include "path_utils.h"

#include <fileref.h>
#include <mpeg/mpegfile.h>
#include <tag.h>
#include <tpropertymap.h>
#include <tstringlist.h>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

using namespace core::library;
namespace fs = std::filesystem;

namespace {

std::vector<uint8_t> bytesOf(const std::string& s) {
    return std::vector<uint8_t>(s.begin(), s.end());
}

std::string dataFilePath(const std::string& name) {
    for (const char* dir : {"core/tests/data/", "../core/tests/data/"}) {
        fs::path p = pathFromUtf8(std::string(dir) + name);
        if (fs::exists(p)) return pathToUtf8(fs::absolute(p));
    }
    return "";
}

void writeBytes(const fs::path& p, const std::vector<uint8_t>& b) {
    std::ofstream out(p, std::ios::binary);
    out.write(reinterpret_cast<const char*>(b.data()), static_cast<std::streamsize>(b.size()));
}

} // namespace

TEST_CASE("decodeLrcBytes stage 1: BOM and strict UTF-8") {
    std::string out, enc;
    // 纯 ASCII / UTF-8 无 BOM
    std::string utf8Txt = "[ti:标题]\r\n[00:01.00]你好";
    REQUIRE(decodeLrcBytes(bytesOf(utf8Txt), out, &enc));
    CHECK(enc == "UTF-8");
    CHECK(out == "[ti:标题]\n[00:01.00]你好");

    // UTF-8 BOM
    auto u8bom = bytesOf(std::string("\xEF\xBB\xBF") + utf8Txt);
    REQUIRE(decodeLrcBytes(u8bom, out, &enc));
    CHECK(enc == "UTF-8");
    CHECK(out == "[ti:标题]\n[00:01.00]你好");

    // UTF-16LE BOM: "[ti:中]\n" -> 005B 0074 0069 003A 4E2D 005D 000A
    std::vector<uint8_t> u16le = {0xFF, 0xFE, 0x5B,0x00, 0x74,0x00, 0x69,0x00, 0x3A,0x00,
                                  0x2D,0x4E, 0x5D,0x00, 0x0A,0x00};
    REQUIRE(decodeLrcBytes(u16le, out, &enc));
    CHECK(enc == "UTF-16LE");
    CHECK(out == "[ti:中]\n");

    // UTF-16BE BOM
    std::vector<uint8_t> u16be = {0xFE, 0xFF, 0x00,0x5B, 0x00,0x74, 0x00,0x69, 0x00,0x3A,
                                  0x4E,0x2D, 0x00,0x5D, 0x00,0x0A};
    REQUIRE(decodeLrcBytes(u16be, out, &enc));
    CHECK(enc == "UTF-16BE");
    CHECK(out == "[ti:中]\n");
}

TEST_CASE("decodeLrcBytes stage 2: candidate scoring GB18030 / Shift-JIS / CP1252 / Latin-1") {
    std::string out, enc;

    // GBK 中文 LRC：中文歌 = D6 D0 CE C4 B8 E8（多行带时间戳）
    std::vector<uint8_t> gbk = {'[','0','0',':','0','1','.','0','0',']',
                                0xD6, 0xD0, 0xCE, 0xC4, 0xB8, 0xE8, '\r', '\n',
                                '[','0','0',':','0','2','.','0','0',']',
                                0xD6, 0xD0, 0xCE, 0xC4, '\n'};
    REQUIRE(decodeLrcBytes(gbk, out, &enc));
    CHECK(enc == "GB18030");
    CHECK(out == "[00:01.00]中文歌\n[00:02.00]中文\n");

    // Shift-JIS 日文假名 LRC：あいう = 82 A0 82 A2 82 A4（假名多 → 分给 Shift-JIS 而非 GB18030）
    std::vector<uint8_t> sjis = {'[','0','0',':','0','5','.','0','0',']',
                                 0x82, 0xA0, 0x82, 0xA2, 0x82, 0xA4, 0x82, 0xA0, 0x82, 0xA2, 0x82, 0xA4, '\n'};
    REQUIRE(decodeLrcBytes(sjis, out, &enc));
    CHECK(enc == "Shift-JIS");
    CHECK(out.find("あいう") != std::string::npos);

    // CP1252 法文带弯引号 “Café Noir”：93 ... E9 ... 94
    std::vector<uint8_t> cp1252 = {'[','0','0',':','0','3','.','0','0',']', ' ', 0x93,
                                   'C', 'a', 'f', 0xE9, ' ', 'N', 'o', 'i', 'r', 0x94, '\n'};
    REQUIRE(decodeLrcBytes(cp1252, out, &enc));
    CHECK(enc == "CP1252");
    CHECK(out == "[00:03.00] “Café Noir”\n");

    // CP1252 吞字场景 “élan” = E9 6C 61 6E：GBK 会把 E9 6C 合成一个汉字吃掉 l，CP1252 保留完整单词
    std::vector<uint8_t> elan = {'[','0','0',':','0','1','.','0','0',']', ' ', 0xE9, 'l', 'a', 'n', ' ', 0xE9, 'l', 'a', 'n', '\n'};
    REQUIRE(decodeLrcBytes(elan, out, &enc));
    CHECK(out.find("élan") != std::string::npos);

    // Latin-1：0x81 0xFF 在 GB18030 / SJIS 尾字节非法、CP1252 0x81 未定义，只有 Latin-1 能解
    std::vector<uint8_t> latin1 = {'[','0','0',':','0','1','.','0','0',']', ' ', 0x81, 0xFF, ' ', 'c', 'a', 'f', 0xE9, '\n'};
    REQUIRE(decodeLrcBytes(latin1, out, &enc));
    CHECK(enc == "Latin-1");
}

TEST_CASE("parseLrcCues extracts timestamps with offset and sorts") {
    std::string lrc = "[ti:Song]\n[offset:+500]\n[00:10.00]第二句\n[00:01.50]第一句\n[00:02.00][00:03.00]合唱\n";
    auto cues = parseLrcCues(lrc);
    REQUIRE(cues.size() == 4);
    CHECK(cues[0].time_ms == 2000);  CHECK(cues[0].text == "第一句");
    CHECK(cues[1].time_ms == 2500);  CHECK(cues[1].text == "合唱");
    CHECK(cues[2].time_ms == 3500);  CHECK(cues[2].text == "合唱");
    CHECK(cues[3].time_ms == 10500); CHECK(cues[3].text == "第二句");
}

TEST_CASE("readLyrics priority: embedded > external .lrc (switch) > none") {
    std::string tagged = dataFilePath("tagged.mp3");
    if (tagged.empty()) { MESSAGE("skip: tagged.mp3 missing"); return; }

    fs::path dir = fs::temp_directory_path() / pathFromUtf8("lyrics_test_" + std::to_string(
        std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(dir);
    fs::path mp3 = dir / "song.mp3";
    std::error_code ec;
    fs::copy_file(pathFromUtf8(tagged), mp3, fs::copy_options::overwrite_existing, ec);
    REQUIRE_FALSE(ec);
    std::string mp3Path = pathToUtf8(mp3);

    // 写外部 .lrc（GBK）
    fs::path lrcPath = dir / "song.lrc";
    writeBytes(lrcPath, {'[','0','0',':','0','1','.','0','0',']', 0xD6, 0xD0, 0xCE, 0xC4, '\n'});

    LyricsResult lr;
    std::string err;
    // 1. 默认 external_lrc=false，无内嵌歌词 → None（不读 .lrc）
    REQUIRE(readLyrics(mp3Path, false, lr, &err));
    CHECK(lr.source == LyricsSource::None);
    CHECK(lr.text.empty());

    // 2. 开关打开 → 读同目录同名 .lrc
    REQUIRE(readLyrics(mp3Path, true, lr, &err));
    CHECK(lr.source == LyricsSource::ExternalLrc);
    CHECK(lr.detected_encoding == "GB18030");
    CHECK(lr.text == "[00:01.00]中文\n");
    REQUIRE(lr.cues.size() == 1);
    CHECK(lr.cues[0].text == "中文");

    // 3. 写入内嵌 USLT 歌词 → 内嵌优先于 .lrc
    {
        TagLib::MPEG::File mf(TagLib::FileName(mp3Path.c_str()));
        REQUIRE(mf.isValid());
        TagLib::PropertyMap pm = mf.properties();
        pm["LYRICS"] = TagLib::StringList(TagLib::String("Embedded Line\r\nSecond", TagLib::String::UTF8));
        mf.setProperties(pm);
        REQUIRE(mf.save());
    }
    REQUIRE(readLyrics(mp3Path, true, lr, &err));
    CHECK(lr.source == LyricsSource::Embedded);
    CHECK(lr.text == "Embedded Line\nSecond");

    // 4. 内嵌优先时即使开关关闭也返回内嵌
    REQUIRE(readLyrics(mp3Path, false, lr, &err));
    CHECK(lr.source == LyricsSource::Embedded);

    // 不存在的音频文件报错
    CHECK_FALSE(readLyrics(pathToUtf8(dir / "missing.mp3"), true, lr, &err));
    CHECK_FALSE(err.empty());

    fs::remove_all(dir, ec);
}
