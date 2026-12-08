/*
 * ms_song.c — read tags and stream parameters of the formats the iPod nano 7
 * plays (MP3, AAC / Apple Lossless in .m4a, WAV, AIFF) with sequential reads
 * only (the iPod's file object cannot seek). Fills the same fields
 * tools/ipod_import.py takes from ffprobe.
 */
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include "ms_song.h"
#include "ms_plat.h"
#include "ms_util.h"
#include "ms_tables.h"

/* ===================================================================== stream */
#define ST_BUF 16384
typedef struct {
    ms_reader_t *r;          /* NULL: memory stream over mem/memlen */
    const uint8_t *mem;
    uint32_t memlen;
    uint8_t *buf;
    uint32_t have, at;       /* buffered bytes, read offset in buf */
    uint64_t pos;            /* absolute position of the next byte */
    bool eof, err;
} st_t;

static bool st_open(st_t *s, const char *path)
{
    memset(s, 0, sizeof *s);
    s->buf = malloc(ST_BUF);
    if (!s->buf) return false;
    s->r = ms_ropen(path);
    if (!s->r) { free(s->buf); return false; }
    return true;
}

static void st_mem(st_t *s, const uint8_t *p, uint32_t n)
{
    memset(s, 0, sizeof *s);
    s->mem = p;
    s->memlen = n;
}

static void st_close(st_t *s)
{
    if (s->r) ms_rclose(s->r);
    free(s->buf);
    s->r = NULL;
    s->buf = NULL;
}

static bool st_fill(st_t *s)
{
    if (s->eof || s->err || !s->r) return false;
    int32_t n = ms_rread(s->r, s->buf, ST_BUF);
    if (n < 0) { s->err = true; return false; }
    if (n == 0) { s->eof = true; return false; }
    s->have = (uint32_t)n;
    s->at = 0;
    return true;
}

/* read exactly n bytes (fewer only at end); returns bytes read */
static uint32_t st_read(st_t *s, void *out, uint32_t n)
{
    uint8_t *o = out;
    uint32_t got = 0;
    if (!s->r) {
        uint32_t avail = s->pos < s->memlen ? s->memlen - (uint32_t)s->pos : 0;
        if (n > avail) n = avail;
        memcpy(o, s->mem + s->pos, n);
        s->pos += n;
        return n;
    }
    while (got < n) {
        if (s->at >= s->have && !st_fill(s)) break;
        uint32_t k = s->have - s->at < n - got ? s->have - s->at : n - got;
        memcpy(o + got, s->buf + s->at, k);
        s->at += k;
        got += k;
    }
    s->pos += got;
    return got;
}

static bool st_skip(st_t *s, uint64_t n)
{
    if (!s->r) {
        if (s->pos + n > s->memlen) { s->pos = s->memlen; return false; }
        s->pos += n;
        return true;
    }
    while (n) {
        if (s->at >= s->have && !st_fill(s)) return false;
        uint32_t k = s->have - s->at < n ? s->have - s->at : (uint32_t)n;
        s->at += k;
        s->pos += k;
        n -= k;
    }
    return true;
}

/* read n bytes into a new buffer (NULL on short read / no memory) */
static uint8_t *st_take(st_t *s, uint32_t n)
{
    uint8_t *p = malloc(n + 2);
    if (!p) return NULL;
    if (st_read(s, p, n) != n) { free(p); return NULL; }
    p[n] = p[n + 1] = 0;
    return p;
}

/* ===================================================================== text */
static char *from_latin1(const uint8_t *p, size_t n)
{
    char *o = malloc(n * 2 + 1), *q = o;
    if (!o) return NULL;
    for (size_t i = 0; i < n && p[i]; i++) q += ms_utf8_put(q, p[i]);
    *q = 0;
    return o;
}

/* Many Chinese tags store GBK in "Latin-1" fields. Decode as GBK when every
   high byte forms a valid pair and most pairs are CJK. */
static char *from_gbk(const uint8_t *p, size_t n)
{
    char *o = malloc(n * 2 + 1), *q = o;
    size_t pairs = 0, cjk = 0;
    if (!o) return NULL;
    for (size_t i = 0; i < n && p[i];) {
        if (p[i] < 0x80) { *q++ = (char)p[i++]; continue; }
        if (p[i] == 0x80 || p[i] == 0xFF || i + 1 >= n || p[i + 1] < 0x40 || p[i + 1] == 0x7F || p[i + 1] == 0xFF) { free(o); return NULL; }
        uint16_t u = ms_gbk[(p[i] - 0x81) * 191 + (p[i + 1] - 0x40)];
        if (!u) { free(o); return NULL; }
        pairs++;
        if ((u >= 0x3000 && u <= 0x9FFF) || (u >= 0xFF00 && u <= 0xFFEF)) cjk++;
        q += ms_utf8_put(q, u);
        i += 2;
    }
    *q = 0;
    if (pairs && cjk * 2 < pairs) { free(o); return NULL; }
    return o;
}

static char *from_legacy(const uint8_t *p, size_t n)
{
    size_t len = 0;
    bool high = false;
    while (len < n && p[len]) { if (p[len] >= 0x80) high = true; len++; }
    if (!high) return ms_strndup((const char *)p, len);
    if (ms_utf8_valid(p, len)) return ms_strndup((const char *)p, len);
    char *g = from_gbk(p, len);
    return g ? g : from_latin1(p, len);
}

static char *from_utf16(const uint8_t *p, size_t n, int be)   /* be: -1 = BOM decides */
{
    if (be < 0) {
        be = 0;
        if (n >= 2 && p[0] == 0xFE && p[1] == 0xFF) { be = 1; p += 2; n -= 2; }
        else if (n >= 2 && p[0] == 0xFF && p[1] == 0xFE) { p += 2; n -= 2; }
    }
    char *o = malloc(n / 2 * 3 + 4), *q = o;
    if (!o) return NULL;
    for (size_t i = 0; i + 1 < n; i += 2) {
        uint32_t c = be ? (uint32_t)(p[i] << 8 | p[i + 1]) : (uint32_t)(p[i] | p[i + 1] << 8);
        if (!c) break;
        if (c >= 0xD800 && c < 0xDC00 && i + 3 < n) {
            uint32_t d = be ? (uint32_t)(p[i + 2] << 8 | p[i + 3]) : (uint32_t)(p[i + 2] | p[i + 3] << 8);
            if (d >= 0xDC00 && d < 0xE000) { c = 0x10000 + ((c - 0xD800) << 10) + (d - 0xDC00); i += 2; }
        }
        q += ms_utf8_put(q, c);
    }
    *q = 0;
    return o;
}

/* trimmed copy, NULL when empty */
static char *clean(char *s)
{
    if (!s) return NULL;
    char *t = ms_trim_dup(s, strlen(s));
    free(s);
    return t;
}

