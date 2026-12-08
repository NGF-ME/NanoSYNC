/*
 * ms_cdb.c — the legacy iTunesCDB (zlib-compressed mhbd tree) kept in step
 * with the SQLite library, as tools/ipod_import.py does: parse the chunk tree,
 * add / remove tracks and their playlist entries, rebuild, compress, sign.
 * Unknown chunks are kept byte for byte.
 *
 * Memory: tracks (mhit), albums (mhia, mhii) and playlist entries (mhip) are
 * never edited inside, so each stays one opaque node over its bytes in the
 * decompressed body instead of a node per mhod. Rebuilding patches the
 * container headers in place and compresses straight from the tree, so the
 * serialized body never exists as a whole.
 */
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include "ms_cdb.h"
#include "ms_zlib.h"
#include "ms_sig.h"
#include "ms_plat.h"

typedef struct chunk {
    uint8_t tag[4];
    uint8_t *h;              /* header (containers/lists) or the whole chunk (leaves) */
    uint32_t hlen;           /* bytes at h */
    uint32_t hdr;            /* header length (opaque leaves: < hlen) */
    bool own;                /* h is malloc'd */
    bool is_list, is_leaf;
    struct chunk **kids;
    int nkids, cap;
} chunk_t;

struct ms_cdb {
    uint8_t *file;           /* original file (header source) */
    uint32_t hl;             /* mhbd header length */
    ms_cbuf_t body;          /* decompressed body; unchanged chunks point into it */
    chunk_t **sections;
    int nsec;
};

static bool tag_in(const uint8_t *t, const char *const *set, int n)
{
    for (int i = 0; i < n; i++) if (!memcmp(t, set[i], 4)) return true;
    return false;
}
static const char *const LISTS[] = { "mhla", "mhli", "mhlt", "mhlp", "mhlf" };
static const char *const CONTAINERS[] = { "mhsd", "mhit", "mhyp", "mhip", "mhia", "mhii" };
static const char *const OPAQUE[] = { "mhit", "mhip", "mhia", "mhii" };

static chunk_t *chunk_new(const uint8_t *tag, uint8_t *h, uint32_t hlen, bool own)
{
    chunk_t *c = calloc(1, sizeof *c);
    if (!c) return NULL;
    memcpy(c->tag, tag, 4);
    c->h = h;
    c->hlen = c->hdr = hlen;
    c->own = own;
    return c;
}

static bool kid_add(chunk_t *p, chunk_t *k)
{
    if (p->nkids == p->cap) {
        int nc = p->cap ? p->cap * 2 : 8;
        chunk_t **a = realloc(p->kids, sizeof(chunk_t *) * (size_t)nc);
        if (!a) return false;
        p->kids = a;
        p->cap = nc;
    }
    p->kids[p->nkids++] = k;
    return true;
}

static void chunk_free(chunk_t *c)
{
    if (!c) return;
    for (int i = 0; i < c->nkids; i++) chunk_free(c->kids[i]);
    free(c->kids);
    if (c->own) free(c->h);
    free(c);
}

/* [o, o+n) of the body: in place when it lies in one segment, else a copy */
static chunk_t *node(const ms_cbuf_t *b, uint32_t o, uint32_t n, const uint8_t *tag)
{
    uint8_t *h = (uint8_t *)ms_cbuf_span(b, o, n);
    bool own = false;
    if (!h) {
        h = malloc(n ? n : 1);
        if (!h) return NULL;
        ms_cbuf_read(b, o, h, n);
        own = true;
    }
    chunk_t *c = chunk_new(tag, h, n, own);
    if (!c && own) free(h);
    return c;
}

