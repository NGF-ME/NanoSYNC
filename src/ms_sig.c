#include <string.h>
#include <stdlib.h>
#include "ms_sig.h"
#include "ms_plat.h"
#include "hashab.h"

#define ROL(v, n) (((v) << (n)) | ((v) >> (32 - (n))))

static void sha1_block(uint32_t h[5], const uint8_t *p)
{
    uint32_t w[80], a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
    for (int i = 0; i < 16; i++) w[i] = (uint32_t)p[4 * i] << 24 | p[4 * i + 1] << 16 | p[4 * i + 2] << 8 | p[4 * i + 3];
    for (int i = 16; i < 80; i++) w[i] = ROL(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    for (int i = 0; i < 80; i++) {
        uint32_t f, k;
        if (i < 20) { f = (b & c) | (~b & d); k = 0x5A827999; }
        else if (i < 40) { f = b ^ c ^ d; k = 0x6ED9EBA1; }
        else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDC; }
        else { f = b ^ c ^ d; k = 0xCA62C1D6; }
        uint32_t t = ROL(a, 5) + f + e + k + w[i];
        e = d; d = c; c = ROL(b, 30); b = a; a = t;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
}

void ms_sha1_init(ms_sha1_t *c)
{
    c->h[0] = 0x67452301; c->h[1] = 0xEFCDAB89; c->h[2] = 0x98BADCFE; c->h[3] = 0x10325476; c->h[4] = 0xC3D2E1F0;
    c->n = 0;
    c->used = 0;
}

void ms_sha1_update(ms_sha1_t *c, const void *d, uint32_t n)
{
    const uint8_t *p = d;
    c->n += n;
    if (c->used) {
        uint32_t k = 64 - c->used < n ? 64 - c->used : n;
        memcpy(c->buf + c->used, p, k);
        c->used += k; p += k; n -= k;
        if (c->used < 64) return;
        sha1_block(c->h, c->buf);
        c->used = 0;
    }
    while (n >= 64) { sha1_block(c->h, p); p += 64; n -= 64; }
    memcpy(c->buf, p, n);
    c->used = n;
}

void ms_sha1_final(ms_sha1_t *c, uint8_t out[20])
{
    uint64_t bits = c->n * 8;
    uint8_t pad = 0x80, z = 0, len[8];
    ms_sha1_update(c, &pad, 1);
    while (c->used != 56) ms_sha1_update(c, &z, 1);
    for (int i = 0; i < 8; i++) len[i] = (uint8_t)(bits >> (56 - 8 * i));
    ms_sha1_update(c, len, 8);
    for (int i = 0; i < 5; i++) {
        out[4 * i] = (uint8_t)(c->h[i] >> 24); out[4 * i + 1] = (uint8_t)(c->h[i] >> 16);
        out[4 * i + 2] = (uint8_t)(c->h[i] >> 8); out[4 * i + 3] = (uint8_t)c->h[i];
    }
}

void ms_sha1(const void *d, uint32_t n, uint8_t out[20])
{
    ms_sha1_t c;
    ms_sha1_init(&c);
    ms_sha1_update(&c, d, n);
    ms_sha1_final(&c, out);
}

/* ---- Locations.itdb.cbk ---- */
uint32_t ms_cbk_size(uint32_t loc_len) { return HASHAB_SIZE + 20 + (loc_len + 1023) / 1024 * 20; }

/* body = final(20) + per-KB hashes; returns final in body[0..20) */
static void cbk_body(const ms_cbuf_t *loc, uint8_t *body)
{
    uint8_t *hs = body + 20;
    uint32_t n = 0, len = loc->len;
    /* a 1 KB block never crosses a 64 KB segment */
    for (uint32_t i = 0; i < len; i += 1024, n++) {
        uint32_t k = len - i < 1024 ? len - i : 1024;
        ms_sha1(ms_cbuf_span(loc, i, k), k, hs + 20 * n);
    }
    ms_sha1(hs, 20 * n, body);
}

void ms_cbk_build(const ms_cbuf_t *loc, const uint8_t guid[8], uint8_t *out)
{
    uint8_t rnd[HASHAB_RANDOM_SIZE];
    cbk_body(loc, out + HASHAB_SIZE);
    ms_random(rnd, sizeof rnd);
    hashab_compute(out + HASHAB_SIZE, guid, rnd, out);
}

bool ms_cbk_verify(const ms_cbuf_t *loc, const uint8_t *cbk, uint32_t cbk_len, const uint8_t guid[8])
{
    uint32_t sz = ms_cbk_size(loc->len);
    if (cbk_len != sz) return false;
    uint8_t *body = malloc(sz - HASHAB_SIZE);
    if (!body) return false;
    cbk_body(loc, body);
    bool ok = !memcmp(body, cbk + HASHAB_SIZE, sz - HASHAB_SIZE) && hashab_verify(cbk, body, guid) == 1;
    free(body);
    return ok;
}

/* ---- iTunesCDB ---- */
static const uint16_t ZERO[5][2] = { { 0x18, 8 }, { 0x32, 20 }, { 0x58, 20 }, { 0x72, 46 }, { 0xAB, 57 } };

#define CDB_HDR 0xF4

static void cdb_sha(const ms_cbuf_t *f, uint8_t out[20])
{
    /* SHA1 of the file with the signature fields zeroed (all in the header) */
    uint8_t h[CDB_HDR];
    ms_cbuf_read(f, 0, h, CDB_HDR);
    for (int i = 0; i < 5; i++) memset(h + ZERO[i][0], 0, ZERO[i][1]);
    ms_sha1_t c;
    ms_sha1_init(&c);
    ms_sha1_update(&c, h, CDB_HDR);
    for (uint32_t off = CDB_HDR; off < f->len;) {
        uint32_t o = off & (MS_SEG - 1), k = MS_SEG - o;
        if (k > f->len - off) k = f->len - off;
        ms_sha1_update(&c, f->seg[off >> MS_SEG_BITS] + o, k);
        off += k;
    }
    ms_sha1_final(&c, out);
}

bool ms_cdb_verify(const ms_cbuf_t *f, const uint8_t guid[8])
{
    uint8_t h[20], hdr[CDB_HDR];
    if (f->len < CDB_HDR) return false;
    ms_cbuf_read(f, 0, hdr, CDB_HDR);
    if (memcmp(hdr, "mhbd", 4)) return false;
    cdb_sha(f, h);
    return hashab_verify(hdr + 0xAB, h, guid) == 1;
}

bool ms_cdb_sign(ms_cbuf_t *f, const uint8_t guid[8])
{
    uint8_t h[20], rnd[HASHAB_RANDOM_SIZE], sig[HASHAB_SIZE];
    static const uint8_t ver[2] = { 3, 0 };
    if (f->len < CDB_HDR || !ms_cbuf_pwrite(f, 0x30, ver, 2)) return false;
    cdb_sha(f, h);
    ms_random(rnd, sizeof rnd);
    hashab_compute(h, guid, rnd, sig);
    return ms_cbuf_pwrite(f, 0xAB, sig, HASHAB_SIZE);
}