static void set(char **dst, char *v)
{
    v = clean(v);
    if (!v) return;
    free(*dst);
    *dst = v;
}

static void set_if_empty(char **dst, char *v)
{
    if (*dst) { free(v); return; }
    set(dst, v);
}

static int num_prefix(const char *s)
{
    int v = 0;
    if (!s) return 0;
    while (*s == ' ') s++;
    while (*s >= '0' && *s <= '9') { v = v * 10 + (*s - '0'); if (v > 100000) break; s++; }
    return v;
}

/* "3/12" -> 3, 12 */
static void pair(const char *s, int *a, int *b)
{
    if (!s) return;
    *a = num_prefix(s);
    const char *sl = strchr(s, '/');
    *b = sl ? num_prefix(sl + 1) : 0;
}

static const char *const GENRES[] = {
    "Blues", "Classic Rock", "Country", "Dance", "Disco", "Funk", "Grunge", "Hip-Hop", "Jazz", "Metal",
    "New Age", "Oldies", "Other", "Pop", "R&B", "Rap", "Reggae", "Rock", "Techno", "Industrial",
    "Alternative", "Ska", "Death Metal", "Pranks", "Soundtrack", "Euro-Techno", "Ambient", "Trip-Hop", "Vocal", "Jazz+Funk",
    "Fusion", "Trance", "Classical", "Instrumental", "Acid", "House", "Game", "Sound Clip", "Gospel", "Noise",
    "Alternative Rock", "Bass", "Soul", "Punk", "Space", "Meditative", "Instrumental Pop", "Instrumental Rock", "Ethnic", "Gothic",
    "Darkwave", "Techno-Industrial", "Electronic", "Pop-Folk", "Eurodance", "Dream", "Southern Rock", "Comedy", "Cult", "Gangsta",
    "Top 40", "Christian Rap", "Pop/Funk", "Jungle", "Native American", "Cabaret", "New Wave", "Psychedelic", "Rave", "Showtunes",
    "Trailer", "Lo-Fi", "Tribal", "Acid Punk", "Acid Jazz", "Polka", "Retro", "Musical", "Rock & Roll", "Hard Rock",
    "Folk", "Folk-Rock", "National Folk", "Swing", "Fast Fusion", "Bebop", "Latin", "Revival", "Celtic", "Bluegrass",
    "Avantgarde", "Gothic Rock", "Progressive Rock", "Psychedelic Rock", "Symphonic Rock", "Slow Rock", "Big Band", "Chorus", "Easy Listening", "Acoustic",
    "Humour", "Speech", "Chanson", "Opera", "Chamber Music", "Sonata", "Symphony", "Booty Bass", "Primus", "Porn Groove",
    "Satire", "Slow Jam", "Club", "Tango", "Samba", "Folklore", "Ballad", "Power Ballad", "Rhythmic Soul", "Freestyle",
    "Duet", "Punk Rock", "Drum Solo", "A Cappella", "Euro-House", "Dance Hall", "Goa", "Drum & Bass", "Club-House", "Hardcore",
    "Terror", "Indie", "BritPop", "Negerpunk", "Polsk Punk", "Beat", "Christian Gangsta Rap", "Heavy Metal", "Black Metal", "Crossover",
    "Contemporary Christian", "Christian Rock", "Merengue", "Salsa", "Thrash Metal", "Anime", "JPop", "Synthpop",
};
#define NGENRES ((int)(sizeof GENRES / sizeof GENRES[0]))

static char *genre_name(char *g)
{
    /* "(13)", "(13)Pop", "13" -> ID3v1 names */
    if (!g) return NULL;
    const char *p = g;
    if (*p == '(') {
        int v = num_prefix(p + 1);
        const char *e = strchr(p, ')');
        if (e && e[1]) { char *r = ms_strdup(e + 1); free(g); return r; }
        if (e && p[1] >= '0' && p[1] <= '9' && v < NGENRES) { free(g); return ms_strdup(GENRES[v]); }
        return g;
    }
    bool digits = *p != 0;
    for (const char *q = p; *q; q++) if (*q < '0' || *q > '9') digits = false;
    if (digits) {
        int v = num_prefix(p);
        if (v < NGENRES) { free(g); return ms_strdup(GENRES[v]); }
    }
    return g;
}

/* ===================================================================== ID3v2 */
static char *id3_text(const uint8_t *d, uint32_t n)
{
    if (n < 1) return NULL;
    uint8_t enc = d[0];
    d++; n--;
    switch (enc) {
    case 1: return from_utf16(d, n, -1);
    case 2: return from_utf16(d, n, 1);
    case 3: return ms_strndup((const char *)d, strnlen((const char *)d, n));
    default: return from_legacy(d, n);
    }
}

/* COMM / COM: enc, lang[3], description\0, text */
static char *id3_comment(const uint8_t *d, uint32_t n)
{
    if (n < 5) return NULL;
    uint8_t enc = d[0];
    const uint8_t *p = d + 4, *end = d + n;
    bool wide = enc == 1 || enc == 2;
    const uint8_t *q = p;
    if (wide) { while (q + 1 < end && (q[0] || q[1])) q += 2; }
    else { while (q < end && *q) q++; }
    bool has_desc = q > p;
    if (wide) { if (q + 1 < end) q += 2; else return NULL; }
    else { if (q < end) q++; else return NULL; }
    if (has_desc) return NULL;          /* iTunNORM etc. */
    uint8_t *tmp = malloc((size_t)(end - q) + 1);
    if (!tmp) return NULL;
    tmp[0] = enc;
    memcpy(tmp + 1, q, (size_t)(end - q));
    char *r = id3_text(tmp, (uint32_t)(end - q) + 1);
    free(tmp);
    return r;
}

