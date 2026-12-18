// Text entry in the style of an old phone, and the matching the search uses.
// Each digit key cycles through its letters: 2 gives "а", a second press "б", and so on.
// Pressing the same key again within a second moves on to the next letter; any other key,
// or a pause, starts a new letter.
#pragma once
#include <stddef.h>
#include <stdint.h>

#define SEARCH_MAX   40   // characters in a query
#define SEARCH_WORDS 8    // words in a query (separated by spaces)

enum { KEY_BACK = 10, KEY_LANG = 11 };   // the digit keys are 0..9

// A compiled query. Words must all occur (case and ё insensitive) in the same text.
typedef struct {
    uint32_t cp[SEARCH_MAX];                       // the characters, folded: lower case, ё as е
    int nw;                                        // number of words
    int start[SEARCH_WORDS], len[SEARCH_WORDS];    // where each word is in cp
} srch_t;

// Text entry. digit is 0..9; the letters come from the key's cycle.
void kin_press(int digit, long now_ms);
void kin_erase(void);                              // deletes the last character
void kin_clear(void);
int  kin_len(void);
void kin_utf8(char *out, size_t n);                // the whole query, UTF-8
void kin_utf8_from(int from, char *out, size_t n); // the query from character `from` on
const char *kin_letters(int digit);                // the letters shown on the key, in the current language
void kin_toggle_lang(void);                        // Russian <-> Latin letters on the digit keys
int  kin_lang(void);                               // 0 = Russian, 1 = Latin

// Matching.
void srch_compile(srch_t *s, const char *utf8);
int  srch_hit(const srch_t *s, const char *a, const char *b, const char *c);   // every word found in a, b or c
