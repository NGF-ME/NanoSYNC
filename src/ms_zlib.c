/*
 * ms_zlib.c — zlib streams for iTunesCDB: a small inflater (stored, fixed and
 * dynamic Huffman blocks) and a deflater (LZ77 with hash chains + the fixed
 * Huffman code). Both verify / write the Adler-32 trailer.
 */
#include <stdlib.h>
#include <string.h>
#include "ms_zlib.h"

static uint32_t adler32_add(uint32_t adler, const uint8_t *p, uint32_t n)
{
    uint32_t a = adler & 0xFFFF, b = adler >> 16;
    while (n) {
        uint32_t k = n < 3800 ? n : 3800;
        n -= k;
        while (k--) { a += *p++; b += a; }
        a %= 65521; b %= 65521;
    }
    return b << 16 | a;
}

static uint32_t adler32_cbuf(const ms_cbuf_t *c, uint32_t off, uint32_t n)
{
    uint32_t a = 1;
    while (n) {
        uint32_t o = off & (MS_SEG - 1), k = MS_SEG - o;
        if (k > n) k = n;
        a = adler32_add(a, c->seg[off >> MS_SEG_BITS] + o, k);
        off += k;
        n -= k;
    }
    return a;
}

static const uint16_t LBASE[29] = { 3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59,
                                    67, 83, 99, 115, 131, 163, 195, 227, 258 };
static const uint8_t LEXT[29] = { 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0 };
static const uint16_t DBASE[30] = { 1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769,
                                    1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577 };
static const uint8_t DEXT[30] = { 0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10,
                                  11, 11, 12, 12, 13, 13 };

/* ===================================================================== inflate */
typedef struct {
    const ms_cbuf_t *in;
    uint32_t inlen, pos;
    uint32_t bitbuf;
    int bitcnt;
    ms_cbuf_t *out;
    bool err;
} inf_t;

typedef struct { uint16_t count[16]; uint16_t sym[320]; } huff_t;

static int bits(inf_t *s, int need)
{
    uint32_t v = s->bitbuf;
    while (s->bitcnt < need) {
        if (s->pos >= s->inlen) { s->err = true; return 0; }
        v |= (uint32_t)ms_cbuf_at(s->in, s->pos++) << s->bitcnt;
        s->bitcnt += 8;
    }
    s->bitbuf = v >> need;
    s->bitcnt -= need;
    return (int)(v & ((1u << need) - 1));
}

static int decode(inf_t *s, const huff_t *h)
{
    int code = 0, first = 0, index = 0;
    for (int len = 1; len < 16; len++) {
        code |= bits(s, 1);
        if (s->err) return -1;
        int count = h->count[len];
        if (code - count < first) return h->sym[index + (code - first)];
        index += count;
        first += count;
        first <<= 1;
        code <<= 1;
    }
    s->err = true;
    return -1;
}

static bool build(huff_t *h, const uint8_t *len, int n)
{
    uint16_t offs[16];
    memset(h->count, 0, sizeof h->count);
    for (int i = 0; i < n; i++) h->count[len[i]]++;
    if (h->count[0] == n) return true;
    int left = 1;
    for (int i = 1; i < 16; i++) {
        left <<= 1;
        left -= h->count[i];
        if (left < 0) return false;
    }
    offs[1] = 0;
    for (int i = 1; i < 15; i++) offs[i + 1] = (uint16_t)(offs[i] + h->count[i]);
    for (int i = 0; i < n; i++) if (len[i]) h->sym[offs[len[i]]++] = (uint16_t)i;
    return true;
}

