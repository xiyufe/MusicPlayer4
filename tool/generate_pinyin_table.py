#!/usr/bin/env python3
"""从 mozillazg/pinyin-data 的 pinyin.txt 生成 pinyin_table_data.inc。

用法：
    python generate_pinyin_table.py third_party/pinyin-data/pinyin.txt \
        core/library/pinyin_table_data.inc
"""
import re
import sys

# 声调符号 → 基本字母
TONE_MAP = str.maketrans({
    'ā': 'a', 'á': 'a', 'ǎ': 'a', 'à': 'a',
    'ē': 'e', 'é': 'e', 'ě': 'e', 'è': 'e',
    'ī': 'i', 'í': 'i', 'ǐ': 'i', 'ì': 'i',
    'ō': 'o', 'ó': 'o', 'ǒ': 'o', 'ò': 'o',
    'ū': 'u', 'ú': 'u', 'ǔ': 'u', 'ù': 'u',
    'ǖ': 'v', 'ǘ': 'v', 'ǚ': 'v', 'ǜ': 'v', 'ü': 'v',
    'ń': 'n', 'ň': 'n', 'ǹ': 'n',
    'ḿ': 'm',
    'ẑ': 'z', 'ĉ': 'c', 'ŝ': 's',
})

LINE_RE = re.compile(r'^U\+([0-9A-Fa-f]+):\s*([^#]*)')

def normalize_pinyin(s: str) -> str:
    s = re.sub(r'\d+$', '', s.strip())   # 去尾部声调数字
    s = s.translate(TONE_MAP)            # 声调符号 → 基本字母
    return s.lower()

def in_range(cp: int) -> bool:
    return (0x4E00 <= cp <= 0x9FFF) or (0x3400 <= cp <= 0x4DBF)

def main():
    if len(sys.argv) != 3:
        print(f"usage: {sys.argv[0]} <pinyin.txt> <output.inc>", file=sys.stderr)
        sys.exit(1)
    in_path, out_path = sys.argv[1], sys.argv[2]

    entries = []
    with open(in_path, 'r', encoding='utf-8') as f:
        for line in f:
            m = LINE_RE.match(line)
            if not m:
                continue
            cp = int(m.group(1), 16)
            if not in_range(cp):
                continue
            pinyins = [p.strip() for p in m.group(2).split(',') if p.strip()]
            if not pinyins:
                continue
            pinyin = normalize_pinyin(pinyins[0])
            if pinyin:
                entries.append((cp, pinyin))

    entries.sort()

    with open(out_path, 'w', encoding='utf-8') as f:
        f.write('// 自动生成，请勿手改。\n')
        f.write(f'// 源：pinyin-data（{len(entries)} 条）\n')
        f.write('struct PinyinEntry { uint32_t cp; const char* pinyin; };\n')
        f.write('static const PinyinEntry kPinyinTable[] = {\n')
        for cp, py in entries:
            f.write(f'    {{ 0x{cp:04X}u, "{py}" }},\n')
        f.write('};\n')
        f.write(f'static const size_t kPinyinTableSize = {len(entries)};\n')

    print(f"wrote {len(entries)} entries to {out_path}")

if __name__ == '__main__':
    main()