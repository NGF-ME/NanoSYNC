/* ms_lib.h — the nano 7 SQLite music library (iTunes Library.itlp), edited in
   memory: a C port of LibraryDb in tools/ipod_import.py plus DeleteTrack from
   iPodSync (Core/LibraryDb.cs). */
#ifndef MS_LIB_H
#define MS_LIB_H
#include <stdint.h>
#include <stdbool.h>
#include "ms_song.h"
#include "ms_util.h"

typedef struct ms_lib ms_lib_t;

enum { MS_DB_LIBRARY, MS_DB_LOCATIONS, MS_DB_DYNAMIC, MS_DB_EXTRAS, MS_DB_COUNT };
extern const char *const ms_db_files[MS_DB_COUNT];      /* "Library.itdb", ... */

/* The file contents move into the library (db[] is left empty). readonly: only
   Library and Locations are used. Returns NULL with err set on failure. */
ms_lib_t *ms_lib_open(ms_cbuf_t db[MS_DB_COUNT], bool readonly, char *err, int cap);
void ms_lib_close(ms_lib_t *l);
const char *ms_lib_error(ms_lib_t *l);

int64_t ms_lib_track_count(ms_lib_t *l);
int64_t ms_lib_empty_locations(ms_lib_t *l);
bool ms_lib_integrity_ok(ms_lib_t *l);
/* pid of a track with this title and artist, or 0 */
int64_t ms_lib_find(ms_lib_t *l, const char *title, const char *artist);
/* same, ignoring pids for which skip() returns true */
int64_t ms_lib_find_skip(ms_lib_t *l, const char *title, const char *artist, bool (*skip)(int64_t pid, void *ud), void *ud);
/* title / artist of a track (malloc'd, may be NULL); false if it does not exist */
bool ms_lib_track_info(ms_lib_t *l, int64_t pid, char **title, char **artist);
/* location of a track ("F12/ABCD.mp3"), malloc'd; NULL if the track does not exist */
char *ms_lib_location(ms_lib_t *l, int64_t pid);
/* callback for every location (to avoid file name clashes) */
void ms_lib_each_location(ms_lib_t *l, void (*cb)(const char *loc, void *ud), void *ud);

bool ms_lib_begin(ms_lib_t *l);
bool ms_lib_commit(ms_lib_t *l);
/* drop the page cache (the files stay; call between steps to lower the peak) */
void ms_lib_release_memory(ms_lib_t *l);
void ms_lib_rollback(ms_lib_t *l);
/* returns the new pid, 0 on error */
int64_t ms_lib_add(ms_lib_t *l, const ms_song_t *s, const char *location);
bool ms_lib_delete(ms_lib_t *l, int64_t pid);
/* recompute orders, aggregates and sizes (call once, before commit) */
bool ms_lib_finish(ms_lib_t *l);

/* the current contents of one database file (valid until the next change) */
const ms_cbuf_t *ms_lib_file(ms_lib_t *l, int which);

#endif
