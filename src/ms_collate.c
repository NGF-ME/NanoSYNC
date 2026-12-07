/*
 * ms_collate.c — the browse order of tools/ipod_import.py's sort_cmp():
 * first character category (Han, Latin letters, kana, digits, other, empty),
 * then a zh_CN collation (case / diacritic / width insensitive, numeric),
 * flattened to per-character primary weights by tools/mktables.py.
 */
#include <string.h>
#include "ms_collate.h"
#include "ms_tables.h"
#include "ms_util.h"

static uint32_t weight(uint32_t cp)
{
    for (int i = 0; i < ms_wrange_count; i++) {
        const ms_wrange_t *r = &ms_wranges[i];
        if (cp >= r->lo && cp < r->hi) {
            uint16_t w = ms_weights[r->off + cp - r->lo];
            if (w) return w;
            break;
        }
    }
    return 0x10000u + cp;     /* not in the table: after everything, by code point */
}

static bool is_digit(uint32_t c) { return (c >= '0' && c <= '9') || (c >= 0xFF10 && c <= 0xFF19); }
static uint32_t digit_val(uint32_t c) { return c <= '9' ? c - '0' : c - 0xFF10; }

static int category(const char *s)
{
    uint32_t c = ms_utf8_next(&s);
    if (!c) return 5;
    if (is_digit(c) || (c >= 0x660 && c <= 0x669)) return 3;
    if ((c >= 0x3040 && c <= 0x30FF) || (c >= 0xFF66 && c <= 0xFF9F)) return 2;
    if ((c >= 0x3400 && c <= 0x9FFF) || (c >= 0xF900 && c <= 0xFAFF) || c > 0xFFFF) return 0;
    if (c < 0x10000 && (ms_letter_bits[c >> 3] >> (c & 7) & 1)) return 1;
    return 4;
}

int ms_collate(const char *a, const char *b)
{
    if (!a) a = "";
    if (!b) b = "";
    int ca = category(a), cb = category(b);
    if (ca != cb) return ca < cb ? -1 : 1;
    const char *pa = a, *pb = b;
    for (;;) {
        const char *sa = pa, *sb = pb;
        uint32_t x = ms_utf8_next(&pa), y = ms_utf8_next(&pb);
        if (!x || !y) return x ? 1 : y ? -1 : 0;
        if (is_digit(x) && is_digit(y)) {
            /* numeric: compare digit runs by value */
            const char *qa = sa, *qb = sb;
            uint32_t c;
            const char *t;
            /* skip leading zeros */
            for (;;) { t = qa; c = ms_utf8_next(&t); if (is_digit(c) && digit_val(c) == 0) { const char *u = t; uint32_t d = ms_utf8_next(&u); if (!is_digit(d)) break; qa = t; } else break; }
            for (;;) { t = qb; c = ms_utf8_next(&t); if (is_digit(c) && digit_val(c) == 0) { const char *u = t; uint32_t d = ms_utf8_next(&u); if (!is_digit(d)) break; qb = t; } else break; }
            int la = 0, lb = 0;
            for (t = qa; is_digit(c = ms_utf8_next(&t)); ) la++;
            for (t = qb; is_digit(c = ms_utf8_next(&t)); ) lb++;
            if (la != lb) return la < lb ? -1 : 1;
            for (int i = 0; i < la; i++) {
                uint32_t da = digit_val(ms_utf8_next(&qa)), db = digit_val(ms_utf8_next(&qb));
                if (da != db) return da < db ? -1 : 1;
            }
            pa = qa;
            pb = qb;
            continue;
        }
        uint32_t wx = weight(x), wy = weight(y);
        if (wx != wy) return wx < wy ? -1 : 1;
    }
}

char *ms_make_sort_name(const char *name)
{
    if (!name) return NULL;
    const char *s = name;
    while (*s == ' ' || *s == '\t') s++;
    size_t n = strlen(s);
    while (n && (s[n - 1] == ' ' || s[n - 1] == '\t')) n--;
    static const char *const ART[3] = { "the ", "a ", "an " };
    for (int i = 0; i < 3; i++) {
        size_t k = strlen(ART[i]);
        if (n > k && !strncasecmp(s, ART[i], k)) { s += k; n -= k; break; }
    }
    /* drop leading characters that are neither letters nor digits (keep the last one) */
    for (;;) {
        const char *t = s;
        uint32_t c = ms_utf8_next(&t);
        if (!c || (size_t)(t - s) >= n) break;
        bool alnum = is_digit(c) || (c < 0x10000 && (ms_letter_bits[c >> 3] >> (c & 7) & 1)) || c > 0xFFFF;
        if (alnum) break;
        n -= (size_t)(t - s);
        s = t;
    }
    return ms_strndup(s, n);
}
