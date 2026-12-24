#include "pinyin_table.h"

#include <cstddef>

namespace core::library {

#include "pinyin_table_data.inc"

namespace {

const char* findInTable(uint32_t cp) {
    size_t lo = 0, hi = kPinyinTableSize;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (kPinyinTable[mid].cp < cp) lo = mid + 1;
        else if (kPinyinTable[mid].cp > cp) hi = mid;
        else return kPinyinTable[mid].pinyin;
    }
    return nullptr;
}

} // namespace

const char* lookupHanziPinyin(uint32_t codepoint) {
    return findInTable(codepoint);
}

} // namespace core::library