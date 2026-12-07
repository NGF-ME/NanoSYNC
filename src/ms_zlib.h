/* ms_zlib.h — zlib (RFC 1950) inflate / deflate for iTunesCDB. Output is appended to `out`. */
#ifndef MS_ZLIB_H
#define MS_ZLIB_H
#include "ms_util.h"
/* Decompress in[off..] into a chunked buffer (appended). */
bool ms_inflate(const ms_cbuf_t *in, uint32_t off, ms_cbuf_t *out);
/* Compress a chunked buffer (appended to out); 64 KB sliding window, so
   neither side is ever one block. */
bool ms_deflate(const ms_cbuf_t *in, ms_cbuf_t *out);
/* The same, reading the input from a source: up to n bytes into dst, 0 at
   the end, < 0 on error. */
typedef int32_t (*ms_src_fn)(void *ctx, uint8_t *dst, uint32_t n);
bool ms_deflate_from(ms_src_fn src, void *ctx, ms_cbuf_t *out);
#endif