static chunk_t *parse(const ms_cbuf_t *b, uint32_t *off, int depth, bool *ok)
{
    uint32_t o = *off, len = b->len;
    uint8_t t[12];
    if (depth > 16 || o + 12 > len) { *ok = false; return NULL; }
    ms_cbuf_read(b, o, t, 12);
    uint32_t hl = ms_rd32le(t + 4), third = ms_rd32le(t + 8);
    if (tag_in(t, LISTS, 5)) {
        if (hl < 12 || hl > len - o) { *ok = false; return NULL; }
        chunk_t *c = node(b, o, hl, t);
        if (!c) { *ok = false; return NULL; }
        c->is_list = true;
        uint32_t p = o + hl;
        for (uint32_t i = 0; i < third && *ok; i++) {
            chunk_t *k = parse(b, &p, depth + 1, ok);
            if (k && !kid_add(c, k)) { chunk_free(k); *ok = false; }
        }
        *off = p;
        return c;
    }
    if (tag_in(t, OPAQUE, 4)) {
        if (hl < 16 || third > len - o || third < hl) { *ok = false; return NULL; }
        chunk_t *c = node(b, o, third, t);
        if (!c) { *ok = false; return NULL; }
        c->hdr = hl;
        c->is_leaf = true;
        *off = o + third;
        return c;
    }
    if (tag_in(t, CONTAINERS, 6)) {
        if (hl < 12 || third > len - o || third < hl) { *ok = false; return NULL; }
        uint32_t end = o + third;
        chunk_t *c = node(b, o, hl, t);
        if (!c) { *ok = false; return NULL; }
        uint32_t p = o + hl;
        while (p < end && *ok) {
            chunk_t *k = parse(b, &p, depth + 1, ok);
            if (k && !kid_add(c, k)) { chunk_free(k); *ok = false; }
        }
        if (p != end) *ok = false;
        *off = end;
        return c;
    }
    if (third < 8 || third > len - o) { *ok = false; return NULL; }
    chunk_t *c = node(b, o, third, t);
    if (!c) { *ok = false; return NULL; }
    c->is_leaf = true;
    *off = o + third;
    return c;
}

void ms_cdb_free(ms_cdb_t *c)
{
    if (!c) return;
    for (int i = 0; i < c->nsec; i++) chunk_free(c->sections[i]);
    free(c->sections);
    ms_cbuf_free(&c->body);
    free(c->file);
    free(c);
}

ms_cdb_t *ms_cdb_parse(ms_cbuf_t *f, char *err, int cap)
{
    ms_cdb_t *c = calloc(1, sizeof *c);
    uint8_t h[0x100];
    if (!c) { ms_cbuf_free(f); snprintf(err, cap, "内存不足"); return NULL; }
    if (f->len < 0xF4 || ms_cbuf_read(f, 0, h, 12) != 12 || memcmp(h, "mhbd", 4)) {
        ms_cbuf_free(f); snprintf(err, cap, "iTunesCDB 头部不是 mhbd"); ms_cdb_free(c); return NULL;
    }
    c->hl = ms_rd32le(h + 4);
    if (c->hl < 0xF4 || c->hl > f->len || c->hl > 0x10000) {
        ms_cbuf_free(f); snprintf(err, cap, "iTunesCDB 头部长度异常"); ms_cdb_free(c); return NULL;
    }
    /* keep only the header; the body is decompressed into chunks */
    c->file = malloc(c->hl);
    if (!c->file) { ms_cbuf_free(f); snprintf(err, cap, "内存不足"); ms_cdb_free(c); return NULL; }
    ms_cbuf_read(f, 0, c->file, c->hl);
    bool inf = ms_inflate(f, c->hl, &c->body);
    ms_cbuf_free(f);
    if (!inf) { snprintf(err, cap, "iTunesCDB 解压失败"); ms_cdb_free(c); return NULL; }
    uint32_t want = ms_rd32le(c->file + 0x14), off = 0;
    bool ok = want < 64;
    c->sections = ok ? calloc(want + 1, sizeof(chunk_t *)) : NULL;
    while (ok && c->sections && off < c->body.len && (uint32_t)c->nsec < want) {
        chunk_t *s = parse(&c->body, &off, 0, &ok);
        if (s) c->sections[c->nsec++] = s;
    }
    if (!ok || !c->sections || (uint32_t)c->nsec != want || off != c->body.len) {
        snprintf(err, cap, "iTunesCDB 结构无法解析");
        ms_cdb_free(c);
        return NULL;
    }
    return c;
}

static chunk_t *section(ms_cdb_t *c, uint32_t type)
{
    for (int i = 0; i < c->nsec; i++) if (ms_rd32le(c->sections[i]->h + 12) == type) return c->sections[i];
    return NULL;
}