static bool codes(inf_t *s, const huff_t *lc, const huff_t *dc)
{
    ms_cbuf_t *o = s->out;
    uint8_t lit[256];
    uint32_t nlit = 0;
    for (;;) {
        int sym = decode(s, lc);
        if (sym < 0) return false;
        if (sym < 256) {
            lit[nlit++] = (uint8_t)sym;
            if (nlit == sizeof lit) { if (!ms_cbuf_put(o, lit, nlit)) return false; nlit = 0; }
            continue;
        }
        if (nlit) { if (!ms_cbuf_put(o, lit, nlit)) return false; nlit = 0; }
        if (sym == 256) {
            return true;
        } else {
            sym -= 257;
            if (sym >= 29) return false;
            uint32_t len = LBASE[sym] + (uint32_t)bits(s, LEXT[sym]);
            int ds = decode(s, dc);
            if (ds < 0 || ds >= 30) return false;
            uint32_t dist = DBASE[ds] + (uint32_t)bits(s, DEXT[ds]);
            if (s->err || dist > o->len) return false;
            /* byte by byte: the source may overlap the bytes being written */
            uint8_t tmp[258];
            uint32_t from = o->len - dist;
            for (uint32_t i = 0; i < len; i++) tmp[i] = i < dist ? ms_cbuf_at(o, from + i) : tmp[i - dist];
            if (!ms_cbuf_put(o, tmp, len)) return false;
        }
    }
}

static bool fixed(inf_t *s)
{
    static huff_t lc, dc;
    static bool ready;
    if (!ready) {
        uint8_t l[288];
        int i = 0;
        for (; i < 144; i++) l[i] = 8;
        for (; i < 256; i++) l[i] = 9;
        for (; i < 280; i++) l[i] = 7;
        for (; i < 288; i++) l[i] = 8;
        build(&lc, l, 288);
        for (i = 0; i < 30; i++) l[i] = 5;
        build(&dc, l, 30);
        ready = true;
    }
    return codes(s, &lc, &dc);
}

static bool dynamic(inf_t *s)
{
    static const uint8_t ORD[19] = { 16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15 };
    uint8_t len[320];
    huff_t lc, dc;
    int nlen = bits(s, 5) + 257, ndist = bits(s, 5) + 1, ncode = bits(s, 4) + 4;
    if (s->err || nlen > 286 || ndist > 30) return false;
    memset(len, 0, sizeof len);
    for (int i = 0; i < ncode; i++) len[ORD[i]] = (uint8_t)bits(s, 3);
    if (s->err || !build(&lc, len, 19)) return false;
    int idx = 0;
    while (idx < nlen + ndist) {
        int sym = decode(s, &lc);
        if (sym < 0) return false;
        if (sym < 16) { len[idx++] = (uint8_t)sym; continue; }
        int rep, val = 0;
        if (sym == 16) {
            if (!idx) return false;
            val = len[idx - 1];
            rep = 3 + bits(s, 2);
        } else if (sym == 17) rep = 3 + bits(s, 3);
        else rep = 11 + bits(s, 7);
        if (s->err || idx + rep > nlen + ndist) return false;
        while (rep--) len[idx++] = (uint8_t)val;
    }
    if (!len[256]) return false;
    if (!build(&lc, len, nlen) || !build(&dc, len + nlen, ndist)) return false;
    return codes(s, &lc, &dc);
}

bool ms_inflate(const ms_cbuf_t *in, uint32_t off, ms_cbuf_t *out)
{
    inf_t s = { 0 };
    uint32_t inlen = in->len;
    if (off > inlen || inlen - off < 6) return false;
    uint8_t h0 = ms_cbuf_at(in, off), h1 = ms_cbuf_at(in, off + 1);
    if ((h0 & 0x0F) != 8 || ((h0 << 8) | h1) % 31 || (h1 & 0x20)) return false;
    s.in = in;
    s.inlen = inlen;
    s.pos = off + 2;
    s.out = out;
    uint32_t start = out->len;
    int last;
    do {
        last = bits(&s, 1);
        int type = bits(&s, 2);
        if (s.err) return false;
        if (type == 0) {
            s.bitbuf = 0;
            s.bitcnt = 0;
            uint8_t l[4];
            if (ms_cbuf_read(in, s.pos, l, 4) != 4) return false;
            uint32_t n = l[0] | l[1] << 8, nn = l[2] | l[3] << 8;
            s.pos += 4;
            if (n != (~nn & 0xFFFF) || s.pos + n > inlen) return false;
            uint8_t tmp[512];
            for (uint32_t done = 0; done < n;) {
                uint32_t k = n - done < sizeof tmp ? n - done : sizeof tmp;
                ms_cbuf_read(in, s.pos + done, tmp, k);
                if (!ms_cbuf_put(out, tmp, k)) return false;
                done += k;
            }
            s.pos += n;
        } else if (type == 1) {
            if (!fixed(&s)) return false;
        } else if (type == 2) {
            if (!dynamic(&s)) return false;
        } else {
            return false;
        }
    } while (!last);
    uint8_t t[4];
    if (ms_cbuf_read(in, s.pos, t, 4) != 4) return false;
    uint32_t want = (uint32_t)t[0] << 24 | t[1] << 16 | t[2] << 8 | t[3];
    return want == adler32_cbuf(out, start, out->len - start);
}

