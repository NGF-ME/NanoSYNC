/* ms_cdb.h — iTunesCDB editor (C port of CdbEditor in tools/ipod_import.py and
   DeleteTrack from iPodSync Core/ITunesCdbEditor.cs). */
#ifndef MS_CDB_H
#define MS_CDB_H
#include <stdint.h>
#include <stdbool.h>
#include "ms_song.h"
#include "ms_util.h"

typedef struct ms_cdb ms_cdb_t;
/* the file's contents move into the editor (*f is left empty) */
ms_cdb_t *ms_cdb_parse(ms_cbuf_t *f, char *err, int cap);
void ms_cdb_free(ms_cdb_t *c);
int ms_cdb_track_count(ms_cdb_t *c);
bool ms_cdb_add_track(ms_cdb_t *c, int64_t pid, const ms_song_t *s, const char *location);
bool ms_cdb_delete_track(ms_cdb_t *c, int64_t pid);
/* serialize, compress and sign; out receives the new file */
bool ms_cdb_build(ms_cdb_t *c, const uint8_t guid[8], ms_cbuf_t *out);
/* count tracks of a built file (for the self-check); -1 on error */
int ms_cdb_count_file(const ms_cbuf_t *f);
#endif
