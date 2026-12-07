/*
 * ms_font.c — an "NFT1" font (NanoNCM tools/mkfont.py, e.g. cjk16.bin) as an
 * LVGL font whose glyph bitmaps are loaded on demand.
 *
 * The whole file is 1.4 MB, most of it the bitmaps of ~10,000 glyphs, and the
 * app cannot spare that much heap next to the library it edits. So only the
 * header, glyph descriptions and code point lists (~190 KB) stay resident.
 * Drawing a glyph that is not loaded yet draws nothing and marks it pending;
 * ms_font_pump(), called from the frame callback, then reads the file once
 * front to back (the firmware file object cannot seek) and keeps the bitmaps
 * of every pending glyph. The caller redraws, and the text appears a frame
 * later. Only the glyphs the app has actually shown take memory.
 */
#include <string.h>
#include <stdlib.h>
#include "lvgl/lvgl.h"
#include "ms_font.h"
#include "ms_plat.h"
#include "ms_util.h"

typedef struct __attribute__((packed)) {
    char     magic[4];
    uint16_t px, line_height;
    int16_t  base_line;
    uint8_t  bpp, pad0;
    uint32_t glyph_cnt, cmap_num, dsc_off, cmap_off, list_off, bitmap_off, bitmap_size;
    int8_t   ul_pos;
    uint8_t  ul_thick;
    uint16_t pad1;
} nft_hdr_t;

typedef struct __attribute__((packed)) {
    uint32_t range_start;
    uint16_t range_length, glyph_id_start;
    uint32_t list_off;
    uint16_t list_length;
    uint8_t  type, pad;
} nft_cmap_t;

#define SCRATCH   2048
#define STORE_MAX (512u * 1024u)   /* bitmaps kept at most; later glyphs stay blank */
#define SLOT_NONE 0u               /* not loaded */
#define SLOT_GONE 0xFFFFFFFFu      /* will never be loaded (store full / bad) */

typedef struct {
    lv_font_t font;
    lv_font_fmt_txt_dsc_t dsc;
    char *path;
    uint8_t *meta;            /* file bytes [0, bitmap_off) */
    uint32_t bitmap_off, bitmap_size, glyph_cnt;
    uint32_t *slot;           /* per glyph: store offset + 1, or SLOT_NONE / SLOT_GONE */
    uint8_t *pending;         /* bit per glyph */
    uint32_t npending;
    ms_cbuf_t store;
    uint8_t scratch[SCRATCH];
    lv_font_fmt_txt_cmap_t cmaps[];
} ms_font_t;

/* stored bytes of a glyph: LVGL's PLAIN format packs the pixels without a stride */
static uint32_t glyph_len(const lv_font_fmt_txt_glyph_dsc_t *gd)
{
    return ((uint32_t)gd->box_w * gd->box_h * 4 + 7) / 8;
}

static const void *get_bitmap(lv_font_glyph_dsc_t *g, lv_draw_buf_t *buf)
{
    ms_font_t *f = (ms_font_t *)g->resolved_font;
    uint32_t gid = g->gid.index;
    if (!gid || gid >= f->glyph_cnt) return NULL;
    const lv_font_fmt_txt_glyph_dsc_t *gd = &f->dsc.glyph_dsc[gid];
    uint32_t need = g->stride ? (uint32_t)g->stride * gd->box_h : glyph_len(gd);
    if (need > SCRATCH) return NULL;
    uint32_t s = f->slot[gid];
    if (s == SLOT_NONE || s == SLOT_GONE || ms_cbuf_read(&f->store, s - 1, f->scratch, need) != need) {
        memset(f->scratch, 0, need);            /* blank until loaded */
        if (s == SLOT_NONE && !(f->pending[gid >> 3] & (1u << (gid & 7)))) {
            f->pending[gid >> 3] |= (uint8_t)(1u << (gid & 7));
            f->npending++;
        }
    }
    /* LVGL reads glyph_bitmap[bitmap_index]: point it so that lands on the copy */
    f->dsc.glyph_bitmap = f->scratch - gd->bitmap_index;
    return lv_font_get_bitmap_fmt_txt(g, buf);
}

static bool read_exact(ms_reader_t *r, void *dst, uint32_t n)
{
    uint8_t *d = dst;
    while (n) {
        int32_t k = ms_rread(r, d, n);
        if (k <= 0) return false;
        d += k;
        n -= (uint32_t)k;
    }
    return true;
}