static chunk_t *tracks(ms_cdb_t *c)
{
    chunk_t *s = section(c, 1);
    return s && s->nkids ? s->kids[0] : NULL;     /* mhlt */
}

int ms_cdb_track_count(ms_cdb_t *c)
{
    chunk_t *t = tracks(c);
    return t ? t->nkids : 0;
}

static uint32_t next_id(ms_cdb_t *c)
{
    uint32_t mx = 0;
    /* iterative walk */
    int sp = 0, cap = 256;
    chunk_t **stack = malloc(sizeof(chunk_t *) * (size_t)cap);
    if (!stack) return 0;
    for (int i = 0; i < c->nsec; i++) stack[sp++] = c->sections[i];
    while (sp) {
        chunk_t *k = stack[--sp];
        if (!memcmp(k->tag, "mhit", 4) || !memcmp(k->tag, "mhia", 4) || !memcmp(k->tag, "mhii", 4)) {
            uint32_t v = ms_rd32le(k->h + 0x10);
            if (v > mx) mx = v;
        }
        if (!memcmp(k->tag, "mhip", 4) && k->hdr >= 0x18) {
            uint32_t v = ms_rd32le(k->h + 0x14);
            if (v > mx) mx = v;
        }
        for (int i = 0; i < k->nkids; i++) {
            if (sp == cap) {
                cap *= 2;
                chunk_t **ns = realloc(stack, sizeof(chunk_t *) * (size_t)cap);
                if (!ns) { free(stack); return 0; }
                stack = ns;
            }
            stack[sp++] = k->kids[i];
        }
    }
    free(stack);
    return mx + 1;
}

static chunk_t *string_mhod(uint32_t type, const char *v)
{
    size_t n = ms_utf8_to_utf16le(v, NULL);
    uint8_t *b = calloc(1, 40 + n);
    if (!b) return NULL;
    memcpy(b, "mhod", 4);
    ms_wr32le(b + 4, 24);
    ms_wr32le(b + 8, (uint32_t)(40 + n));
    ms_wr32le(b + 12, type);
    ms_wr32le(b + 0x18, 1);
    ms_wr32le(b + 0x1c, (uint32_t)n);
    ms_wr32le(b + 0x20, 1);
    ms_utf8_to_utf16le(v, b + 40);
    chunk_t *c = chunk_new(b, b, (uint32_t)(40 + n), true);
    if (!c) { free(b); return NULL; }
    c->is_leaf = true;
    return c;
}

static const struct { uint32_t ftype; uint8_t b90; const char *kind; } FMT[] = {
    [MS_KIND_MP3] = { 0x4D503320, 0x0C, "MPEG 音频文件" },
    [MS_KIND_AAC] = { 0x4D344120, 0x33, "AAC 音频文件" },
    [MS_KIND_ALAC] = { 0x4D344120, 0x33, "Apple Lossless 音频文件" },
    [MS_KIND_WAV] = { 0x57415620, 0x16, "WAV 音频文件" },
    [MS_KIND_AIFF] = { 0x41494646, 0x16, "AIFF 音频文件" },
};

/* A track header for a library with no track to copy: the fields every track
   has in this firmware's libraries (written by iTunes and by earlier syncs
   alike); add_track fills in the rest. */
#define MHIT_HDR 0x270
static uint8_t *empty_track_header(void)
{
    uint8_t *h = calloc(1, MHIT_HDR);
    if (!h) return NULL;
    memcpy(h, "mhit", 4);
    ms_wr32le(h + 4, MHIT_HDR);
    memset(h + 0x134, 0x80, 6);
    h[0x168] = 1;
    h[0x20c] = 2;
    return h;
}

/* A master-playlist entry with no entry to copy: header and one type-100
   mhod (position 0; add_track makes it 1) */
#define MHIP_HDR 0x4c
#define MHIP_TOTAL (MHIP_HDR + 0x2c)
static uint8_t *empty_playlist_entry(void)
{
    uint8_t *e = calloc(1, MHIP_TOTAL);
    if (!e) return NULL;
    memcpy(e, "mhip", 4);
    ms_wr32le(e + 4, MHIP_HDR);
    ms_wr32le(e + 8, MHIP_TOTAL);
    ms_wr32le(e + 12, 1);
    uint8_t *m = e + MHIP_HDR;
    memcpy(m, "mhod", 4);
    ms_wr32le(m + 4, 0x18);
    ms_wr32le(m + 8, 0x2c);
    ms_wr32le(m + 12, 100);
    return e;
}

