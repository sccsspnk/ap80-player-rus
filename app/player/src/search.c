#include "search.h"
#include <string.h>

// The letters of each digit key in the order they cycle, per language. The digit comes last on the key.
static const char *cycle[2][10] = {
    { " 0", "1.,?!-'", "абвг2", "деёжз3", "ийкл4", "мноп5", "рсту6", "фхцч7", "шщъы8", "ьэюя9" },
    { " 0", "1.,?!-'", "abc2", "def3", "ghi4", "jkl5", "mno6", "pqrs7", "tuv8", "wxyz9" },
};
// The same letters as they are shown on the key (without the digit).
static const char *shown[2][10] = {
    { "пробел", ".,?!-'", "абвг", "деёжз", "ийкл", "мноп", "рсту", "фхцч", "шщъы", "ьэюя" },
    { "space", ".,?!-'", "abc", "def", "ghi", "jkl", "mno", "pqrs", "tuv", "wxyz" },
};
static int lang;                      // 0 = Russian, 1 = Latin

#define MULTITAP_MS 1000
#define FIELD_MAX   512

static uint32_t q[SEARCH_MAX];
static int qn;
static int pend_key = -1, pend_idx;   // the letter being cycled: its key and position in the cycle
static long pend_ms;

// Decodes one UTF-8 character; returns the next position.
static const char *dec(const char *s, uint32_t *cp) {
    const unsigned char *p = (const unsigned char *)s;
    uint32_t c = *p++;
    if (c >= 0xf0 && (p[0] & 0xc0) == 0x80 && (p[1] & 0xc0) == 0x80 && (p[2] & 0xc0) == 0x80) {
        c = (c & 7) << 18 | (p[0] & 63) << 12 | (p[1] & 63) << 6 | (p[2] & 63); p += 3;
    } else if (c >= 0xe0 && (p[0] & 0xc0) == 0x80 && (p[1] & 0xc0) == 0x80) {
        c = (c & 15) << 12 | (p[0] & 63) << 6 | (p[1] & 63); p += 2;
    } else if (c >= 0xc0 && (p[0] & 0xc0) == 0x80) {
        c = (c & 31) << 6 | (p[0] & 63); p += 1;
    }
    *cp = c;
    return (const char *)p;
}

// Encodes one character as UTF-8 into o (at least 4 bytes); returns the byte count.
static int enc(uint32_t c, char *o) {
    if (c < 0x80) { o[0] = (char)c; return 1; }
    if (c < 0x800) { o[0] = (char)(0xc0 | c >> 6); o[1] = (char)(0x80 | (c & 63)); return 2; }
    if (c < 0x10000) {
        o[0] = (char)(0xe0 | c >> 12); o[1] = (char)(0x80 | (c >> 6 & 63)); o[2] = (char)(0x80 | (c & 63));
        return 3;
    }
    o[0] = (char)(0xf0 | c >> 18); o[1] = (char)(0x80 | (c >> 12 & 63));
    o[2] = (char)(0x80 | (c >> 6 & 63)); o[3] = (char)(0x80 | (c & 63));
    return 4;
}

static int cycle_len(int d) {
    int n = 0;
    for (const char *s = cycle[lang][d]; *s; n++) { uint32_t c; s = dec(s, &c); }
    return n;
}
static uint32_t cycle_cp(int d, int idx) {
    const char *s = cycle[lang][d];
    uint32_t c = 0;
    for (int i = 0; i <= idx; i++) s = dec(s, &c);
    return c;
}

void kin_press(int d, long now) {
    if (d < 0 || d > 9) return;
    if (pend_key == d && qn > 0 && now - pend_ms < MULTITAP_MS) {
        pend_idx = (pend_idx + 1) % cycle_len(d);
        q[qn - 1] = cycle_cp(d, pend_idx);
    } else {
        if (qn >= SEARCH_MAX) return;
        pend_key = d; pend_idx = 0;
        q[qn++] = cycle_cp(d, 0);
    }
    pend_ms = now;
}
void kin_erase(void) { if (qn > 0) qn--; pend_key = -1; }
void kin_clear(void) { qn = 0; pend_key = -1; }
int  kin_len(void) { return qn; }

void kin_utf8_from(int from, char *out, size_t n) {
    size_t o = 0;
    if (!n) return;
    for (int i = from; i < qn && o + 4 < n; i++) o += enc(q[i], out + o);
    out[o] = 0;
}
void kin_utf8(char *out, size_t n) { kin_utf8_from(0, out, n); }

const char *kin_letters(int d) { return d >= 0 && d <= 9 ? shown[lang][d] : ""; }

void kin_toggle_lang(void) { lang = !lang; pend_key = -1; }
int  kin_lang(void) { return lang; }

// Lower case for Latin and Cyrillic; ё and е are the same letter for the search.
static uint32_t fold(uint32_t c) {
    if (c >= 'A' && c <= 'Z') return c + 32;
    if (c >= 0x410 && c <= 0x42F) return c + 32;
    if (c == 0x401 || c == 0x451) return 0x435;
    return c;
}

void srch_compile(srch_t *s, const char *u) {
    memset(s, 0, sizeof *s);
    int n = 0, in_word = 0;
    while (*u && n < SEARCH_MAX) {
        uint32_t c;
        u = dec(u, &c);
        c = fold(c);
        if (c == ' ') { in_word = 0; continue; }
        if (!in_word) {
            if (s->nw == SEARCH_WORDS) break;
            s->start[s->nw] = n; s->len[s->nw] = 0; s->nw++;
            in_word = 1;
        }
        s->cp[n++] = c;
        s->len[s->nw - 1]++;
    }
}

static int fold_str(const char *s, uint32_t *out, int max) {
    int n = 0;
    while (*s && n < max) {
        uint32_t c;
        s = dec(s, &c);
        out[n++] = fold(c);
    }
    return n;
}

static int contains(const uint32_t *h, int hn, const uint32_t *w, int wn) {
    for (int i = 0; i + wn <= hn; i++) {
        int k = 0;
        while (k < wn && h[i + k] == w[k]) k++;
        if (k == wn) return 1;
    }
    return 0;
}

int srch_hit(const srch_t *s, const char *a, const char *b, const char *c) {
    static uint32_t f[3][FIELD_MAX];   // static: the buffers are too big for the stack
    const char *src[3] = { a, b, c };
    int fn[3];
    if (!s->nw) return 0;
    for (int k = 0; k < 3; k++) fn[k] = src[k] ? fold_str(src[k], f[k], FIELD_MAX) : 0;
    for (int w = 0; w < s->nw; w++) {
        int found = 0;
        for (int k = 0; k < 3 && !found; k++) found = contains(f[k], fn[k], s->cp + s->start[w], s->len[w]);
        if (!found) return 0;
    }
    return 1;
}
