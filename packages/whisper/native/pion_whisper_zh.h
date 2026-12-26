// The text of a sentence: always valid UTF-8, and in simple characters if so asked. A part of pion_whisper.c.
//
// The model learned Chinese from both ways of writing and changes between them as it likes, even within a film. The
// tables are OpenCC's; a phrase goes before its characters.

#include "pion_whisper_zh_table.h"

// Length of the character at `s`, or 0 when it is none.
static int utf8_at(const uint8_t *s, uint32_t *c) {
    if (s[0] < 0x80) {
        *c = s[0];
        return 1;
    }
    const int n = s[0] >= 0xF0 ? 4 : s[0] >= 0xE0 ? 3 : 2;
    if (s[0] < 0xC2 || s[0] > 0xF4) {
        return 0;
    }
    *c = s[0] & (0x7F >> n);
    for (int i = 1; i < n; i++) {
        if ((s[i] & 0xC0) != 0x80) { // the 0 at the end is none of these
            return 0;
        }
        *c = *c << 6 | (s[i] & 0x3F);
    }
    const int is_wrong = (n == 3 && *c < 0x800) || (n == 4 && *c < 0x10000) || *c > 0x10FFFF || (*c >= 0xD800 && *c <= 0xDFFF);
    return is_wrong ? 0 : n;
}

static uint32_t simple_of(uint32_t c) {
    size_t from = 0, to = sizeof PW_ZH_CHARS / sizeof *PW_ZH_CHARS;
    while (from < to) {
        const size_t mid = (from + to) / 2;
        if (PW_ZH_CHARS[mid][0] < c) {
            from = mid + 1;
        } else {
            to = mid;
        }
    }
    return from < sizeof PW_ZH_CHARS / sizeof *PW_ZH_CHARS && PW_ZH_CHARS[from][0] == c ? PW_ZH_CHARS[from][1] : c;
}

static int is_space(char c) { return c == ' ' || (c >= '\t' && c <= '\r'); }

// NULL without memory; else to be freed.
static char *clean_text(const char *in, int simplify) {
    const uint8_t *s = (const uint8_t *)in;
    while (is_space((char)*s)) {
        s++;
    }
    uint8_t *out = malloc(3 * strlen((const char *)s) + 1); // U+FFFD for one byte is the most that anything grows
    size_t n = 0;
    if (out == NULL) {
        return NULL;
    }
    while (*s != 0) {
        uint32_t c;
        int k = utf8_at(s, &c);
        if (k == 0) {
            memcpy(out + n, "\xEF\xBF\xBD", 3);
            n += 3;
            s++;
            continue;
        }
        if (k >= 3 && simplify) {
            size_t len = 0;
            for (size_t i = 0; i < sizeof PW_ZH_PHRASES / sizeof *PW_ZH_PHRASES && len == 0; i++) {
                len = strlen(PW_ZH_PHRASES[i][0]);
                if (strncmp((const char *)s, PW_ZH_PHRASES[i][0], len) == 0) {
                    memcpy(out + n, PW_ZH_PHRASES[i][1], len); // both of three-byte characters, and as many
                } else {
                    len = 0;
                }
            }
            if (len > 0) {
                n += len;
                s += len;
                continue;
            }
            const uint32_t to = simple_of(c);
            if (to != c) {
                out[n++] = (uint8_t)(0xE0 | to >> 12);
                out[n++] = (uint8_t)(0x80 | (to >> 6 & 0x3F));
                out[n++] = (uint8_t)(0x80 | (to & 0x3F));
                s += k;
                continue;
            }
        }
        memcpy(out + n, s, (size_t)k);
        n += (size_t)k;
        s += k;
    }
    while (n > 0 && is_space((char)out[n - 1])) {
        n--;
    }
    out[n] = 0;
    return (char *)out;
}