bool ms_cdb_add_track(ms_cdb_t *c, int64_t pid, const ms_song_t *s, const char *location)
{
    chunk_t *tl = tracks(c);
    if (!tl) { ms_log("cdb: no track list"); return false; }
    /* a copy of an existing track (one of a local file if there is one) */
    chunk_t *tmpl = tl->nkids ? tl->kids[0] : NULL;
    for (int i = 0; i < tl->nkids; i++) if (tl->kids[i]->hdr > 0xa4 && tl->kids[i]->h[0xa4] == 2) { tmpl = tl->kids[i]; break; }
    uint32_t hl = tmpl ? tmpl->hdr : MHIT_HDR;
    if (hl < 0xd4) { ms_log("cdb: template too short"); return false; }
    uint8_t *h = tmpl ? malloc(hl) : empty_track_header();
    if (!h) return false;
    if (tmpl) memcpy(h, tmpl->h, hl);
    uint32_t tid = next_id(c);
    uint32_t now = ms_unix_now() + 2082844800u;
    uint32_t n = (hl < 0x120 ? hl : 0x120) - 0x10;
    memset(h + 0x10, 0, n);
    if (hl > 0x1e0 + 4) ms_wr32le(h + 0x1e0, 0);
    if (hl > 0x1f4 + 4) ms_wr32le(h + 0x1f4, 0);
    uint32_t samples32 = (uint32_t)s->sample_rate;
    float srf = (float)s->sample_rate;
    uint32_t srbits;
    memcpy(&srbits, &srf, 4);
    ms_wr32le(h + 0x10, tid);
    ms_wr32le(h + 0x14, 1);
    ms_wr32le(h + 0x18, FMT[s->kind].ftype);
    h[0x1e] = s->compilation ? 1 : 0;
    ms_wr32le(h + 0x20, now);
    ms_wr32le(h + 0x24, s->size);
    ms_wr32le(h + 0x28, (uint32_t)(s->duration_ms + 0.5));
    ms_wr32le(h + 0x2c, (uint32_t)s->track_number);
    ms_wr32le(h + 0x30, (uint32_t)s->track_count);
    ms_wr32le(h + 0x34, (uint32_t)s->year);
    ms_wr32le(h + 0x38, (uint32_t)s->bitrate);
    ms_wr32le(h + 0x3c, samples32 << 16);
    ms_wr32le(h + 0x5c, (uint32_t)s->disc_number);
    ms_wr32le(h + 0x60, (uint32_t)s->disc_count);
    ms_wr32le(h + 0x68, now);
    ms_wr64le(h + 0x70, (uint64_t)pid);
    ms_wr16le(h + 0x7e, 0xFFFF);
    ms_wr32le(h + 0x88, srbits);
    h[0x90] = FMT[s->kind].b90;
    h[0xa4] = 2;
    ms_wr64le(h + 0xa8, (uint64_t)pid);
    h[0xb2] = 2;
    ms_wr64le(h + 0xbc, (uint64_t)(s->duration_ms / 1000.0 * s->sample_rate + 0.5));
    ms_wr32le(h + 0xd0, 1);
    if (hl >= 0x124) ms_wr32le(h + 0x120, 0);
    if (hl >= 0x130) ms_wr32le(h + 0x12c, s->size);
    chunk_t *t = chunk_new((const uint8_t *)"mhit", h, hl, true);
    if (!t) { free(h); return false; }
    char loc[300];
    snprintf(loc, sizeof loc, ":iPod_Control:Music:%s", location);
    for (char *p = loc; *p; p++) if (*p == '/') *p = ':';
    struct { uint32_t type; const char *v; } strs[] = {
        { 1, s->title }, { 4, s->artist }, { 22, s->album_artist }, { 3, s->album }, { 5, s->genre },
        { 12, s->composer }, { 6, FMT[s->kind].kind }, { 2, loc },
    };
    for (unsigned i = 0; i < sizeof strs / sizeof strs[0]; i++) {
        if (!strs[i].v || !*strs[i].v) continue;
        chunk_t *m = string_mhod(strs[i].type, strs[i].v);
        if (!m || !kid_add(t, m)) { chunk_free(m); chunk_free(t); return false; }
    }
    if (!kid_add(tl, t)) { chunk_free(t); return false; }

    /* playlist entries in the master playlists (mhyp byte 0x14 == 1) of sections 2 and 3 */
    for (uint32_t st = 2; st <= 3; st++) {
        chunk_t *sec = section(c, st);
        if (!sec || !sec->nkids) continue;
        chunk_t *pls = sec->kids[0];
        for (int i = 0; i < pls->nkids; i++) {
            chunk_t *pl = pls->kids[i];
            if (pl->hdr <= 0x14 || pl->h[0x14] != 1) continue;
            chunk_t *last = NULL;
            for (int k = pl->nkids - 1; k >= 0; k--) if (!memcmp(pl->kids[k]->tag, "mhip", 4)) { last = pl->kids[k]; break; }
            if (last && last->hdr < 0x34) continue;
            /* a copy of the last entry (header and mhods) with new ids */
            uint32_t hdr = last ? last->hdr : MHIP_HDR, total = last ? last->hlen : MHIP_TOTAL;
            uint8_t *ih = last ? malloc(total) : empty_playlist_entry();
            if (!ih) return false;
            if (last) memcpy(ih, last->h, total);
            ms_wr32le(ih + 0x14, next_id(c));
            ms_wr32le(ih + 0x18, tid);
            ms_wr32le(ih + 0x1c, now);
            ms_wr64le(ih + 0x2c, (uint64_t)pid);
            if (hdr >= 0x44) { uint64_t r; ms_random(&r, 8); ms_wr64le(ih + 0x3c, r); }
            for (uint32_t o = hdr; o + 12 <= total;) {
                uint32_t clen = ms_rd32le(ih + o + 8);
                if (memcmp(ih + o, "mhod", 4) || clen < 12 || clen > total - o) { free(ih); return false; }
                if (clen >= 0x1c && ms_rd32le(ih + o + 12) == 100)
                    ms_wr32le(ih + o + 0x18, ms_rd32le(ih + o + 0x18) + 1);     /* position */
                o += clen;
            }
            chunk_t *mhip = chunk_new((const uint8_t *)"mhip", ih, total, true);
            if (!mhip) { free(ih); return false; }
            mhip->hdr = hdr;
            mhip->is_leaf = true;
            if (!kid_add(pl, mhip)) { chunk_free(mhip); return false; }
        }
    }
    return true;
}