static void id3_frame(ms_song_t *s, const char *id, const uint8_t *d, uint32_t n)
{
#define IS(a, b) (!strcmp(id, a) || !strcmp(id, b))
    if (IS("TIT2", "TT2")) set(&s->title, id3_text(d, n));
    else if (IS("TPE1", "TP1")) set(&s->artist, id3_text(d, n));
    else if (IS("TALB", "TAL")) set(&s->album, id3_text(d, n));
    else if (IS("TPE2", "TP2")) set(&s->album_artist, id3_text(d, n));
    else if (IS("TCON", "TCO")) set(&s->genre, genre_name(clean(id3_text(d, n))));
    else if (IS("TCOM", "TCM")) set(&s->composer, id3_text(d, n));
    else if (IS("COMM", "COM")) set_if_empty(&s->comment, id3_comment(d, n));
    else if (IS("TSOT", "TST")) set(&s->sort_title, id3_text(d, n));
    else if (IS("TSOP", "TSP")) set(&s->sort_artist, id3_text(d, n));
    else if (IS("TSOA", "TSA")) set(&s->sort_album, id3_text(d, n));
    else if (IS("TSO2", "TS2")) set(&s->sort_album_artist, id3_text(d, n));
    else if (IS("TRCK", "TRK") || IS("TPOS", "TPA") || IS("TYER", "TYE") || IS("TDRC", "TCP") || !strcmp(id, "TCMP") || IS("TLEN", "TLE")) {
        char *t = clean(id3_text(d, n));
        if (!t) return;
        if (IS("TRCK", "TRK")) pair(t, &s->track_number, &s->track_count);
        else if (IS("TPOS", "TPA")) pair(t, &s->disc_number, &s->disc_count);
        else if (IS("TYER", "TYE") || !strcmp(id, "TDRC")) { int y = num_prefix(t); if (y > 0 && y < 10000) s->year = y; }
        else if (IS("TCMP", "TCP")) s->compilation = t[0] == '1';
        else if (IS("TLEN", "TLE")) { int ms = num_prefix(t); if (ms > 0 && s->duration_ms <= 0) s->duration_ms = ms; }
        free(t);
    }
#undef IS
}

static bool wanted(const char *id)
{
    static const char *const W[] = { "TIT2", "TPE1", "TALB", "TPE2", "TCON", "TCOM", "COMM", "TSOT", "TSOP", "TSOA",
                                     "TSO2", "TRCK", "TPOS", "TYER", "TDRC", "TCMP", "TLEN",
                                     "TT2", "TP1", "TAL", "TP2", "TCO", "TCM", "COM", "TST", "TSP", "TSA", "TS2",
                                     "TRK", "TPA", "TYE", "TCP", "TLE" };
    for (unsigned i = 0; i < sizeof W / sizeof W[0]; i++) if (!strcmp(id, W[i])) return true;
    return false;
}

static uint32_t syncsafe(const uint8_t *p) { return (uint32_t)(p[0] & 0x7F) << 21 | (p[1] & 0x7F) << 14 | (p[2] & 0x7F) << 7 | (p[3] & 0x7F); }

static uint32_t unsync(uint8_t *p, uint32_t n)
{
    uint32_t o = 0;
    for (uint32_t i = 0; i < n; i++) {
        p[o++] = p[i];
        if (p[i] == 0xFF && i + 1 < n && p[i + 1] == 0) i++;
    }
    return o;
}

#define MAX_FRAME (512u * 1024u)

/* Frames from a stream positioned just after the 10-byte header; consumes `size` bytes. */
static void id3_frames(st_t *st, ms_song_t *s, int ver, uint32_t size)
{
    uint64_t end = st->pos + size;
    int hl = ver == 2 ? 6 : 10;
    while (st->pos + (uint64_t)hl <= end) {
        uint8_t h[10];
        if (st_read(st, h, (uint32_t)hl) != (uint32_t)hl) return;
        if (!h[0]) break;      /* padding */
        char id[5] = { 0 };
        uint32_t fs;
        uint16_t flags = 0;
        if (ver == 2) { memcpy(id, h, 3); fs = (uint32_t)h[3] << 16 | h[4] << 8 | h[5]; }
        else {
            memcpy(id, h, 4);
            fs = ver == 4 ? syncsafe(h + 4) : ms_rd32be(h + 4);
            if (ver == 4 && (h[4] | h[5] | h[6] | h[7]) & 0x80) fs = ms_rd32be(h + 4);   /* non-syncsafe v2.4 writer */
            flags = (uint16_t)(h[8] << 8 | h[9]);
        }
        for (int i = 0; id[i]; i++) if (!((id[i] >= 'A' && id[i] <= 'Z') || (id[i] >= '0' && id[i] <= '9'))) return;
        if (st->pos + fs > end) return;
        bool compressed = ver == 3 ? (flags & 0x80) : ver == 4 ? (flags & 0x08) : false;
        bool encrypted = ver == 3 ? (flags & 0x40) : ver == 4 ? (flags & 0x04) : false;
        if (!wanted(id) || fs > MAX_FRAME || compressed || encrypted || fs == 0) {
            if (!st_skip(st, fs)) return;
            continue;
        }
        uint8_t *d = st_take(st, fs);
        if (!d) return;
        uint8_t *p = d;
        uint32_t n = fs;
        if (ver == 3 && (flags & 0x20) && n) { p++; n--; }                 /* group id */
        if (ver == 4 && (flags & 0x40) && n) { p++; n--; }                 /* group id */
        if (ver == 4 && (flags & 0x01) && n >= 4) { p += 4; n -= 4; }      /* data length indicator */
        if (ver == 4 && (flags & 0x02)) n = unsync(p, n);
        p[n] = 0;
        id3_frame(s, id, p, n);
        free(d);
    }
    if (st->pos < end) st_skip(st, end - st->pos);
}

/* Parse an ID3v2 tag at the stream's position. Returns total tag bytes (0: none). */
static uint32_t id3v2(st_t *st, ms_song_t *s, const uint8_t hdr10[10])
{
    const uint8_t *h = hdr10;
    if (memcmp(h, "ID3", 3) || h[3] < 2 || h[3] > 4 || (h[6] | h[7] | h[8] | h[9]) & 0x80) return 0;
    int ver = h[3];
    uint8_t flags = h[5];
    uint32_t size = syncsafe(h + 6);
    uint32_t total = 10 + size + ((ver == 4 && (flags & 0x10)) ? 10 : 0);
    if ((flags & 0x80) && ver < 4) {
        /* whole-tag unsynchronisation: de-unsync in memory */
        if (size > 8u * 1024 * 1024) { st_skip(st, total - 10); return total; }
        uint8_t *d = st_take(st, size);
        if (!d) { return total; }
        uint32_t n = unsync(d, size);
        st_t m;
        st_mem(&m, d, n);
        if (flags & 0x40 && ver == 3 && n >= 4) st_skip(&m, 4 + ms_rd32be(d));
        id3_frames(&m, s, ver, n - (uint32_t)m.pos);
        free(d);
        if (total > 10 + size) st_skip(st, total - 10 - size);
        return total;
    }
    uint64_t start = st->pos;
    if (flags & 0x40) {
        uint8_t e[4];
        if (st_read(st, e, 4) != 4) return total;
        uint32_t el = ver == 4 ? syncsafe(e) : ms_rd32be(e);
        st_skip(st, ver == 4 ? (el > 4 ? el - 4 : 0) : el);
    }
    uint32_t used = (uint32_t)(st->pos - start);
    if (used < size) id3_frames(st, s, ver, size - used);
    if (st->pos < start + size) st_skip(st, start + size - st->pos);
    if (total > 10 + size) st_skip(st, total - 10 - size);
    return total;
}

