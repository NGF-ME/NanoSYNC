#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stdarg.h>
#include "ms_util.h"

bool ms_buf_reserve(ms_buf_t *b, uint32_t extra)
{
    if (b->oom) return false;
    if (b->len + extra <= b->cap) return true;
    uint32_t nc = b->cap ? b->cap : 256;
    while (nc < b->len + extra) nc = nc + nc / 2 + 256;
    uint8_t *p = realloc(b->p, nc);
    if (!p) { b->oom = true; return false; }
    b->p = p;
    b->cap = nc;
    return true;
}

bool ms_buf_put(ms_buf_t *b, const void *d, uint32_t n)
{
    if (!ms_buf_reserve(b, n + 1)) return false;
    memcpy(b->p + b->len, d, n);
    b->len += n;
    b->p[b->len] = 0;
    return true;
}

bool ms_buf_puts(ms_buf_t *b, const char *s) { return ms_buf_put(b, s, (uint32_t)strlen(s)); }

bool ms_buf_printf(ms_buf_t *b, const char *fmt, ...)
{
    char tmp[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof tmp, fmt, ap);
    va_end(ap);
    if (n < 0) return false;
    if ((size_t)n < sizeof tmp) return ms_buf_put(b, tmp, (uint32_t)n);
    if (!ms_buf_reserve(b, (uint32_t)n + 1)) return false;
    va_start(ap, fmt);
    vsnprintf((char *)b->p + b->len, (size_t)n + 1, fmt, ap);
    va_end(ap);
    b->len += (uint32_t)n;
    return true;
}

void ms_buf_free(ms_buf_t *b)
{
    free(b->p);
    b->p = NULL;
    b->len = b->cap = 0;
    b->oom = false;
}

char *ms_strndup(const char *s, size_t n)
{
    if (!s) return NULL;
    char *d = malloc(n + 1);
    if (!d) return NULL;
    memcpy(d, s, n);
    d[n] = 0;
    return d;
}

char *ms_strdup(const char *s) { return s ? ms_strndup(s, strlen(s)) : NULL; }

