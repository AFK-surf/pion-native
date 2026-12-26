"""Writes pion_whisper_zh_table.h from OpenCC's tables (Apache-2.0, https://github.com/BYVoid/OpenCC):

    python3 -I zh_table.py <OpenCC>/data/dictionary/{TSCharacters,TSPhrases}.txt > pion_whisper_zh_table.h

From OpenCC 1.1.9. A character whose simple form lies beyond U+FFFF stays as it is: hardly any font has these.
"""
import sys


def rows(path):
    with open(path, encoding="utf-8") as f:
        for line in f:
            if line.strip():
                a, b = line.rstrip("\n").split("\t")
                yield a, b.split()[0]


chars = {a: b for a, b in rows(sys.argv[1]) if a != b and ord(a) < 0x10000 and ord(b) < 0x10000}
phrases = {a: b for a, b in rows(sys.argv[2]) if max(b) < "\U00010000" and "".join(chars.get(c, c) for c in a) != b}
assert all(len(a.encode()) == len(b.encode()) == 3 * len(a) for a, b in phrases.items())
print("// Made by zh_table.py from the tables of OpenCC 1.1.9 (Apache-2.0, see OpenCC-LICENSE.txt). Do not edit.")
print("static const uint16_t PW_ZH_CHARS[][2] = {")
pairs = [f"{{0x{ord(a):04X}, 0x{ord(b):04X}}}," for a, b in sorted(chars.items())]
for i in range(0, len(pairs), 6):
    print("    " + " ".join(pairs[i : i + 6]))
print("};")
print("// Where a character by itself would come out wrong; the longest that fits wins, so it comes first.")
print("static const char *const PW_ZH_PHRASES[][2] = {")
for a, b in sorted(phrases.items(), key=lambda p: (-len(p[0]), p[0])):
    print(f'    {{"{a}", "{b}"}},')
print("};")