/* ===================================================================== deflate */
typedef struct {
    ms_cbuf_t *o;
    uint32_t bb;
    int bc;
    uint8_t stage[1024];
    uint32_t ns;
} bw_t;

static void flush_bytes(bw_t *w)
{
    if (w->ns) ms_cbuf_put(w->o, w->stage, w->ns);
    w->ns = 0;
}

static void put_byte(bw_t *w, uint8_t b)
{
    w->stage[w->ns++] = b;
    if (w->ns == sizeof w->stage) flush_bytes(w);
}

static void put_bits(bw_t *w, uint32_t v, int n)
{
    w->bb |= v << w->bc;
    w->bc += n;
    while (w->bc >= 8) {
        put_byte(w, (uint8_t)w->bb);
        w->bb >>= 8;
        w->bc -= 8;
    }
}

static uint32_t rev(uint32_t v, int n)
{
    uint32_t r = 0;
    while (n--) { r = r << 1 | (v & 1); v >>= 1; }
    return r;
}

static void put_sym(bw_t *w, int sym)
{
    if (sym < 144) put_bits(w, rev(0x30 + (uint32_t)sym, 8), 8);
    else if (sym < 256) put_bits(w, rev(0x190 + (uint32_t)sym - 144, 9), 9);
    else if (sym < 280) put_bits(w, rev((uint32_t)sym - 256, 7), 7);
    else put_bits(w, rev(0xC0 + (uint32_t)sym - 280, 8), 8);
}

static void put_match(bw_t *w, uint32_t len, uint32_t dist)
{
    int lc = 28;
    while (LBASE[lc] > len) lc--;
    put_sym(w, 257 + lc);
    if (LEXT[lc]) put_bits(w, len - LBASE[lc], LEXT[lc]);
    int dc = 29;
    while (DBASE[dc] > dist) dc--;
    put_bits(w, rev((uint32_t)dc, 5), 5);
    if (DEXT[dc]) put_bits(w, dist - DBASE[dc], DEXT[dc]);
}

#define HBITS 15
#define WSIZE 32768u
#define MAXCHAIN 48
#define LOOK 262u
#define NIL 0xFFFFu                  /* the longest match plus the hash bytes */

/* zlib's scheme: a 64 KB window; when the current position gets within LOOK
   of its end, the upper half moves down and hash positions shift with it. */
static inline uint32_t hash3(const uint8_t *p) { return ((uint32_t)p[0] << 10 ^ (uint32_t)p[1] << 5 ^ p[2]) & ((1u << HBITS) - 1); }