static void id3v1(ms_song_t *s, const uint8_t t[128])
{
    if (memcmp(t, "TAG", 3)) return;
    if (!s->title || s->title_from_name) {
        char *v = clean(from_legacy(t + 3, 30));
        if (v) { free(s->title); s->title = v; s->title_from_name = false; }
    }
    if (!s->artist) set(&s->artist, from_legacy(t + 33, 30));
    if (!s->album) set(&s->album, from_legacy(t + 63, 30));
    if (!s->year) { char y[5]; memcpy(y, t + 93, 4); y[4] = 0; s->year = num_prefix(y); }
    if (!s->track_number && t[125] == 0 && t[126]) s->track_number = t[126];
    if (!s->genre && t[127] < NGENRES) s->genre = ms_strdup(GENRES[t[127]]);
}

/* ===================================================================== MP3 */
static const uint16_t BR_V1L3[16] = { 0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 0 };
static const uint16_t BR_V2L3[16] = { 0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160, 0 };
static const uint16_t SR[3][3] = { { 44100, 48000, 32000 }, { 22050, 24000, 16000 }, { 11025, 12000, 8000 } };

typedef struct { int ver; /* 0 = MPEG1, 1 = MPEG2, 2 = MPEG2.5 */ int br, sr, len, spf, mono; } mp3hdr_t;

static bool mp3_header(const uint8_t *h, mp3hdr_t *m)
{
    if (h[0] != 0xFF || (h[1] & 0xE0) != 0xE0) return false;
    int vb = h[1] >> 3 & 3, layer = h[1] >> 1 & 3;
    if (vb == 1 || layer != 1) return false;               /* reserved version / not layer III */
    int bri = h[2] >> 4, sri = h[2] >> 2 & 3, pad = h[2] >> 1 & 1;
    if (bri == 0 || bri == 15 || sri == 3) return false;
    m->ver = vb == 3 ? 0 : vb == 2 ? 1 : 2;
    m->br = m->ver == 0 ? BR_V1L3[bri] : BR_V2L3[bri];
    m->sr = SR[m->ver][sri];
    m->spf = m->ver == 0 ? 1152 : 576;
    m->len = (m->ver == 0 ? 144000 : 72000) * m->br / m->sr + pad;
    m->mono = (h[3] >> 6) == 3;
    return true;
}

static bool parse_mp3(st_t *st, ms_song_t *s, char *why, int cap)
{
    uint8_t h[10];
    uint32_t tag = 0;
    if (st_read(st, h, 10) != 10) { snprintf(why, cap, "文件太短"); return false; }
    /* ID3v2 (some files carry two tags back to back) */
    while (!memcmp(h, "ID3", 3) && id3v2(st, s, h)) {
        if (st_read(st, h, 10) != 10) { snprintf(why, cap, "只有标签，没有音频"); return false; }
        tag = (uint32_t)st->pos - 10;   /* h now holds the first 10 bytes after the tag */
    }
    s->mp3_audio_start = tag;
    /* find the first frame: a header followed by another one */
    uint32_t win = 128 * 1024;
    uint8_t *b = malloc(win + 10);
    if (!b) { snprintf(why, cap, "内存不足"); return false; }
    memcpy(b, h, 10);
    uint32_t n = 10 + st_read(st, b + 10, win);
    mp3hdr_t m = { 0 };
    uint32_t off = 0;
    bool found = false;
    for (; off + 4 <= n; off++) {
        if (!mp3_header(b + off, &m)) continue;
        mp3hdr_t m2;
        if (off + (uint32_t)m.len + 4 <= n) {
            if (mp3_header(b + off + m.len, &m2) && m2.sr == m.sr && m2.ver == m.ver) { found = true; break; }
            continue;
        }
        found = off + (uint32_t)m.len >= n;   /* single frame at the end of the window */
        if (found) break;
    }
    if (!found) {
        bool adts = false;
        for (uint32_t i = 0; i + 1 < n && i < 4096; i++) if (b[i] == 0xFF && (b[i + 1] & 0xF6) == 0xF0) { adts = true; break; }
        bool flac = n >= 4 && !memcmp(b, "fLaC", 4);
        free(b);
        snprintf(why, cap, flac ? "实际是 FLAC 文件" : adts ? "实际是 AAC 裸流，需封装为 .m4a" : "无法识别的 MP3 音频");
        return false;
    }
    s->mp3_audio_start = tag + off;
    s->sample_rate = m.sr;
    s->channels = m.mono ? 1 : 2;
    s->bitrate = m.br;
    /* Xing / Info / VBRI */
    const uint8_t *f = b + off;
    uint32_t side = m.ver == 0 ? (m.mono ? 17 : 32) : (m.mono ? 9 : 17);
    uint32_t frames = 0, bytes = 0;
    if (off + 4 + side + 16 <= n && (!memcmp(f + 4 + side, "Xing", 4) || !memcmp(f + 4 + side, "Info", 4))) {
        const uint8_t *x = f + 4 + side + 4;
        uint32_t fl = ms_rd32be(x);
        x += 4;
        if (fl & 1) { frames = ms_rd32be(x); x += 4; }
        if (fl & 2) bytes = ms_rd32be(x);
    } else if (off + 4 + 32 + 26 <= n && !memcmp(f + 36, "VBRI", 4)) {
        bytes = ms_rd32be(f + 36 + 10);
        frames = ms_rd32be(f + 36 + 14);
    }
    free(b);
    if (frames) {
        double secs = (double)frames * m.spf / m.sr;
        s->duration_ms = secs * 1000.0;
        if (bytes && secs > 0) s->bitrate = (int)(bytes * 8.0 / secs / 1000.0 + 0.5);
        else if (secs > 0) s->bitrate = (int)((s->size - s->mp3_audio_start) * 8.0 / secs / 1000.0 + 0.5);
        s->mp3_estimated = false;
    } else {
        /* constant bitrate estimate now; exact count while copying */
        s->duration_ms = (double)(s->size - s->mp3_audio_start) * 8.0 / m.br;
        s->mp3_estimated = true;
    }
    s->need_id3v1 = !s->title;
    s->kind = MS_KIND_MP3;
    s->ext = ".mp3";
    return true;
}

void ms_mp3_scan_init(ms_mp3_scan_t *m, uint32_t audio_start)
{
    memset(m, 0, sizeof *m);
    m->skip = audio_start;
}