bool ms_cdb_delete_track(ms_cdb_t *c, int64_t pid)
{
    chunk_t *tl = tracks(c);
    if (!tl) return false;
    int idx = -1;
    for (int i = 0; i < tl->nkids; i++)
        if (tl->kids[i]->hdr >= 0x78 && (int64_t)ms_rd64le(tl->kids[i]->h + 0x70) == pid) { idx = i; break; }
    if (idx < 0) return true;      /* not in the CDB: nothing to do */
    chunk_t *t = tl->kids[idx];
    uint32_t id = ms_rd32le(t->h + 0x10);
    memmove(&tl->kids[idx], &tl->kids[idx + 1], sizeof(chunk_t *) * (size_t)(tl->nkids - idx - 1));
    tl->nkids--;
    chunk_free(t);
    for (uint32_t st = 2; st <= 3; st++) {
        chunk_t *sec = section(c, st);
        if (!sec || !sec->nkids) continue;
        chunk_t *pls = sec->kids[0];
        for (int i = 0; i < pls->nkids; i++) {
            chunk_t *pl = pls->kids[i];
            int w = 0;
            for (int k = 0; k < pl->nkids; k++) {
                chunk_t *e = pl->kids[k];
                if (!memcmp(e->tag, "mhip", 4) && e->hdr >= 0x1c && ms_rd32le(e->h + 0x18) == id) { chunk_free(e); continue; }
                pl->kids[w++] = e;
            }
            pl->nkids = w;
        }
    }
    return true;
}

