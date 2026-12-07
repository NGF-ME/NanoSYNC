/* ms_tables.h — generated lookup tables (tools/mktables.py). */
#ifndef MS_TABLES_H
#define MS_TABLES_H
#include <stdint.h>
typedef struct { uint16_t lo, hi; uint32_t off; } ms_wrange_t;
extern const ms_wrange_t ms_wranges[];
extern const int ms_wrange_count;
extern const uint16_t ms_wmax;
extern const uint16_t ms_weights[];      /* collation rank per code point of ms_wranges (0 = none) */
extern const uint8_t ms_letter_bits[];   /* BMP bitmap: Unicode category L* */
extern const uint16_t ms_gbk[];          /* (lead-0x81)*191 + (trail-0x40) -> BMP code point, 0 = invalid */
#endif