void ms_mp3_scan_feed(ms_mp3_scan_t *m, const uint8_t *p, uint32_t n)
{
    /* keep the last 128 bytes for ID3v1 */
    if (n >= 128) { memcpy(m->tail, p + n - 128, 128); m->tail_have = 128; }
    else {
        uint32_t keep = m->tail_have + n > 128 ? 128 - n : m->tail_have;
        memmove(m->tail, m->tail + m->tail_have - keep, keep);
        memcpy(m->tail + keep, p, n);
        m->tail_have = keep + n;
    }
    uint32_t i = 0;
    while (i < n) {
        if (m->pos < m->skip) {
            uint64_t k = m->skip - m->pos;
            if (k > n - i) k = n - i;
            i += (uint32_t)k;
            m->pos += k;
            continue;
        }
        if (m->lost) return;
        if (m->frame_left) {
            uint32_t k = m->frame_left < n - i ? m->frame_left : n - i;
            m->frame_left -= k;
            i += k;
            m->pos += k;
            continue;
        }
        m->hdr[m->hdr_have++] = p[i++];
        m->pos++;
        if (m->hdr_have < 4) continue;
        mp3hdr_t h;
        m->hdr_have = 0;
        if (!mp3_header(m->hdr, &h)) {
            if (!memcmp(m->hdr, "TAG", 3) || !memcmp(m->hdr, "APET", 4) || !memcmp(m->hdr, "LYRI", 4)) m->lost = true;
            else if (m->frames == 0) { memmove(m->hdr, m->hdr + 1, 3); m->hdr_have = 3; }   /* resync */
            else m->lost = true;
            continue;
        }
        if (m->frames == 0) m->sample_rate = h.sr;
        m->frames++;
        m->samples += (uint64_t)h.spf;
        m->audio_bytes += (uint64_t)h.len;
        m->frame_left = (uint32_t)h.len - 4;
    }
}

void ms_mp3_scan_finish(ms_mp3_scan_t *m, ms_song_t *s)
{
    if (s->need_id3v1 && m->tail_have == 128) id3v1(s, m->tail);
    if (s->mp3_estimated && m->frames > 10 && m->sample_rate) {
        double secs = (double)m->samples / m->sample_rate;
        s->duration_ms = secs * 1000.0;
        if (secs > 0) s->bitrate = (int)(m->audio_bytes * 8.0 / secs / 1000.0 + 0.5);
        s->mp3_estimated = false;
    }
}

/* ===================================================================== MP4 */
typedef struct {
    ms_song_t *s;
    bool sound;              /* inside a 'soun' track */
    bool have_sound;
    uint32_t codec;          /* stsd entry type of the sound track */
    uint32_t mdhd_scale;
    uint64_t mdhd_dur;
    uint32_t mvhd_scale;
    uint64_t mvhd_dur;
    uint32_t esds_avg;
    uint32_t alac_rate;
    uint64_t mdat;
} mp4_t;

#define FOURCC(a, b, c, d) ((uint32_t)(a) << 24 | (uint32_t)(b) << 16 | (uint32_t)(c) << 8 | (uint32_t)(d))

static char *mp4_str(const uint8_t *d, uint32_t n) { return ms_strndup((const char *)d, strnlen((const char *)d, n)); }

static void mp4_item(mp4_t *c, uint32_t type, const uint8_t *d, uint32_t n)
{
    /* d: the 'data' atom payload after type(4) + locale(4) */
    ms_song_t *s = c->s;
    switch (type) {
    case FOURCC(0xA9, 'n', 'a', 'm'): set(&s->title, mp4_str(d, n)); break;
    case FOURCC(0xA9, 'A', 'R', 'T'): set(&s->artist, mp4_str(d, n)); break;
    case FOURCC(0xA9, 'a', 'l', 'b'): set(&s->album, mp4_str(d, n)); break;
    case FOURCC('a', 'A', 'R', 'T'): set(&s->album_artist, mp4_str(d, n)); break;
    case FOURCC(0xA9, 'g', 'e', 'n'): set(&s->genre, mp4_str(d, n)); break;
    case FOURCC(0xA9, 'w', 'r', 't'): set(&s->composer, mp4_str(d, n)); break;
    case FOURCC(0xA9, 'c', 'm', 't'): set(&s->comment, mp4_str(d, n)); break;
    case FOURCC('s', 'o', 'n', 'm'): set(&s->sort_title, mp4_str(d, n)); break;
    case FOURCC('s', 'o', 'a', 'r'): set(&s->sort_artist, mp4_str(d, n)); break;
    case FOURCC('s', 'o', 'a', 'l'): set(&s->sort_album, mp4_str(d, n)); break;
    case FOURCC('s', 'o', 'a', 'a'): set(&s->sort_album_artist, mp4_str(d, n)); break;
    case FOURCC(0xA9, 'd', 'a', 'y'): { char *t = mp4_str(d, n); int y = num_prefix(t); if (y > 0 && y < 10000) s->year = y; free(t); break; }
    case FOURCC('g', 'n', 'r', 'e'): if (n >= 2 && !s->genre) { int g = ms_rd16be(d) - 1; if (g >= 0 && g < NGENRES) s->genre = ms_strdup(GENRES[g]); } break;
    case FOURCC('t', 'r', 'k', 'n'): if (n >= 6) { s->track_number = ms_rd16be(d + 2); s->track_count = ms_rd16be(d + 4); } break;
    case FOURCC('d', 'i', 's', 'k'): if (n >= 6) { s->disc_number = ms_rd16be(d + 2); s->disc_count = ms_rd16be(d + 4); } break;
    case FOURCC('c', 'p', 'i', 'l'): if (n >= 1) s->compilation = d[0] != 0; break;
    default: break;
    }
}

static void mp4_esds(mp4_t *c, const uint8_t *d, uint32_t n)
{
    /* full box: version/flags, then descriptors */
    uint32_t i = 4;
    while (i + 2 <= n) {
        uint8_t tag = d[i++];
        uint32_t len = 0;
        for (int k = 0; k < 4 && i < n; k++) { uint8_t b = d[i++]; len = len << 7 | (b & 0x7F); if (!(b & 0x80)) break; }
        if (tag == 0x03) { i += 3; continue; }                 /* ES_ID + flags; children follow */
        if (tag == 0x04) {
            if (i + 13 <= n) c->esds_avg = ms_rd32be(d + i + 9);
            return;
        }
        i += len;
    }
}

static void mp4_stsd(mp4_t *c, const uint8_t *d, uint32_t n)
{
    if (n < 8 + 8 + 28) return;
    const uint8_t *e = d + 8;
    uint32_t esz = ms_rd32be(e);
    c->codec = ms_rd32be(e + 4);
    c->s->channels = ms_rd16be(e + 8 + 16);
    c->s->sample_rate = (int)(ms_rd32be(e + 8 + 24) >> 16);
    /* child boxes of the sample entry */
    uint32_t i = 8 + 28;
    if (esz > n - 8) esz = n - 8;
    while (i + 8 <= esz) {
        uint32_t bs = ms_rd32be(e + i), bt = ms_rd32be(e + i + 4);
        if (bs < 8 || i + bs > esz) break;
        if (bt == FOURCC('e', 's', 'd', 's')) mp4_esds(c, e + i + 8, bs - 8);
        if (bt == FOURCC('a', 'l', 'a', 'c') && bs >= 8 + 4 + 24) {
            const uint8_t *a = e + i + 12;
            c->s->channels = a[9];
            c->alac_rate = ms_rd32be(a + 20);
        }
        i += bs;
    }
}

