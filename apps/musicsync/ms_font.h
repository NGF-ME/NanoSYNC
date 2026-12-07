/* ms_font.h — an NFT1 font (NanoNCM's cjk16.bin) as an LVGL font whose glyph
   bitmaps are loaded on demand. NULL if the file is missing or invalid. */
#ifndef MS_FONT_H
#define MS_FONT_H
#include <stdbool.h>
#include "lvgl/lvgl.h"
lv_font_t *ms_font_load(const char *path, const lv_font_t *fallback);
/* Load the glyphs drawn blank (or wanted) since the last call: one pass over
   the file. Call from the UI task, and only while no other task is using the
   file system; true if any were loaded: redraw then. */
bool ms_font_pump(lv_font_t *font);
uint32_t ms_font_loaded_bytes(const lv_font_t *font);
/* Mark the glyphs of a UTF-8 string to be loaded by the next ms_font_pump(). */
void ms_font_want(lv_font_t *font, const char *utf8);
#endif