/* Set the lengths and counts in every container header (in place: the tree
   owns these bytes) and return the chunk's serialized size. */
static uint32_t prep(chunk_t *c)
{
    if (c->is_leaf) return c->hlen;
    uint32_t total = c->hlen, mhods = 0, mhips = 0;
    for (int i = 0; i < c->nkids; i++) {
        total += prep(c->kids[i]);
        if (!memcmp(c->kids[i]->tag, "mhod", 4)) mhods++;
        if (!memcmp(c->kids[i]->tag, "mhip", 4)) mhips++;
    }
    if (c->is_list) { ms_wr32le(c->h + 8, (uint32_t)c->nkids); return total; }
    ms_wr32le(c->h + 8, total);
    if (c->hlen >= 16 && (!memcmp(c->tag, "mhit", 4) || !memcmp(c->tag, "mhia", 4) ||
                          !memcmp(c->tag, "mhii", 4) || !memcmp(c->tag, "mhip", 4)))
        ms_wr32le(c->h + 12, mhods);
    if (c->hlen >= 20 && !memcmp(c->tag, "mhyp", 4)) {
        ms_wr32le(c->h + 12, mhods);
        ms_wr32le(c->h + 16, mhips);
    }
    return total;
}

/* the serialized body, read front to back without building it */
typedef struct { const chunk_t *c; int next; } frame_t;
typedef struct {
    ms_cdb_t *cdb;
    int sec;                 /* next section */
    frame_t st[20];          /* open containers */
    int sp;
    const uint8_t *p;        /* bytes being handed out */
    uint32_t left;
} walk_t;

static int32_t walk_read(void *ctx, uint8_t *dst, uint32_t n)
{
    walk_t *w = ctx;
    uint32_t done = 0;
    while (done < n) {
        if (w->left) {
            uint32_t k = w->left < n - done ? w->left : n - done;
            memcpy(dst + done, w->p, k);
            w->p += k;
            w->left -= k;
            done += k;
            continue;
        }
        const chunk_t *c = NULL;
        while (w->sp && !c) {           /* the next child of the innermost container */
            frame_t *f = &w->st[w->sp - 1];
            if (f->next < f->c->nkids) c = f->c->kids[f->next++];
            else w->sp--;
        }
        if (!c) {
            if (w->sec >= w->cdb->nsec) break;
            c = w->cdb->sections[w->sec++];
        }
        w->p = c->h;
        w->left = c->hlen;
        if (!c->is_leaf && c->nkids) {
            if (w->sp == (int)(sizeof w->st / sizeof w->st[0])) return -1;
            w->st[w->sp++] = (frame_t){ c, 0 };
        }
    }
    return (int32_t)done;
}

bool ms_cdb_build(ms_cdb_t *c, const uint8_t guid[8], ms_cbuf_t *out)
{
    for (int i = 0; i < c->nsec; i++) prep(c->sections[i]);
    ms_cbuf_free(out);
    walk_t *w = calloc(1, sizeof *w);
    if (!w) return false;
    w->cdb = c;
    bool ok = ms_cbuf_put(out, c->file, c->hl) && ms_deflate_from(walk_read, w, out);
    free(w);
    if (!ok) return false;
    uint8_t t[4];
    ms_wr32le(t, out->len);
    ok = ms_cbuf_pwrite(out, 8, t, 4);
    ms_wr32le(t, (uint32_t)c->nsec);
    ok = ok && ms_cbuf_pwrite(out, 0x14, t, 4);
    return ok && ms_cdb_sign(out, guid);
}

int ms_cdb_count_file(const ms_cbuf_t *f)
{
    ms_cbuf_t cp = { 0 };
    char err[64];
    for (uint32_t i = 0; i < f->nseg; i++) {
        uint32_t off = i << MS_SEG_BITS, k = f->len - off < MS_SEG ? f->len - off : MS_SEG;
        if (!ms_cbuf_put(&cp, f->seg[i], k)) { ms_cbuf_free(&cp); return -1; }
    }
    ms_cdb_t *c = ms_cdb_parse(&cp, err, sizeof err);
    if (!c) return -1;
    int n = ms_cdb_track_count(c);
    ms_cdb_free(c);
    return n;
}