static bool mp4_walk(st_t *st, mp4_t *c, uint64_t end, int depth, uint32_t parent)
{
    if (depth > 12) return false;
    while (st->pos + 8 <= end) {
        uint8_t h[16];
        if (st_read(st, h, 8) != 8) return false;
        uint64_t size = ms_rd32be(h);
        uint32_t type = ms_rd32be(h + 4);
        uint32_t hl = 8;
        if (size == 1) {
            if (st_read(st, h + 8, 8) != 8) return false;
            size = ms_rd64be(h + 8);
            hl = 16;
        } else if (size == 0) size = end - (st->pos - 8);
        if (size < hl) return false;
        uint64_t box_end = st->pos - hl + size;
        if (box_end > end) box_end = end;
        uint64_t body = box_end - st->pos;
        switch (type) {
        case FOURCC('m', 'o', 'o', 'v'): case FOURCC('m', 'd', 'i', 'a'): case FOURCC('m', 'i', 'n', 'f'):
        case FOURCC('s', 't', 'b', 'l'): case FOURCC('u', 'd', 't', 'a'): case FOURCC('i', 'l', 's', 't'):
            if (!mp4_walk(st, c, box_end, depth + 1, type)) return false;
            break;
        case FOURCC('t', 'r', 'a', 'k'): {
            bool was = c->sound;
            c->sound = false;
            if (!mp4_walk(st, c, box_end, depth + 1, type)) return false;
            c->sound = was;
            break;
        }
        case FOURCC('m', 'e', 't', 'a'): {
            /* ISO full box (4 bytes version/flags) or QuickTime style (no flags) */
            uint8_t v[8];
            if (body < 8 || st_read(st, v, 4) != 4) return false;
            if (!(v[0] | v[1] | v[2] | v[3])) {
                if (!mp4_walk(st, c, box_end, depth + 1, type)) return false;
            } else {
                /* QuickTime: those 4 bytes were the first child's size */
                uint8_t t[4];
                if (st_read(st, t, 4) != 4) return false;
                uint32_t cs = ms_rd32be(v);
                if (cs >= 8) st_skip(st, cs - 8);
                if (!mp4_walk(st, c, box_end, depth + 1, type)) return false;
            }
            break;
        }
        case FOURCC('h', 'd', 'l', 'r'):
        case FOURCC('m', 'v', 'h', 'd'):
        case FOURCC('m', 'd', 'h', 'd'):
        case FOURCC('s', 't', 's', 'd'): {
            if (body > 64 * 1024) { st_skip(st, body); break; }
            uint8_t *d = st_take(st, (uint32_t)body);
            if (!d) return false;
            uint32_t n = (uint32_t)body;
            if (type == FOURCC('h', 'd', 'l', 'r') && n >= 12) {
                if (ms_rd32be(d + 8) == FOURCC('s', 'o', 'u', 'n') && !c->have_sound) { c->sound = true; c->have_sound = true; }
            } else if (type == FOURCC('m', 'v', 'h', 'd') && n >= 20) {
                if (d[0] == 1 && n >= 32) { c->mvhd_scale = ms_rd32be(d + 20); c->mvhd_dur = ms_rd64be(d + 24); }
                else { c->mvhd_scale = ms_rd32be(d + 12); c->mvhd_dur = ms_rd32be(d + 16); }
            } else if (type == FOURCC('m', 'd', 'h', 'd') && n >= 20) {
                uint32_t sc;
                uint64_t du;
                if (d[0] == 1 && n >= 32) { sc = ms_rd32be(d + 20); du = ms_rd64be(d + 24); }
                else { sc = ms_rd32be(d + 12); du = ms_rd32be(d + 16); }
                /* hdlr comes after mdhd inside mdia: keep the first track's, replace when it is sound */
                if (!c->mdhd_scale || !c->have_sound) { c->mdhd_scale = sc; c->mdhd_dur = du; }
            } else if (type == FOURCC('s', 't', 's', 'd') && c->sound) {
                mp4_stsd(c, d, n);
            }
            free(d);
            break;
        }
        case FOURCC('m', 'd', 'a', 't'):
            c->mdat += body;
            if (!st_skip(st, body)) return false;
            break;
        default:
            if (parent == FOURCC('i', 'l', 's', 't') && body >= 16 && body < 64 * 1024) {
                /* ilst item: a container holding a 'data' atom (covr art is skipped by size) */
                uint8_t *d = st_take(st, (uint32_t)body);
                if (!d) return false;
                uint32_t n = (uint32_t)body;
                if (ms_rd32be(d + 4) == FOURCC('d', 'a', 't', 'a')) {
                    uint32_t ds = ms_rd32be(d);
                    if (ds > n) ds = n;
                    if (ds >= 16) mp4_item(c, type, d + 16, ds - 16);
                }
                free(d);
            } else if (!st_skip(st, body)) return false;
            break;
        }
        if (st->pos < box_end && !st_skip(st, box_end - st->pos)) return false;
    }
    return true;
}

