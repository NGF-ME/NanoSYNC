/*
 * ms_sync.h — Music Sync engine: mirror the disk-mode folder /Music into the
 * iPod's own music library.
 *
 *   ms_plan()  scans /Music, reads the app's state file and the library, and
 *              builds the queue: already in the library / to add / to update /
 *              to delete / unsupported.
 *   ms_apply() carries the queue out: copies new songs to iPod_Control/Music,
 *              edits the SQLite databases and iTunesCDB, re-signs, self-checks,
 *              writes, and records what it added in /Music/MISC/synced.tsv.
 *
 * Only songs listed in synced.tsv (added by this app) are ever deleted, and a
 * library song is only deleted when its pid and file location still match
 * what the app recorded.
 */
#ifndef MS_SYNC_H
#define MS_SYNC_H
#include <stdint.h>
#include <stdbool.h>
#include "ms_song.h"

#define MS_MUSIC_DIR   "/Music"
#define MS_MISC_DIR    "/Music/MISC"
#define MS_STATE_FILE  "/Music/MISC/synced.tsv"
#define MS_STATE_NEW   "/Music/MISC/synced.new.tsv"   /* written before the library */
#define MS_BACKUP_DIR  "/Music/MISC/Backup"
#define MS_LOG_FILE    "/Music/MISC/last_sync.log"
#define MS_GUID_FILE   "/Music/MISC/guid.txt"
#define MS_NOT_SYNCED  "/Music/NOT_SYNCED.txt"

/* Songs the NetEase app (NanoNCM) saved with "下载到本地": cache/index.txt
   lines "<id> <rank> <ext> <size> <stamp> <kept>", tags in <id>.txt (title,
   artist, album, duration). They are only ever added, never deleted, and are
   recorded in ipod_library.txt ("<id> <pid hex> <location>"), the same record
   NanoNCM's tools/ipod_import.py keeps, so neither tool adds one twice. */
#define MS_NCM_CACHE    "/Data/NetEase/cache"
#define MS_NCM_INDEX    MS_NCM_CACHE "/index.txt"
#define MS_NCM_IMPORTED "/Data/NetEase/ipod_library.txt"
#define MS_NCM_PREFIX   "网易云下载/"     /* shown as their folder in the queue */
/* one-shot: the NetEase app's "同步到 iPod 音乐" button writes this together
   with /Apps/.autolaunch; Music Sync then starts syncing by itself */
#define MS_NCM_REQUEST  "/Data/NetEase/musicsync.request"

typedef enum {
    MS_E_SYNCED,     /* in the library, added by this app */
    MS_E_DUP,        /* the library already has this song (not added by this app) */
    MS_E_ADD,        /* to add */
    MS_E_UPDATE,     /* file changed: replace */
    MS_E_DELETE,     /* file gone: remove from the library */
    MS_E_BAD,        /* format not supported */
    MS_E_FAILED,     /* sync failed (copy error...) */
    MS_E_COUNT
} ms_estate_t;

typedef struct {
    char *rel;            /* path relative to /Music, e.g. "Album/01 Song.mp3" */
    char *title, *artist; /* for display */
    char *note;           /* reason (unsupported / failed / duplicate of ...) */
    ms_estate_t st;
    uint32_t size;
    int64_t pid;          /* library pid from the state file (SYNCED / UPDATE / DELETE) */
    char *loc;            /* its location ("F12/ABCD.mp3") */
    ms_song_t *song;      /* parsed tags (ADD / UPDATE only) */
    char *src;            /* source file when not under /Music (NetEase downloads) */
    char *ncm_id;         /* NetEase song id (decimal) for a NetEase download */
    bool ncm_recorded;    /* already listed in MS_NCM_IMPORTED */
} ms_entry_t;

typedef struct {
    ms_entry_t *e;
    int n, cap;
    int count[MS_E_COUNT];
    int ncm_pending;      /* NetEase downloads to add (also counted in count[]) */
    int lib_tracks;       /* tracks in the library */
    int added, deleted;   /* by the last apply */
    int deferred;         /* songs the last apply left for the next round (max_songs) */
    char msg[256];        /* error / summary */
} ms_plan_t;

typedef struct {
    /* GUID candidates (8 bytes each); the engine keeps the one that verifies
       the existing signatures. Called once per apply. */
    int (*guid_candidates)(uint8_t out[][8], int max);
    /* progress: stage text, done/total (total 0 = unknown) */
    void (*progress)(const char *stage, int done, int total);
    /* asked between files; true = stop as soon as possible (before writing) */
    bool (*cancelled)(void);
    /* most songs one apply adds or updates (0 = all). Memory grows with every
       song added in one go; the rest are left for the next apply (deferred). */
    int max_songs;
} ms_cfg_t;

bool ms_plan(ms_plan_t *p, const ms_cfg_t *cfg);
/* true when the library was written (even if some files failed) */
bool ms_apply(ms_plan_t *p, const ms_cfg_t *cfg);
void ms_plan_free(ms_plan_t *p);
bool ms_plan_has_work(const ms_plan_t *p);

#endif
