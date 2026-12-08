/* ms_util.h — small helpers shared by the engine modules. */
#ifndef MS_UTIL_H
#define MS_UTIL_H
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

static inline uint32_t ms_rd32le(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static inline uint32_t ms_rd32be(const uint8_t *p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
static inline uint16_t ms_rd16be(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }
static inline uint16_t ms_rd16le(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static inline uint64_t ms_rd64le(const uint8_t *p) { return ms_rd32le(p) | (uint64_t)ms_rd32le(p + 4) << 32; }
static inline uint64_t ms_rd64be(const uint8_t *p) { return (uint64_t)ms_rd32be(p) << 32 | ms_rd32be(p + 4); }
static inline void ms_wr32le(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }
static inline void ms_wr16le(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static inline void ms_wr64le(uint8_t *p, uint64_t v) { ms_wr32le(p, (uint32_t)v); ms_wr32le(p + 4, (uint32_t)(v >> 32)); }

/* growable byte buffer */
typedef struct { uint8_t *p; uint32_t len, cap; bool oom; } ms_buf_t;
bool ms_buf_reserve(ms_buf_t *b, uint32_t extra);
bool ms_buf_put(ms_buf_t *b, const void *d, uint32_t n);
bool ms_buf_puts(ms_buf_t *b, const char *s);
bool ms_buf_printf(ms_buf_t *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void ms_buf_free(ms_buf_t *b);

/* Chunked buffer: large data (databases, the iTunesCDB body) in 64 KB
   segments. The iPod's OS heap does not hand out contiguous blocks much over
   1 MB, so nothing that grows with the library may be one block. */
#define MS_SEG_BITS 16
#define MS_SEG (1u << MS_SEG_BITS)
typedef struct { uint8_t **seg; uint32_t nseg, len; bool oom; } ms_cbuf_t;
bool ms_cbuf_put(ms_cbuf_t *b, const void *d, uint32_t n);                 /* append */
bool ms_cbuf_pwrite(ms_cbuf_t *b, uint32_t off, const void *d, uint32_t n); /* grows, zero-fills gaps */
uint32_t ms_cbuf_read(const ms_cbuf_t *b, uint32_t off, void *dst, uint32_t n); /* bytes copied */
bool ms_cbuf_truncate(ms_cbuf_t *b, uint32_t len);                         /* shrink or zero-extend */
/* pointer to [off, off+n) when it lies inside one segment, else NULL */
const uint8_t *ms_cbuf_span(const ms_cbuf_t *b, uint32_t off, uint32_t n);
static inline uint8_t ms_cbuf_at(const ms_cbuf_t *b, uint32_t off) { return b->seg[off >> MS_SEG_BITS][off & (MS_SEG - 1)]; }
void ms_cbuf_free(ms_cbuf_t *b);

char *ms_strdup(const char *s);                 /* NULL-safe */
char *ms_strndup(const char *s, size_t n);
char *ms_trim_dup(const char *s, size_t n);     /* copy without surrounding spaces; NULL if empty */
bool ms_str_ieq(const char *a, const char *b);  /* ASCII case-insensitive */
const char *ms_ext(const char *name);           /* ".mp3" (points into name) or "" */

/* UTF-8 */
int ms_utf8_put(char *o, uint32_t cp);           /* bytes written (1..4) */
uint32_t ms_utf8_next(const char **s);           /* 0 at end; U+FFFD on bad input */
bool ms_utf8_valid(const uint8_t *s, size_t n);
/* in place: each run of bytes that are not UTF-8 becomes one '?'; true if it changed */
bool ms_utf8_clean(char *s);
size_t ms_utf8_to_utf16le(const char *s, uint8_t *out);   /* out may be NULL: returns bytes */

/* 64-bit pid -> 16 hex digits and back */
void ms_hex64(uint64_t v, char out[17]);
bool ms_parse_hex64(const char *s, uint64_t *v);

#endif