static bool parse_mp4(st_t *st, ms_song_t *s, char *why, int cap)
{
    mp4_t c = { 0 };
    c.s = s;
    uint8_t h[8];
    if (st_read(st, h, 8) != 8 || ms_rd32be(h + 4) != FOURCC('f', 't', 'y', 'p')) { snprintf(why, cap, "不是 MP4/M4A 文件"); return false; }
    uint32_t fs = ms_rd32be(h);
    if (fs < 8) { snprintf(why, cap, "文件损坏"); return false; }
    uint8_t brand[4] = { 0 };
    if (st_read(st, brand, 4) != 4) { snprintf(why, cap, "文件损坏"); return false; }
    if (fs > 12) st_skip(st, fs - 12);
    if (!mp4_walk(st, &c, s->size, 0, 0) && !c.have_sound) { snprintf(why, cap, "文件损坏或无法解析"); return false; }
    if (!c.have_sound) { snprintf(why, cap, "没有音轨"); return false; }
    if (c.codec == FOURCC('d', 'r', 'm', 's') || !memcmp(brand, "M4P ", 4)) { snprintf(why, cap, "受 DRM 保护"); return false; }
    if (c.codec == FOURCC('a', 'l', 'a', 'c')) { s->kind = MS_KIND_ALAC; if (c.alac_rate) s->sample_rate = (int)c.alac_rate; }
    else if (c.codec == FOURCC('m', 'p', '4', 'a')) s->kind = MS_KIND_AAC;
    else {
        char cc[5] = { (char)(c.codec >> 24), (char)(c.codec >> 16), (char)(c.codec >> 8), (char)c.codec, 0 };
        for (int i = 0; i < 4; i++) if (cc[i] < 0x20 || cc[i] > 0x7E) cc[i] = '?';
        snprintf(why, cap, "不支持的编码 %s", cc);
        return false;
    }
    if (c.mdhd_scale && c.mdhd_dur) s->duration_ms = (double)c.mdhd_dur * 1000.0 / c.mdhd_scale;
    else if (c.mvhd_scale && c.mvhd_dur) s->duration_ms = (double)c.mvhd_dur * 1000.0 / c.mvhd_scale;
    if (s->duration_ms <= 0) { snprintf(why, cap, "无法确定时长"); return false; }
    if (c.esds_avg) s->bitrate = (int)((c.esds_avg + 500) / 1000);
    else {
        uint64_t bytes = c.mdat ? c.mdat : s->size;
        s->bitrate = (int)(bytes * 8.0 / (s->duration_ms / 1000.0) / 1000.0 + 0.5);
    }
    if (!s->sample_rate) s->sample_rate = 44100;
    s->ext = ".m4a";
    return true;
}

/* ===================================================================== WAV / AIFF */
static void riff_info(ms_song_t *s, const uint8_t *d, uint32_t n)
{
    /* LIST/INFO sub-chunks */
    if (n < 4 || memcmp(d, "INFO", 4)) return;
    uint32_t i = 4;
    while (i + 8 <= n) {
        uint32_t cs = ms_rd32le(d + i + 4);
        if (i + 8 + cs > n) break;
        const uint8_t *v = d + i + 8;
        char **dst = NULL;
        if (!memcmp(d + i, "INAM", 4)) dst = &s->title;
        else if (!memcmp(d + i, "IART", 4)) dst = &s->artist;
        else if (!memcmp(d + i, "IPRD", 4)) dst = &s->album;
        else if (!memcmp(d + i, "IGNR", 4)) dst = &s->genre;
        else if (!memcmp(d + i, "ICMT", 4)) dst = &s->comment;
        else if (!memcmp(d + i, "ICRD", 4)) { char y[8] = { 0 }; memcpy(y, v, cs < 7 ? cs : 7); s->year = num_prefix(y); }
        else if (!memcmp(d + i, "ITRK", 4) || !memcmp(d + i, "IPRT", 4)) { char t[16] = { 0 }; memcpy(t, v, cs < 15 ? cs : 15); pair(t, &s->track_number, &s->track_count); }
        if (dst) set_if_empty(dst, from_legacy(v, cs));
        i += 8 + cs + (cs & 1);
    }
}

static void embedded_id3(ms_song_t *s, st_t *st, uint32_t n)
{
    if (n < 10 || n > 4u * 1024 * 1024) { st_skip(st, n); return; }
    uint8_t *d = st_take(st, n);
    if (!d) return;
    st_t m;
    st_mem(&m, d, n);
    uint8_t h[10];
    if (st_read(&m, h, 10) == 10) id3v2(&m, s, h);
    free(d);
}

static bool parse_wav(st_t *st, ms_song_t *s, char *why, int cap)
{
    uint8_t h[12];
    if (st_read(st, h, 12) != 12 || memcmp(h, "RIFF", 4) || memcmp(h + 8, "WAVE", 4)) { snprintf(why, cap, "不是 WAV 文件"); return false; }
    bool fmt = false;
    uint32_t byterate = 0, data = 0;
    int bits = 0, tag = 0;
    for (;;) {
        uint8_t c[8];
        if (st_read(st, c, 8) != 8) break;
        uint32_t cs = ms_rd32le(c + 4);
        if (!memcmp(c, "fmt ", 4) && cs >= 16 && cs < 1024) {
            uint8_t *d = st_take(st, cs);
            if (!d) break;
            tag = ms_rd16le(d);
            s->channels = ms_rd16le(d + 2);
            s->sample_rate = (int)ms_rd32le(d + 4);
            byterate = ms_rd32le(d + 8);
            bits = ms_rd16le(d + 14);
            if (tag == 0xFFFE && cs >= 26) tag = ms_rd16le(d + 24);
            free(d);
            fmt = true;
        } else if (!memcmp(c, "data", 4)) {
            data = cs;
            if (!st_skip(st, cs)) break;
        } else if (!memcmp(c, "LIST", 4) && cs < 1024 * 1024) {
            uint8_t *d = st_take(st, cs);
            if (!d) break;
            riff_info(s, d, cs);
            free(d);
        } else if (!memcmp(c, "id3 ", 4) || !memcmp(c, "ID3 ", 4)) {
            embedded_id3(s, st, cs);
        } else if (!st_skip(st, cs)) break;
        if (cs & 1) st_skip(st, 1);
    }
    if (!fmt || !data) { snprintf(why, cap, "WAV 文件不完整"); return false; }
    if (tag != 1) { snprintf(why, cap, "WAV 不是 PCM 编码"); return false; }
    if (bits != 8 && bits != 16) { snprintf(why, cap, "%d 位 WAV 不受支持（仅 8/16 位）", bits); return false; }
    if (s->channels < 1 || s->channels > 2 || s->sample_rate < 8000 || s->sample_rate > 48000) { snprintf(why, cap, "WAV 声道数或采样率不受支持"); return false; }
    if (!byterate) byterate = (uint32_t)(s->sample_rate * s->channels * bits / 8);
    s->duration_ms = (double)data * 1000.0 / byterate;
    s->bitrate = (int)(byterate * 8 / 1000);
    s->kind = MS_KIND_WAV;
    s->ext = ".wav";
    return true;
}

static uint32_t ext80(const uint8_t *p)
{
    int e = ((p[0] & 0x7F) << 8 | p[1]) - 16383;
    uint64_t m = ms_rd64be(p + 2);
    if (e < 0 || e > 63) return 0;
    return (uint32_t)(m >> (63 - e));
}