typedef struct { uint32_t start, len, dst; } want_t;   /* start: file offset */

static int want_cmp(const void *a, const void *b)
{
    uint32_t x = ((const want_t *)a)->start, y = ((const want_t *)b)->start;
    return x < y ? -1 : x > y;
}

bool ms_font_pump(lv_font_t *font)
{
    if (!font || font->get_glyph_bitmap != get_bitmap) return false;
    ms_font_t *f = (ms_font_t *)font;
    if (!f->npending) return false;

    /* the pending glyphs that still fit, with their place in the store */
    want_t *w = malloc(f->npending * sizeof *w);
    uint8_t *buf = malloc(4096);
    uint32_t n = 0, old_len = f->store.len, end = old_len;
    for (uint32_t gid = 1; w && buf && gid < f->glyph_cnt; gid++) {
        if (!(f->pending[gid >> 3] & (1u << (gid & 7)))) continue;
        const lv_font_fmt_txt_glyph_dsc_t *gd = &f->dsc.glyph_dsc[gid];
        uint32_t len = glyph_len(gd);
        if ((uint64_t)gd->bitmap_index + len > f->bitmap_size || end + len > STORE_MAX) {
            f->slot[gid] = SLOT_GONE;
            continue;
        }
        if (n < f->npending) w[n++] = (want_t){ f->bitmap_off + gd->bitmap_index, len, end };
        f->slot[gid] = end + 1;     /* final once the read below succeeds */
        end += len;
    }
    bool ok = w && buf && ms_cbuf_truncate(&f->store, end);
    if (ok && n) {
        qsort(w, n, sizeof *w, want_cmp);
        ms_reader_t *r = ms_ropen(f->path);
        ok = r != NULL;
        uint32_t pos = 0, k = 0;
        while (ok && k < n) {
            int32_t got = ms_rread(r, buf, 4096);
            if (got <= 0) { ok = false; break; }
            uint32_t cend = pos + (uint32_t)got;
            for (uint32_t j = k; j < n && w[j].start < cend; j++) {
                uint32_t a = w[j].start > pos ? w[j].start : pos;
                uint32_t b = w[j].start + w[j].len < cend ? w[j].start + w[j].len : cend;
                if (a < b && !ms_cbuf_pwrite(&f->store, w[j].dst + (a - w[j].start), buf + (a - pos), b - a)) ok = false;
            }
            while (k < n && w[k].start + w[k].len <= cend) k++;
            pos = cend;
        }
        if (r) ms_rclose(r);
    }
    /* on failure forget this batch: the glyphs stay blank and are retried
       when they are drawn again */
    if (!ok) {
        for (uint32_t gid = 1; gid < f->glyph_cnt; gid++)
            if ((f->pending[gid >> 3] & (1u << (gid & 7))) && f->slot[gid] != SLOT_GONE) f->slot[gid] = SLOT_NONE;
        f->store.oom = false;
        ms_cbuf_truncate(&f->store, old_len);
    }
    memset(f->pending, 0, (f->glyph_cnt + 7) / 8);
    f->npending = 0;
    free(w);
    free(buf);
    return ok && n;
}

void ms_font_want(lv_font_t *font, const char *utf8)
{
    if (!font || font->get_glyph_bitmap != get_bitmap) return;
    ms_font_t *f = (ms_font_t *)font;
    const uint8_t *p = (const uint8_t *)utf8;
    while (*p) {
        uint32_t cp = *p++;
        int more = cp >= 0xF0 ? 3 : cp >= 0xE0 ? 2 : cp >= 0xC0 ? 1 : 0;
        if (more) cp &= 0x3Fu >> more;
        for (; more && (*p & 0xC0) == 0x80; more--) cp = cp << 6 | (*p++ & 0x3Fu);
        if (more) continue;            /* truncated sequence */
        lv_font_glyph_dsc_t g;
        memset(&g, 0, sizeof g);
        if (!lv_font_get_glyph_dsc_fmt_txt(font, &g, cp, 0)) continue;
        uint32_t gid = g.gid.index;
        if (!gid || gid >= f->glyph_cnt || f->slot[gid] != SLOT_NONE) continue;
        if (!(f->pending[gid >> 3] & (1u << (gid & 7)))) {
            f->pending[gid >> 3] |= (uint8_t)(1u << (gid & 7));
            f->npending++;
        }
    }
}

