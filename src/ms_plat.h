/*
 * ms_plat.h — what the sync engine needs from the platform.
 *
 * Two implementations: ms_plat_hb.c (the iPod, NanoApps SDK + firmware file
 * objects) and ms_plat_host.c (POSIX, for tests on the Mac against a copy of
 * the iPod's disk). Paths are always volume paths such as "/Music/a.mp3".
 *
 * The iPod's file object has no seek and no rename: files are read front to
 * back and written in one pass (create/truncate, append, close).
 */
#ifndef MS_PLAT_H
#define MS_PLAT_H
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

/* ---- sequential reader (several may be open at once) ---- */
typedef struct ms_reader ms_reader_t;
ms_reader_t *ms_ropen(const char *path);
/* Up to n bytes; fewer only at end of file. 0 = end of file, < 0 = error. */
int32_t ms_rread(ms_reader_t *r, void *buf, uint32_t n);
void ms_rclose(ms_reader_t *r);

/* ---- writer: one file at a time; create/truncate, append, close ---- */
bool ms_wopen(const char *path);
bool ms_wwrite(const void *data, uint32_t n);
bool ms_wclose(void);          /* sets EOF, flushes; false if the file is bad */

/* ---- whole files ---- */
uint8_t *ms_read_all(const char *path, uint32_t *len);   /* malloc'd + NUL; NULL if missing */
bool ms_write_all(const char *path, const void *data, uint32_t len);

/* ---- metadata ---- */
bool ms_exists(const char *path);
bool ms_isdir(const char *path);
int64_t ms_fsize(const char *path);      /* -1 if missing */
bool ms_mkdir(const char *path);         /* mkdir -p; true if it exists afterwards */
bool ms_remove(const char *path);        /* file; true if gone afterwards */

/* ---- directories (non-recursive, '.' and '..' skipped) ---- */
typedef struct ms_dir ms_dir_t;
ms_dir_t *ms_dopen(const char *path);
bool ms_dnext(ms_dir_t *d, char *name, int cap, bool *is_dir);
void ms_dclose(ms_dir_t *d);

/* ---- misc ---- */
uint32_t ms_unix_now(void);              /* wall clock, seconds since 1970 (local time as UTC) */
void ms_random(void *out, uint32_t n);
void ms_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void ms_yield(void);                     /* let other tasks run during long work */

#endif