static bool parse_aiff(st_t *st, ms_song_t *s, char *why, int cap)
{
    uint8_t h[12];
    if (st_read(st, h, 12) != 12 || memcmp(h, "FORM", 4) || (memcmp(h + 8, "AIFF", 4) && memcmp(h + 8, "AIFC", 4))) {
        snprintf(why, cap, "不是 AIFF 文件");
        return false;
    }
    bool aifc = !memcmp(h + 8, "AIFC", 4), comm = false, ssnd = false;
    uint32_t frames = 0;
    int bits = 0;
    for (;;) {
        uint8_t c[8];
        if (st_read(st, c, 8) != 8) break;
        uint32_t cs = ms_rd32be(c + 4);
        if (!memcmp(c, "COMM", 4) && cs >= 18 && cs < 1024) {
            uint8_t *d = st_take(st, cs);
            if (!d) break;
            s->channels = ms_rd16be(d);
            frames = ms_rd32be(d + 2);
            bits = ms_rd16be(d + 6);
            s->sample_rate = (int)ext80(d + 8);
            if (aifc && cs >= 22 && memcmp(d + 18, "NONE", 4)) {
                free(d);
                snprintf(why, cap, "压缩的 AIFF-C 不受支持");
                return false;
            }
            free(d);
            comm = true;
        } else if (!memcmp(c, "SSND", 4)) {
            ssnd = true;
            if (!st_skip(st, cs)) break;
        } else if (!memcmp(c, "NAME", 4) && cs < 4096) {
            uint8_t *d = st_take(st, cs);
            if (d) { set_if_empty(&s->title, from_legacy(d, cs)); free(d); }
        } else if (!memcmp(c, "AUTH", 4) && cs < 4096) {
            uint8_t *d = st_take(st, cs);
            if (d) { set_if_empty(&s->artist, from_legacy(d, cs)); free(d); }
        } else if (!memcmp(c, "ID3 ", 4) || !memcmp(c, "id3 ", 4)) {
            embedded_id3(s, st, cs);
        } else if (!st_skip(st, cs)) break;
        if (cs & 1) st_skip(st, 1);
    }
    if (!comm || !ssnd || !s->sample_rate) { snprintf(why, cap, "AIFF 文件不完整"); return false; }
    if (bits != 8 && bits != 16) { snprintf(why, cap, "%d 位 AIFF 不受支持（仅 8/16 位）", bits); return false; }
    if (s->channels < 1 || s->channels > 2 || s->sample_rate > 48000) { snprintf(why, cap, "AIFF 声道数或采样率不受支持"); return false; }
    s->duration_ms = (double)frames * 1000.0 / s->sample_rate;
    s->bitrate = s->sample_rate * s->channels * bits / 1000;
    s->kind = MS_KIND_AIFF;
    s->ext = ".aif";
    return true;
}

/* ===================================================================== API */
static const char *const SUPPORTED[] = { ".mp3", ".m4a", ".wav", ".aif", ".aiff", ".aifc" };
static const char *const AUDIO[] = { ".flac", ".ogg", ".oga", ".opus", ".wma", ".ape", ".wv", ".mpc", ".dsf", ".dff",
                                     ".mka", ".ac3", ".dts", ".amr", ".tta", ".aac", ".m4p", ".m4b", ".m4r", ".mp2",
                                     ".mp1", ".caf", ".au", ".snd", ".ra", ".rm", ".mid", ".midi", ".mp4", ".3gp",
                                     ".webm", ".weba", ".alac", ".aa", ".aax", ".spx", ".mod", ".xm", ".it", ".s3m" };

int ms_song_ext_class(const char *name)
{
    const char *e = ms_ext(name);
    if (!*e) return -1;
    for (unsigned i = 0; i < sizeof SUPPORTED / sizeof SUPPORTED[0]; i++) if (ms_str_ieq(e, SUPPORTED[i])) return 1;
    for (unsigned i = 0; i < sizeof AUDIO / sizeof AUDIO[0]; i++) if (ms_str_ieq(e, AUDIO[i])) return 0;
    return -1;
}

void ms_song_free(ms_song_t *s)
{
    char **f[] = { &s->title, &s->artist, &s->album, &s->album_artist, &s->genre, &s->composer, &s->comment,
                   &s->sort_title, &s->sort_artist, &s->sort_album, &s->sort_album_artist };
    for (unsigned i = 0; i < sizeof f / sizeof f[0]; i++) { free(*f[i]); *f[i] = NULL; }
}

static const char *unsupported_reason(const char *e)
{
    if (ms_str_ieq(e, ".flac")) return "FLAC 格式 iPod 不支持，请转换为 ALAC (.m4a) 或 MP3";
    if (ms_str_ieq(e, ".m4p")) return "受 DRM 保护的 .m4p";
    if (ms_str_ieq(e, ".aac")) return "AAC 裸流，请封装为 .m4a";
    if (ms_str_ieq(e, ".m4b")) return "有声书 .m4b 暂不支持，请改为 .m4a";
    return NULL;
}

bool ms_song_read(const char *path, ms_song_t *s, char *why, int cap)
{
    memset(s, 0, sizeof *s);
    why[0] = 0;
    const char *e = ms_ext(path);
    int cls = ms_song_ext_class(path);
    if (cls != 1) {
        const char *r = unsupported_reason(e);
        if (r) snprintf(why, cap, "%s", r);
        else snprintf(why, cap, "%s 格式 iPod 不支持", *e ? e + 1 : "此");
        return false;
    }
    int64_t size = ms_fsize(path);
    if (size <= 0) { snprintf(why, cap, "空文件或无法读取"); return false; }
    if (size >= 0xFFFFFFF0ll) { snprintf(why, cap, "文件超过 4 GB"); return false; }
    s->size = (uint32_t)size;
    s->sample_rate = 44100;
    s->channels = 2;
    st_t st;
    if (!st_open(&st, path)) { snprintf(why, cap, "无法打开文件"); return false; }
    bool ok;
    if (ms_str_ieq(e, ".mp3")) ok = parse_mp3(&st, s, why, cap);
    else if (ms_str_ieq(e, ".m4a")) ok = parse_mp4(&st, s, why, cap);
    else if (ms_str_ieq(e, ".wav")) ok = parse_wav(&st, s, why, cap);
    else ok = parse_aiff(&st, s, why, cap);
    if (ok && st.err) { ok = false; snprintf(why, cap, "读取文件出错"); }
    st_close(&st);
    if (!ok) { ms_song_free(s); return false; }
    if (!s->title) {
        /* file name without folder and extension, like ipod_import.py */
        const char *b = strrchr(path, '/');
        b = b ? b + 1 : path;
        const char *dot = strrchr(b, '.');
        s->title = ms_trim_dup(b, dot && dot > b ? (size_t)(dot - b) : strlen(b));
        if (!s->title) s->title = ms_strdup(b);
        s->title_from_name = true;
    }
    /* the library takes UTF-8 only: tags are decoded to it, but a file name
       from the firmware's directory listing can have lost bytes */
    char *strs[] = { s->title, s->artist, s->album, s->album_artist, s->genre, s->composer, s->comment,
                     s->sort_title, s->sort_artist, s->sort_album, s->sort_album_artist };
    for (unsigned i = 0; i < sizeof strs / sizeof strs[0]; i++) ms_utf8_clean(strs[i]);
    return true;
}
