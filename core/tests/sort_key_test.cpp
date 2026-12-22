#include <doctest.h>

#include "library/sort_key.h"

#include <string>

using namespace core::library;

TEST_CASE("makeSortKey: empty string falls into category 3") {
    CHECK(makeSortKey("") == "3");
}

TEST_CASE("makeSortKey: ASCII digits prefixed with '0'") {
    CHECK(makeSortKey("123") == "0123");
    CHECK(makeSortKey("0") == "00");
    CHECK(makeSortKey("1abc") == "01abc");
    CHECK(makeSortKey("99 Bottles") == "099 bottles");
}

TEST_CASE("makeSortKey: ASCII letters prefixed with '1' and lowercased") {
    CHECK(makeSortKey("Beatles") == "1beatles");
    CHECK(makeSortKey("beatles") == "1beatles");
    CHECK(makeSortKey("BEATLES") == "1beatles");
    CHECK(makeSortKey("Apple") == "1apple");
    CHECK(makeSortKey("z") == "1z");

    // 大小写混合 —— sort_name 归一化，原始值另行保存
    CHECK(makeSortKey("AbC") == makeSortKey("aBc"));
    CHECK(makeSortKey("AbC") == "1abc");
}

TEST_CASE("makeSortKey: CJK prefixed with '2' and preserved as-is") {
    CHECK(makeSortKey("周杰伦") == "2周杰伦");
    CHECK(makeSortKey("星之诗") == "2星之诗");
    CHECK(makeSortKey("安") == "2安");

    // 排序稳定性：中文段落保留原样，不改大小写（中文没有大小写）
    CHECK(makeSortKey("周杰伦") != makeSortKey("林俊杰"));
}

TEST_CASE("makeSortKey: punctuation / emoji / other prefixed with '3'") {
    CHECK(makeSortKey("!@#") == "3!@#");
    CHECK(makeSortKey("(untitled)") == "3(untitled)");
    CHECK(makeSortKey("😀 Emoji") == "3😀 Emoji");
    CHECK(makeSortKey("ÁÉÍ") == "3ÁÉÍ");   // 非 ASCII 拉丁字母暂不处理
}

TEST_CASE("makeSortKey: category order is digit < letter < CJK < other") {
    // 这是存储排序语义的关键——SQLite 默认 BINARY 排序走字节序，
    // 前缀 0/1/2/3 保证类别顺序正确。
    CHECK(makeSortKey("0abc") < makeSortKey("a"));
    CHECK(makeSortKey("z")   < makeSortKey("周"));
    CHECK(makeSortKey("周")   < makeSortKey("!"));
    CHECK(makeSortKey("!")   < makeSortKey("😀"));   // "!" 的字节 < emoji 的高字节
}

TEST_CASE("normalizeName: lowercase + trim + collapse internal whitespace") {
    CHECK(normalizeName("Rock") == "rock");
    CHECK(normalizeName("ROCK") == "rock");
    CHECK(normalizeName("rock") == "rock");

    CHECK(normalizeName("  Rock  ") == "rock");
    CHECK(normalizeName("\tRock\n") == "rock");

    CHECK(normalizeName("Rock   Band") == "rock band");
    CHECK(normalizeName("  Rock   Band  ") == "rock band");
    CHECK(normalizeName("Rock\tBand") == "rock band");
    CHECK(normalizeName("Rock\nBand") == "rock band");

    // 空 / 纯空白 -> 空字符串
    CHECK(normalizeName("") == "");
    CHECK(normalizeName("   ") == "");
    CHECK(normalizeName("\t\n ") == "");

    // 混合内容：ASCII 小写化，其他字节保留
    CHECK(normalizeName("Rock 流行") == "rock 流行");
    CHECK(normalizeName("流行  ROCK") == "流行 rock");
}

TEST_CASE("makeWorkKey: artist + 0x1f + title") {
    const std::string expected = std::string("Beatles") + '\x1f' + "Hey Jude";
    CHECK(makeWorkKey("Beatles", "Hey Jude") == expected);

    // 包含 \x1f 分隔符，避免两段拼接后撞一起
    CHECK(makeWorkKey("ab", "c") != makeWorkKey("a", "bc"));

    // 原样拼接，不归一化
    CHECK(makeWorkKey("Beatles", "Hey Jude") != makeWorkKey("beatles", "hey jude"));
    CHECK(makeWorkKey("Beatles", "Hey Jude") != makeWorkKey("BEATLES", "HEY JUDE"));

    // 中文场景
    const std::string expected_cjk = std::string("周杰伦") + '\x1f' + "星之诗";
    CHECK(makeWorkKey("周杰伦", "星之诗") == expected_cjk);
}