char *ms_trim_dup(const char *s, size_t n)
{
    if (!s) return NULL;
    size_t a = 0;
    while (a < n && s[a] && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) a++;
    size_t e = a;
    while (e < n && s[e]) e++;
    while (e > a && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r' || s[e - 1] == '\n')) e--;
    if (e == a) return NULL;
    return ms_strndup(s + a, e - a);
}

bool ms_str_ieq(const char *a, const char *b)
{
    for (;; a++, b++) {
        int x = (unsigned char)*a, y = (unsigned char)*b;
        if (x >= 'A' && x <= 'Z') x += 32;
        if (y >= 'A' && y <= 'Z') y += 32;
        if (x != y) return false;
        if (!x) return true;
    }
}

const char *ms_ext(const char *name)
{
    const char *dot = strrchr(name, '.'), *sl = strrchr(name, '/');
    if (!dot || (sl && dot < sl) || dot == name || (sl && dot == sl + 1)) return "";
    return dot;
}

int ms_utf8_put(char *o, uint32_t cp)
{
    if (cp < 0x80) { o[0] = (char)cp; return 1; }
    if (cp < 0x800) { o[0] = (char)(0xC0 | cp >> 6); o[1] = (char)(0x80 | (cp & 0x3F)); return 2; }
    if (cp < 0x10000) {
        o[0] = (char)(0xE0 | cp >> 12); o[1] = (char)(0x80 | (cp >> 6 & 0x3F)); o[2] = (char)(0x80 | (cp & 0x3F));
        return 3;
    }
    o[0] = (char)(0xF0 | cp >> 18); o[1] = (char)(0x80 | (cp >> 12 & 0x3F));
    o[2] = (char)(0x80 | (cp >> 6 & 0x3F)); o[3] = (char)(0x80 | (cp & 0x3F));
    return 4;
}

uint32_t ms_utf8_next(const char **sp)
{
    const uint8_t *s = (const uint8_t *)*sp;
    uint32_t c = s[0];
    if (!c) return 0;
    int n = c < 0x80 ? 0 : (c & 0xE0) == 0xC0 ? 1 : (c & 0xF0) == 0xE0 ? 2 : (c & 0xF8) == 0xF0 ? 3 : -1;
    if (n < 0) { *sp += 1; return 0xFFFD; }
    if (n == 0) { *sp += 1; return c; }
    c &= 0x3F >> n;
    for (int i = 1; i <= n; i++) {
        if ((s[i] & 0xC0) != 0x80) { *sp += i; return 0xFFFD; }
        c = c << 6 | (s[i] & 0x3F);
    }
    *sp += n + 1;
    return c;
}

bool ms_utf8_valid(const uint8_t *s, size_t n)
{
    size_t i = 0;
    while (i < n) {
        uint8_t c = s[i];
        int k;
        if (c < 0x80) k = 0;
        else if (c >= 0xC2 && c < 0xE0) k = 1;
        else if ((c & 0xF0) == 0xE0) k = 2;
        else if (c >= 0xF0 && c < 0xF5) k = 3;
        else return false;
        for (int j = 1; j <= k; j++) if (i + j >= n || (s[i + j] & 0xC0) != 0x80) return false;
        i += (size_t)k + 1;
    }
    return true;
}

size_t ms_utf8_to_utf16le(const char *s, uint8_t *out)
{
    size_t n = 0;
    uint32_t c;
    while ((c = ms_utf8_next(&s)) != 0) {
        if (c >= 0x10000) {
            c -= 0x10000;
            uint16_t hi = (uint16_t)(0xD800 | (c >> 10)), lo = (uint16_t)(0xDC00 | (c & 0x3FF));
            if (out) { ms_wr16le(out + n, hi); ms_wr16le(out + n + 2, lo); }
            n += 4;
        } else {
            if (out) ms_wr16le(out + n, (uint16_t)c);
            n += 2;
        }
    }
    return n;
}

void ms_hex64(uint64_t v, char out[17])
{
    static const char hx[] = "0123456789abcdef";
    for (int i = 15; i >= 0; i--) { out[i] = hx[v & 15]; v >>= 4; }
    out[16] = 0;
}

bool ms_parse_hex64(const char *s, uint64_t *v)
{
    uint64_t r = 0;
    int n = 0;
    for (; *s; s++, n++) {
        int c = (unsigned char)*s, d;
        if (c >= '0' && c <= '9') d = c - '0';
        else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') d = c - 'A' + 10;
        else break;
        if (n >= 16) return false;
        r = r << 4 | (uint64_t)d;
    }
    if (!n) return false;
    *v = r;
    return true;
}

/* ---------------------------------------------------------------- ms_cbuf_t */
static bool cbuf_grow(ms_cbuf_t *b, uint32_t len)
{
    uint32_t need = (len + MS_SEG - 1) >> MS_SEG_BITS;
    if (need > b->nseg) {
        uint8_t **a = realloc(b->seg, sizeof(uint8_t *) * need);
        if (!a) { b->oom = true; return false; }
        b->seg = a;
        while (b->nseg < need) {
            uint8_t *s = malloc(MS_SEG);
            if (!s) { b->oom = true; return false; }
            b->seg[b->nseg++] = s;
        }
    }
    return true;
}

bool ms_cbuf_pwrite(ms_cbuf_t *b, uint32_t off, const void *d, uint32_t n)
{
    if (b->oom) return false;
    if ((uint64_t)off + n > 0xFFFFFFFFu) { b->oom = true; return false; }
    if (off > b->len && !ms_cbuf_truncate(b, off)) return false;
    if (!cbuf_grow(b, off + n)) return false;
    const uint8_t *s = d;
    while (n) {
        uint32_t o = off & (MS_SEG - 1), k = MS_SEG - o;
        if (k > n) k = n;
        memcpy(b->seg[off >> MS_SEG_BITS] + o, s, k);
        off += k;
        s += k;
        n -= k;
    }
    if (off > b->len) b->len = off;
    return true;
}

bool ms_cbuf_put(ms_cbuf_t *b, const void *d, uint32_t n) { return ms_cbuf_pwrite(b, b->len, d, n); }

uint32_t ms_cbuf_read(const ms_cbuf_t *b, uint32_t off, void *dst, uint32_t n)
{
    if (off >= b->len) return 0;
    if (n > b->len - off) n = b->len - off;
    uint8_t *d = dst;
    uint32_t done = 0;
    while (done < n) {
        uint32_t o = off & (MS_SEG - 1), k = MS_SEG - o;
        if (k > n - done) k = n - done;
        memcpy(d + done, b->seg[off >> MS_SEG_BITS] + o, k);
        off += k;
        done += k;
    }
    return n;
}

bool ms_cbuf_truncate(ms_cbuf_t *b, uint32_t len)
{
    if (b->oom) return false;
    if (len > b->len) {
        if (!cbuf_grow(b, len)) return false;
        uint32_t off = b->len;
        while (off < len) {
            uint32_t o = off & (MS_SEG - 1), k = MS_SEG - o;
            if (k > len - off) k = len - off;
            memset(b->seg[off >> MS_SEG_BITS] + o, 0, k);
            off += k;
        }
    } else {
        uint32_t keep = (len + MS_SEG - 1) >> MS_SEG_BITS;
        while (b->nseg > keep) free(b->seg[--b->nseg]);
    }
    b->len = len;
    return true;
}

const uint8_t *ms_cbuf_span(const ms_cbuf_t *b, uint32_t off, uint32_t n)
{
    if ((uint64_t)off + n > b->len) return NULL;
    if (n && (off >> MS_SEG_BITS) != ((off + n - 1) >> MS_SEG_BITS)) return NULL;
    if (off >> MS_SEG_BITS >= b->nseg) return NULL;
    return b->seg[off >> MS_SEG_BITS] + (off & (MS_SEG - 1));
}

void ms_cbuf_free(ms_cbuf_t *b)
{
    for (uint32_t i = 0; i < b->nseg; i++) free(b->seg[i]);
    free(b->seg);
    memset(b, 0, sizeof *b);
}

bool ms_utf8_clean(char *s)
{
    if (!s) return false;
    uint8_t *r = (uint8_t *)s, *w = (uint8_t *)s;
    bool bad = false, changed = false;
    while (*r) {
        int k = *r < 0x80 ? 0 : (*r >= 0xC2 && *r < 0xE0) ? 1 : (*r & 0xF0) == 0xE0 ? 2 : (*r >= 0xF0 && *r < 0xF5) ? 3 : -1;
        for (int j = 1; j <= k; j++) if ((r[j] & 0xC0) != 0x80) { k = -1; break; }
        if (k < 0) {
            if (!bad) *w++ = '?';
            bad = changed = true;
            r++;
            continue;
        }
        bad = false;
        for (int j = 0; j <= k; j++) *w++ = *r++;
    }
    *w = 0;
    return changed;
}
