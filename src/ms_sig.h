/* ms_sig.h — SHA-1 and the two HashAB-signed files of the nano 7 library
   (Locations.itdb.cbk and iTunesCDB), as in tools/ipod_import.py. */
#ifndef MS_SIG_H
#define MS_SIG_H
#include <stdint.h>
#include <stdbool.h>
#include "ms_util.h"

typedef struct { uint32_t h[5]; uint64_t n; uint8_t buf[64]; uint32_t used; } ms_sha1_t;
void ms_sha1_init(ms_sha1_t *c);
void ms_sha1_update(ms_sha1_t *c, const void *d, uint32_t n);
void ms_sha1_final(ms_sha1_t *c, uint8_t out[20]);
void ms_sha1(const void *d, uint32_t n, uint8_t out[20]);

/* Locations.itdb.cbk = HashAB(57) + SHA1(of the per-KB SHA1s, 20) + per-KB SHA1s */
uint32_t ms_cbk_size(uint32_t loc_len);
void ms_cbk_build(const ms_cbuf_t *loc, const uint8_t guid[8], uint8_t *out);
bool ms_cbk_verify(const ms_cbuf_t *loc, const uint8_t *cbk, uint32_t cbk_len, const uint8_t guid[8]);

/* iTunesCDB: HashAB at 0xAB over the file with the signature fields zeroed */
bool ms_cdb_verify(const ms_cbuf_t *f, const uint8_t guid[8]);
bool ms_cdb_sign(ms_cbuf_t *f, const uint8_t guid[8]);

#endif