bool ms_deflate_from(ms_src_fn src_fn, void *ctx, ms_cbuf_t *out)
{
    /* window positions (< 2 * WSIZE = 65536) as uint16; NIL = none. Position
       65535 itself reads as NIL, which only costs a match candidate. */
    uint16_t *head = malloc(sizeof(uint16_t) << HBITS);
    uint16_t *prev = malloc(sizeof(uint16_t) * WSIZE);
    uint8_t *win = malloc(2 * WSIZE);
    if (!head || !prev || !win) { free(head); free(prev); free(win); return false; }
    memset(head, 0xFF, sizeof(uint16_t) << HBITS);
    bw_t *wp = calloc(1, sizeof *wp);
    if (!wp) { free(head); free(prev); free(win); return false; }
    wp->o = out;
    put_byte(wp, 0x78);
    put_byte(wp, 0x9C);
    put_bits(wp, 1, 1);          /* one final block */
    put_bits(wp, 1, 2);          /* fixed Huffman */
    uint32_t wlen = 0, i = 0, adler = 1;
    bool eof = false, bad = false;
    for (;;) {
        if (wlen - i < LOOK && !eof) {
            if (wlen == 2 * WSIZE) {
                memmove(win, win + WSIZE, WSIZE);
                wlen -= WSIZE;
                i -= WSIZE;
                for (uint32_t k = 0; k < (1u << HBITS); k++) head[k] = head[k] != NIL && head[k] >= WSIZE ? (uint16_t)(head[k] - WSIZE) : NIL;
                for (uint32_t k = 0; k < WSIZE; k++) prev[k] = prev[k] != NIL && prev[k] >= WSIZE ? (uint16_t)(prev[k] - WSIZE) : NIL;
            }
            /* fill the window (the source may hand out less than asked) */
            while (wlen < 2 * WSIZE) {
                int32_t k = src_fn(ctx, win + wlen, 2 * WSIZE - wlen);
                if (k < 0) { bad = true; eof = true; break; }
                if (k == 0) { eof = true; break; }
                adler = adler32_add(adler, win + wlen, (uint32_t)k);
                wlen += (uint32_t)k;
            }
        }
        if (i >= wlen) break;
        uint32_t n = wlen;
        uint32_t best = 0, bdist = 0;
        if (i + 3 <= n) {
            uint32_t h = hash3(win + i);
            int32_t c = head[h] == NIL ? -1 : head[h];
            int chain = MAXCHAIN;
            uint32_t maxlen = n - i < 258 ? n - i : 258;
            while (c >= 0 && i - (uint32_t)c <= WSIZE - 1 && chain--) {
                const uint8_t *a = win + c, *b = win + i;
                if (a[best] == b[best] && a[0] == b[0]) {
                    uint32_t l = 0;
                    while (l < maxlen && a[l] == b[l]) l++;
                    if (l > best) { best = l; bdist = i - (uint32_t)c; if (l == maxlen) break; }
                }
                c = prev[c & (WSIZE - 1)] == NIL ? -1 : prev[c & (WSIZE - 1)];
            }
            prev[i & (WSIZE - 1)] = head[h];
            head[h] = (uint16_t)i;
        }
        if (best >= 3) {
            put_match(wp, best, bdist);
            for (uint32_t k = 1; k < best; k++) {
                uint32_t j = i + k;
                if (j + 3 <= n) {
                    uint32_t h = hash3(win + j);
                    prev[j & (WSIZE - 1)] = head[h];
                    head[h] = (uint16_t)j;
                }
            }
            i += best;
        } else {
            put_sym(wp, win[i]);
            i++;
        }
    }
    put_sym(wp, 256);
    if (wp->bc) put_bits(wp, 0, 8 - wp->bc);
    flush_bytes(wp);
    free(wp);
    free(head);
    free(prev);
    free(win);
    uint32_t a = adler;
    uint8_t t[4] = { (uint8_t)(a >> 24), (uint8_t)(a >> 16), (uint8_t)(a >> 8), (uint8_t)a };
    return !bad && ms_cbuf_put(out, t, 4) && !out->oom;
}

typedef struct { const ms_cbuf_t *b; uint32_t pos; } cbuf_src_t;
static int32_t cbuf_src(void *ctx, uint8_t *dst, uint32_t n)
{
    cbuf_src_t *s = ctx;
    uint32_t k = ms_cbuf_read(s->b, s->pos, dst, n);
    s->pos += k;
    return (int32_t)k;
}

bool ms_deflate(const ms_cbuf_t *in, ms_cbuf_t *out)
{
    cbuf_src_t s = { in, 0 };
    return ms_deflate_from(cbuf_src, &s, out);
}