uint32_t ms_font_loaded_bytes(const lv_font_t *font)
{
    if (!font || font->get_glyph_bitmap != get_bitmap) return 0;
    return ((const ms_font_t *)font)->store.len;
}

lv_font_t *ms_font_load(const char *path, const lv_font_t *fallback)
{
    int64_t size = ms_fsize(path);
    if (size < (int64_t)sizeof(nft_hdr_t)) return NULL;
    ms_reader_t *r = ms_ropen(path);
    if (!r) return NULL;
    nft_hdr_t h;
    ms_font_t *f = NULL;
    uint8_t *meta = NULL;
    if (!read_exact(r, &h, sizeof h)) goto fail;
    if (memcmp(h.magic, "NFT1", 4) || h.bpp != 4 || !h.cmap_num || h.cmap_num > 64 || !h.glyph_cnt ||
        h.glyph_cnt > 65535 || h.bitmap_off < sizeof h || (int64_t)h.bitmap_off + h.bitmap_size > size ||
        h.dsc_off + (uint64_t)(h.glyph_cnt + 1) * sizeof(lv_font_fmt_txt_glyph_dsc_t) > h.bitmap_off ||
        h.cmap_off + (uint64_t)h.cmap_num * sizeof(nft_cmap_t) > h.bitmap_off)
        goto fail;
    meta = malloc(h.bitmap_off);
    if (!meta) goto fail;
    memcpy(meta, &h, sizeof h);
    if (!read_exact(r, meta + sizeof h, h.bitmap_off - (uint32_t)sizeof h)) goto fail;
    ms_rclose(r);
    r = NULL;

    f = calloc(1, sizeof *f + h.cmap_num * sizeof(lv_font_fmt_txt_cmap_t));
    if (!f) goto fail;
    f->path = ms_strdup(path);
    f->slot = calloc(h.glyph_cnt, sizeof *f->slot);
    f->pending = calloc((h.glyph_cnt + 7) / 8, 1);
    if (!f->path || !f->slot || !f->pending) goto fail;

    for (uint32_t i = 0; i < h.cmap_num; i++) {
        nft_cmap_t c;
        memcpy(&c, meta + h.cmap_off + i * sizeof c, sizeof c);
        if (c.list_off + c.list_length * 2u > h.bitmap_off) goto fail;
        f->cmaps[i].range_start = c.range_start;
        f->cmaps[i].range_length = c.range_length;
        f->cmaps[i].glyph_id_start = c.glyph_id_start;
        f->cmaps[i].unicode_list = (const uint16_t *)(meta + c.list_off);
        f->cmaps[i].glyph_id_ofs_list = NULL;
        f->cmaps[i].list_length = c.list_length;
        f->cmaps[i].type = LV_FONT_FMT_TXT_CMAP_SPARSE_TINY;
    }
    f->meta = meta;
    f->bitmap_off = h.bitmap_off;
    f->bitmap_size = h.bitmap_size;
    f->glyph_cnt = h.glyph_cnt;
    f->dsc.glyph_bitmap = f->scratch;
    f->dsc.glyph_dsc = (const lv_font_fmt_txt_glyph_dsc_t *)(meta + h.dsc_off);
    f->dsc.cmaps = f->cmaps;
    f->dsc.cmap_num = h.cmap_num;
    f->dsc.bpp = 4;
    f->dsc.bitmap_format = LV_FONT_FMT_TXT_PLAIN;

    f->font.get_glyph_dsc = lv_font_get_glyph_dsc_fmt_txt;
    f->font.get_glyph_bitmap = get_bitmap;
    f->font.line_height = h.line_height;
    f->font.base_line = h.base_line;
    f->font.subpx = LV_FONT_SUBPX_NONE;
    f->font.underline_position = h.ul_pos;
    f->font.underline_thickness = h.ul_thick;
    f->font.static_bitmap = 0;     /* the bitmap pointer is a scratch copy */
    f->font.dsc = &f->dsc;
    f->font.fallback = fallback;
    return &f->font;

fail:
    if (r) ms_rclose(r);
    free(meta);
    if (f) { free(f->path); free(f->slot); free(f->pending); }
    free(f);
    return NULL;
}
