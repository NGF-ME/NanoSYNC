/*
 * ms_lib.c — the iPod nano 7 SQLite library, edited in memory.
 *
 * A C port of LibraryDb in tools/ipod_import.py (adds, derived data, sort
 * orders) and DeleteTrack in iPodSync Core/LibraryDb.cs. The four databases
 * are opened as schemas main / loc / dyn / ext, the
 * same names the Python code attaches them under, so the SQL is unchanged.
 * The files live in the chunked in-memory VFS (ms_memvfs.c), so no database
 * needs a contiguous block of memory.
 */
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include "sqlite3.h"
#include "ms_lib.h"
#include "ms_collate.h"
#include "ms_plat.h"
#include "ms_util.h"
#include "ms_memvfs.h"

#define UNKNOWN 4294967295LL

const char *const ms_db_files[MS_DB_COUNT] = { "Library.itdb", "Locations.itdb", "Dynamic.itdb", "Extras.itdb" };
static const char *const SCHEMA[MS_DB_COUNT] = { "main", "loc", "dyn", "ext" };

/* ---------------------------------------------------------------- id sets */
typedef struct { int64_t *v; int n, cap; bool sorted; } idset_t;

static void ids_add(idset_t *s, int64_t id)
{
    for (int i = 0; i < s->n; i++) if (s->v[i] == id) return;
    if (s->n == s->cap) {
        int nc = s->cap ? s->cap * 2 : 32;
        int64_t *p = realloc(s->v, sizeof(int64_t) * (size_t)nc);
        if (!p) return;
        s->v = p;
        s->cap = nc;
    }
    s->v[s->n++] = id;
    s->sorted = false;
}

static int cmp_i64(const void *a, const void *b)
{
    int64_t x = *(const int64_t *)a, y = *(const int64_t *)b;
    return x < y ? -1 : x > y;
}

static bool ids_has(idset_t *s, int64_t id)
{
    if (!s->sorted) { if (s->n) qsort(s->v, (size_t)s->n, sizeof(int64_t), cmp_i64); s->sorted = true; }
    int lo = 0, hi = s->n;
    while (lo < hi) {
        int m = (lo + hi) / 2;
        if (s->v[m] == id) return true;
        if (s->v[m] < id) lo = m + 1; else hi = m;
    }
    return false;
}

static void ids_free(idset_t *s) { free(s->v); memset(s, 0, sizeof *s); }

/* id -> order map */
typedef struct { int64_t id, order; } kv_t;
typedef struct { kv_t *v; int n; } omap_t;

static int cmp_kv(const void *a, const void *b)
{
    int64_t x = ((const kv_t *)a)->id, y = ((const kv_t *)b)->id;
    return x < y ? -1 : x > y;
}

static bool omap_get(const omap_t *m, int64_t id, int64_t *out)
{
    int lo = 0, hi = m->n;
    while (lo < hi) {
        int k = (lo + hi) / 2;
        if (m->v[k].id == id) { *out = m->v[k].order; return true; }
        if (m->v[k].id < id) lo = k + 1; else hi = k;
    }
    return false;
}

/* ---------------------------------------------------------------- library */
#define NCACHE 48
struct ms_lib {
    sqlite3 *db;
    bool readonly;
    char err[160];
    struct { char *sql; sqlite3_stmt *st; } cache[NCACHE];
    idset_t albums, artists, track_artists, composers, genres, dirty_items;
    idset_t d_albums, d_artists, d_track_artists, d_composers, d_genres;
    int64_t master;
    int nfiles;
    char names[MS_DB_COUNT][48];   /* the files in the memory VFS */
};

typedef struct { char t; union { int64_t i; double d; const char *s; } v; } arg_t;
#define AI(x) ((arg_t){ 'i', { .i = (int64_t)(x) } })
#define AD(x) ((arg_t){ 'd', { .d = (double)(x) } })
#define AS(x) ((arg_t){ 's', { .s = (x) } })
#define NARGS(...) (int)(sizeof((arg_t[]){ __VA_ARGS__ }) / sizeof(arg_t))
#define X(l, sql, ...) x_((l), (sql), (arg_t[]){ __VA_ARGS__ }, NARGS(__VA_ARGS__))
#define X0(l, sql) x_((l), (sql), NULL, 0)
#define ONE(l, ok, sql, ...) one_((l), (ok), (sql), (arg_t[]){ __VA_ARGS__ }, NARGS(__VA_ARGS__))
#define ONE0(l, ok, sql) one_((l), (ok), (sql), NULL, 0)

const char *ms_lib_error(ms_lib_t *l) { return l->err; }

static void fail(ms_lib_t *l, const char *what)
{
    if (!l->err[0]) snprintf(l->err, sizeof l->err, "%s: %s", what, sqlite3_errmsg(l->db));
    ms_log("lib: %s", l->err);
}

static sqlite3_stmt *prep(ms_lib_t *l, const char *sql, const arg_t *a, int n)
{
    sqlite3_stmt *st = NULL;
    int free_slot = -1;
    for (int i = 0; i < NCACHE; i++) {
        if (!l->cache[i].sql) { if (free_slot < 0) free_slot = i; continue; }
        if (!strcmp(l->cache[i].sql, sql)) { st = l->cache[i].st; break; }
    }
    if (!st) {
        if (sqlite3_prepare_v3(l->db, sql, -1, SQLITE_PREPARE_PERSISTENT, &st, NULL) != SQLITE_OK) {
            fail(l, "prepare");
            ms_log("lib: sql %s", sql);
            return NULL;
        }
        if (free_slot < 0) {
            /* evict the last slot */
            free_slot = NCACHE - 1;
            sqlite3_finalize(l->cache[free_slot].st);
            free(l->cache[free_slot].sql);
        }
        l->cache[free_slot].sql = ms_strdup(sql);
        l->cache[free_slot].st = st;
        if (!l->cache[free_slot].sql) { sqlite3_finalize(st); l->cache[free_slot].st = NULL; return NULL; }
    }
    sqlite3_reset(st);
    sqlite3_clear_bindings(st);
    for (int i = 0; i < n; i++) {
        int rc;
        switch (a[i].t) {
        case 'i': rc = sqlite3_bind_int64(st, i + 1, a[i].v.i); break;
        case 'd': rc = sqlite3_bind_double(st, i + 1, a[i].v.d); break;
        default: rc = a[i].v.s ? sqlite3_bind_text(st, i + 1, a[i].v.s, -1, SQLITE_STATIC) : sqlite3_bind_null(st, i + 1); break;
        }
        if (rc != SQLITE_OK) { fail(l, "bind"); return NULL; }
    }
    return st;
}

static bool x_(ms_lib_t *l, const char *sql, const arg_t *a, int n)
{
    sqlite3_stmt *st = prep(l, sql, a, n);
    if (!st) return false;
    int rc;
    while ((rc = sqlite3_step(st)) == SQLITE_ROW) {}
    sqlite3_reset(st);
    if (rc != SQLITE_DONE) { fail(l, "exec"); ms_log("lib: sql %s", sql); return false; }
    return true;
}

/* first column of the first row; *ok = false when there is no row or it is NULL */
static int64_t one_(ms_lib_t *l, bool *ok, const char *sql, const arg_t *a, int n)
{
    bool dummy;
    if (!ok) ok = &dummy;
    *ok = false;
    sqlite3_stmt *st = prep(l, sql, a, n);
    if (!st) return 0;
    int64_t v = 0;
    int rc = sqlite3_step(st);
    if (rc == SQLITE_ROW && sqlite3_column_type(st, 0) != SQLITE_NULL) { v = sqlite3_column_int64(st, 0); *ok = true; }
    else if (rc != SQLITE_ROW && rc != SQLITE_DONE) fail(l, "query");
    sqlite3_reset(st);
    return v;
}

static char *col_text_(sqlite3_stmt *st, int i)
{
    return sqlite3_column_type(st, i) == SQLITE_NULL ? NULL : ms_strdup((const char *)sqlite3_column_text(st, i));
}

/* ---------------------------------------------------------------- open / close */
ms_lib_t *ms_lib_open(ms_cbuf_t db[MS_DB_COUNT], bool readonly, char *err, int cap)
{
    static unsigned inst;
    int nschema = readonly ? 2 : MS_DB_COUNT;
    ms_lib_t *l = calloc(1, sizeof *l);
    if (!l || !ms_memvfs_register()) {
        snprintf(err, cap, l ? "SQLite 无法初始化" : "内存不足");
        free(l);
        for (int k = 0; k < MS_DB_COUNT; k++) ms_cbuf_free(&db[k]);
        return NULL;
    }
    l->readonly = readonly;
    inst++;
    for (int i = 0; i < nschema; i++) {
        snprintf(l->names[i], sizeof l->names[i], "/ms%u/%s", inst, ms_db_files[i]);
        if (!ms_memvfs_add(l->names[i], &db[i])) {
            snprintf(err, cap, "内存不足");
            for (int k = 0; k < MS_DB_COUNT; k++) ms_cbuf_free(&db[k]);
            ms_lib_close(l);
            return NULL;
        }
        l->nfiles = i + 1;
    }
    for (int k = nschema; k < MS_DB_COUNT; k++) ms_cbuf_free(&db[k]);
    if (sqlite3_open_v2(l->names[0], &l->db, SQLITE_OPEN_READWRITE, MS_MEMVFS_NAME) != SQLITE_OK) {
        snprintf(err, cap, "无法打开 %s: %s", ms_db_files[0], l->db ? sqlite3_errmsg(l->db) : "?");
        ms_lib_close(l);
        return NULL;
    }
    for (int i = 0; i < nschema; i++) {
        char q[160];
        if (i > 0) {
            char *a = sqlite3_mprintf("ATTACH %Q AS %s", l->names[i], SCHEMA[i]);
            int rc = a ? sqlite3_exec(l->db, a, NULL, NULL, NULL) : SQLITE_NOMEM;
            sqlite3_free(a);
            if (rc != SQLITE_OK) {
                snprintf(err, cap, "无法载入 %s: %s", ms_db_files[i], sqlite3_errmsg(l->db));
                ms_lib_close(l);
                return NULL;
            }
        }
        /* the journal stays in memory; one connection, so no locking; a small
           page cache (the file itself is already in memory) */
        snprintf(q, sizeof q, "PRAGMA %s.journal_mode=MEMORY; PRAGMA %s.locking_mode=EXCLUSIVE; PRAGMA %s.cache_size=%d;",
                 SCHEMA[i], SCHEMA[i], SCHEMA[i], i == 0 ? -96 : -32);
        sqlite3_exec(l->db, q, NULL, NULL, NULL);
    }
    if (readonly) sqlite3_exec(l->db, "PRAGMA query_only=1", NULL, NULL, NULL);
    /* sanity: the tables we use */
    bool ok;
    ONE0(l, &ok, "SELECT COUNT(*) FROM item");
    if (!ok) { snprintf(err, cap, "资料库无法读取: %s", l->err); ms_lib_close(l); return NULL; }
    ONE0(l, &ok, "SELECT COUNT(*) FROM loc.location");
    if (!ok) { snprintf(err, cap, "Locations.itdb 无法读取: %s", l->err); ms_lib_close(l); return NULL; }
    return l;
}

void ms_lib_close(ms_lib_t *l)
{
    if (!l) return;
    for (int i = 0; i < NCACHE; i++) { if (l->cache[i].st) sqlite3_finalize(l->cache[i].st); free(l->cache[i].sql); }
    if (l->db) sqlite3_close(l->db);
    for (int i = 0; i < l->nfiles; i++) ms_memvfs_remove(l->names[i]);
    idset_t *sets[] = { &l->albums, &l->artists, &l->track_artists, &l->composers, &l->genres, &l->dirty_items,
                        &l->d_albums, &l->d_artists, &l->d_track_artists, &l->d_composers, &l->d_genres };
    for (unsigned i = 0; i < sizeof sets / sizeof sets[0]; i++) ids_free(sets[i]);
    free(l);
}

const ms_cbuf_t *ms_lib_file(ms_lib_t *l, int which)
{
    return which < l->nfiles ? ms_memvfs_get(l->names[which]) : NULL;
}

int64_t ms_lib_track_count(ms_lib_t *l) { return ONE0(l, NULL, "SELECT COUNT(*) FROM item"); }

int64_t ms_lib_empty_locations(ms_lib_t *l)
{
    return ONE0(l, NULL, "SELECT COUNT(*) FROM item i LEFT JOIN loc.location l ON l.item_pid = i.pid AND l.sub_id = 0 "
                         "WHERE l.location IS NULL OR l.location = ''");
}

bool ms_lib_integrity_ok(ms_lib_t *l)
{
    static const char *const Q[MS_DB_COUNT] = { "PRAGMA main.integrity_check", "PRAGMA loc.integrity_check",
                                                "PRAGMA dyn.integrity_check", "PRAGMA ext.integrity_check" };
    for (int i = 0; i < (l->readonly ? 2 : MS_DB_COUNT); i++) {
        sqlite3_stmt *st;
        if (sqlite3_prepare_v2(l->db, Q[i], -1, &st, NULL) != SQLITE_OK) { fail(l, "integrity"); return false; }
        bool ok = sqlite3_step(st) == SQLITE_ROW && !strcmp((const char *)sqlite3_column_text(st, 0), "ok");
        if (!ok) snprintf(l->err, sizeof l->err, "%s integrity: %s", SCHEMA[i], (const char *)sqlite3_column_text(st, 0));
        sqlite3_finalize(st);
        if (!ok) return false;
    }
    return true;
}

int64_t ms_lib_find(ms_lib_t *l, const char *title, const char *artist)
{
    return ONE(l, NULL, "SELECT pid FROM item WHERE title = ? AND IFNULL(artist,'') = IFNULL(?, '')", AS(title), AS(artist));
}

int64_t ms_lib_find_skip(ms_lib_t *l, const char *title, const char *artist, bool (*skip)(int64_t pid, void *ud), void *ud)
{
    sqlite3_stmt *st = prep(l, "SELECT pid FROM item WHERE title = ? AND IFNULL(artist,'') = IFNULL(?, '')",
                            (arg_t[]){ AS(title), AS(artist) }, 2);
    if (!st) return 0;
    int64_t r = 0;
    while (sqlite3_step(st) == SQLITE_ROW) {
        int64_t p = sqlite3_column_int64(st, 0);
        if (!skip || !skip(p, ud)) { r = p; break; }
    }
    sqlite3_reset(st);
    return r;
}

bool ms_lib_track_info(ms_lib_t *l, int64_t pid, char **title, char **artist)
{
    sqlite3_stmt *st = prep(l, "SELECT title, artist FROM item WHERE pid = ?", (arg_t[]){ AI(pid) }, 1);
    if (!st) return false;
    bool ok = sqlite3_step(st) == SQLITE_ROW;
    if (ok) { *title = col_text_(st, 0); *artist = col_text_(st, 1); }
    sqlite3_reset(st);
    return ok;
}

char *ms_lib_location(ms_lib_t *l, int64_t pid)
{
    sqlite3_stmt *st = prep(l, "SELECT IFNULL(l.location, '') FROM item i LEFT JOIN loc.location l ON l.item_pid = i.pid AND l.sub_id = 0 "
                               "WHERE i.pid = ?", (arg_t[]){ AI(pid) }, 1);
    if (!st) return NULL;
    char *r = NULL;
    if (sqlite3_step(st) == SQLITE_ROW) r = ms_strdup((const char *)sqlite3_column_text(st, 0));
    sqlite3_reset(st);
    return r;
}

void ms_lib_each_location(ms_lib_t *l, void (*cb)(const char *, void *), void *ud)
{
    sqlite3_stmt *st = prep(l, "SELECT location FROM loc.location WHERE location IS NOT NULL", NULL, 0);
    if (!st) return;
    while (sqlite3_step(st) == SQLITE_ROW) cb((const char *)sqlite3_column_text(st, 0), ud);
    sqlite3_reset(st);
}

bool ms_lib_begin(ms_lib_t *l) { return X0(l, "BEGIN"); }
bool ms_lib_commit(ms_lib_t *l) { return X0(l, "COMMIT"); }
void ms_lib_release_memory(ms_lib_t *l) { sqlite3_db_release_memory(l->db); }
void ms_lib_rollback(ms_lib_t *l) { sqlite3_exec(l->db, "ROLLBACK", NULL, NULL, NULL); }

/* ---------------------------------------------------------------- entities */
static int64_t new_pid(void)
{
    int64_t v = 0;
    while (!v) ms_random(&v, sizeof v);
    return v;
}

static bool blank(const char *s)
{
    if (!s) return true;
    for (; *s; s++) if (*s != ' ' && *s != '\t') return false;
    return true;
}

static int64_t unknown_row(ms_lib_t *l, const char *sql, bool *ok) { return ONE0(l, ok, sql); }

static int64_t lib_genre(ms_lib_t *l, const char *name)
{
    bool ok;
    int64_t i;
    if (blank(name)) {
        i = unknown_row(l, "SELECT id FROM genre_map WHERE is_unknown = 1 ORDER BY id LIMIT 1", &ok);
        if (!ok) {
            i = ONE0(l, NULL, "SELECT MAX(id) FROM genre_map") + 1;
            if (!X(l, "INSERT INTO genre_map (id, genre, genre_order, is_unknown, has_music) VALUES (?, 'Unknown Genre', ?, 1, 1)", AI(i), AI(UNKNOWN))) return 0;
        }
    } else {
        i = ONE(l, &ok, "SELECT id FROM genre_map WHERE genre = ? AND is_unknown = 0", AS(name));
        if (!ok || !i) {
            i = ONE0(l, NULL, "SELECT MAX(id) FROM genre_map") + 1;
            if (!X(l, "INSERT INTO genre_map (id, genre, genre_order, is_unknown, has_music) VALUES (?, ?, 0, 0, 1)", AI(i), AS(name))) return 0;
            ids_add(&l->d_genres, i);
        }
    }
    ids_add(&l->genres, i);
    return i;
}

static int64_t lib_track_artist(ms_lib_t *l, const char *name, const char *sort)
{
    bool ok;
    int64_t p;
    if (blank(name)) {
        p = unknown_row(l, "SELECT pid FROM track_artist WHERE is_unknown = 1 ORDER BY pid LIMIT 1", &ok);
        if (!ok) {
            p = ONE0(l, NULL, "SELECT MAX(pid) FROM track_artist") + 1;
            if (!X(l, "INSERT INTO track_artist (pid, name, name_order, sort_name, has_songs, is_unknown) VALUES (?, 'Unknown Artist', ?, 'Unknown Artist', 1, 1)", AI(p), AI(UNKNOWN))) return 0;
        }
    } else {
        p = ONE(l, &ok, "SELECT pid FROM track_artist WHERE name = ? AND is_unknown = 0", AS(name));
        if (!ok || !p) {
            p = ONE0(l, NULL, "SELECT MAX(pid) FROM track_artist") + 1;
            char *sn = sort ? NULL : ms_make_sort_name(name);
            bool r = X(l, "INSERT INTO track_artist (pid, name, name_order, sort_name, has_songs, is_unknown) VALUES (?, ?, 0, ?, 1, 0)",
                       AI(p), AS(name), AS(sort ? sort : sn));
            free(sn);
            if (!r) return 0;
            ids_add(&l->d_track_artists, p);
        }
    }
    ids_add(&l->track_artists, p);
    return p;
}

static int64_t lib_artist(ms_lib_t *l, const char *name, const char *sort)
{
    bool ok;
    int64_t p;
    if (blank(name)) {
        p = unknown_row(l, "SELECT pid FROM artist WHERE is_unknown = 1 ORDER BY pid LIMIT 1", &ok);
        if (!ok) {
            p = new_pid();
            if (!X(l, "INSERT INTO artist (pid, kind, artwork_status, name, name_order, sort_name, is_unknown, has_songs) VALUES (?, 2, 0, 'Unknown Artist', ?, 'Unknown Artist', 1, 1)", AI(p), AI(UNKNOWN))) return 0;
        }
    } else {
        p = ONE(l, &ok, "SELECT pid FROM artist WHERE name = ? AND is_unknown = 0 ORDER BY has_songs DESC LIMIT 1", AS(name));
        if (!ok || !p) {
            p = new_pid();
            char *sn = sort ? NULL : ms_make_sort_name(name);
            bool r = X(l, "INSERT INTO artist (pid, kind, artwork_status, name, name_order, sort_name, is_unknown, has_songs) VALUES (?, 2, 0, ?, 0, ?, 0, 1)",
                       AI(p), AS(name), AS(sort ? sort : sn));
            free(sn);
            if (!r) return 0;
            ids_add(&l->d_artists, p);
        }
    }
    ids_add(&l->artists, p);
    return p;
}

#define ALBUM_COLS "INSERT INTO album (pid, kind, artwork_status, artist_pid, name, name_order, is_unknown, has_songs, sort_order, " \
                   "artist_order, sort_name, artist_count_calc, item_count) "

static int64_t lib_album(ms_lib_t *l, const char *name, const char *sort, int64_t artist_pid)
{
    bool ok;
    int64_t p;
    if (blank(name)) {
        p = unknown_row(l, "SELECT pid FROM album WHERE is_unknown = 1 ORDER BY pid LIMIT 1", &ok);
        if (!ok) {
            p = new_pid();
            if (!X(l, ALBUM_COLS "VALUES (?, 2, 0, ?, 'Unknown Album', ?, 1, 1, 0, ?, 'Unknown Album', 0, 0)", AI(p), AI(artist_pid), AI(UNKNOWN), AI(UNKNOWN))) return 0;
        }
    } else {
        p = ONE(l, &ok, "SELECT pid FROM album WHERE name = ? AND artist_pid = ? AND is_unknown = 0", AS(name), AI(artist_pid));
        if (!ok || !p) {
            p = new_pid();
            char *sn = sort ? NULL : ms_make_sort_name(name);
            bool r = X(l, ALBUM_COLS "VALUES (?, 2, 0, ?, ?, 0, 0, 1, 0, 0, ?, 0, 0)", AI(p), AI(artist_pid), AS(name), AS(sort ? sort : sn));
            free(sn);
            if (!r) return 0;
            ids_add(&l->d_albums, p);
        }
    }
    ids_add(&l->albums, p);
    return p;
}

static int64_t lib_composer(ms_lib_t *l, const char *name)
{
    bool ok;
    int64_t p;
    if (blank(name)) {
        p = unknown_row(l, "SELECT pid FROM composer WHERE is_unknown = 1 ORDER BY pid LIMIT 1", &ok);
        if (!ok) {
            p = ONE0(l, NULL, "SELECT MAX(pid) FROM composer") + 1;
            if (!X(l, "INSERT INTO composer (pid, name, name_order, sort_name, is_unknown, has_music) VALUES (?, 'Unknown Composer', ?, 'Unknown Composer', 1, 1)", AI(p), AI(UNKNOWN))) return 0;
        }
    } else {
        p = ONE(l, &ok, "SELECT pid FROM composer WHERE name = ? AND is_unknown = 0", AS(name));
        if (!ok || !p) {
            p = ONE0(l, NULL, "SELECT MAX(pid) FROM composer") + 1;
            char *sn = ms_make_sort_name(name);
            bool r = X(l, "INSERT INTO composer (pid, name, name_order, sort_name, is_unknown, has_music) VALUES (?, ?, 0, ?, 0, 1)", AI(p), AS(name), AS(sn));
            free(sn);
            if (!r) return 0;
            ids_add(&l->d_composers, p);
        }
    }
    ids_add(&l->composers, p);
    return p;
}

static int64_t kind_id(ms_lib_t *l, const char *kind)
{
    bool ok;
    int64_t i = ONE(l, &ok, "SELECT id FROM location_kind_map WHERE kind = ?", AS(kind));
    if (ok) return i;
    i = ONE0(l, NULL, "SELECT MAX(id) FROM location_kind_map") + 1;
    if (!X(l, "INSERT INTO location_kind_map (id, kind) VALUES (?, ?)", AI(i), AS(kind))) return -1;
    return i;
}

static int64_t base_location_id(ms_lib_t *l)
{
    bool ok;
    int64_t i = ONE0(l, &ok, "SELECT id FROM loc.base_location WHERE path = 'iPod_Control/Music'");
    if (ok) return i;
    i = ONE0(l, NULL, "SELECT MAX(id) FROM loc.base_location") + 1;
    if (!X(l, "INSERT INTO loc.base_location (id, path) VALUES (?, 'iPod_Control/Music')", AI(i))) return -1;
    return i;
}

static int64_t master(ms_lib_t *l)
{
    if (l->master) return l->master;
    bool ok;
    int64_t v = ONE0(l, &ok, "SELECT primary_container_pid FROM db_info LIMIT 1");
    if (!ok) v = ONE0(l, &ok, "SELECT pid FROM container WHERE distinguished_kind IS NULL OR distinguished_kind = 0 ORDER BY name_order LIMIT 1");
    if (!ok) { snprintf(l->err, sizeof l->err, "找不到主播放列表 (master container)"); return 0; }
    return l->master = v;
}

/* ---------------------------------------------------------------- add / delete */
typedef struct { int afmt; uint32_t ext; const char *kind; } fmt_t;
static const fmt_t FORMATS[] = {
    [MS_KIND_MP3] = { 301, 0x4D503320, "MPEG 音频文件" },
    [MS_KIND_AAC] = { 502, 0x4D344120, "AAC 音频文件" },
    [MS_KIND_ALAC] = { 503, 0x4D344120, "Apple Lossless 音频文件" },
    [MS_KIND_WAV] = { 110, 0x57415620, "WAV 音频文件" },
    [MS_KIND_AIFF] = { 111, 0x41494646, "AIFF 音频文件" },
};

int64_t ms_lib_add(ms_lib_t *l, const ms_song_t *s, const char *location)
{
    int64_t pid;
    bool ok;
    do {
        pid = new_pid();
        ONE(l, &ok, "SELECT 1 FROM item WHERE pid = ?", AI(pid));
    } while (ok);
    int64_t now = (int64_t)ms_unix_now() - 978307200LL;
    const char *aa_name = s->album_artist ? s->album_artist : s->artist;
    const char *aa_sort = s->album_artist ? s->sort_album_artist : s->sort_artist;
    int64_t genre = lib_genre(l, s->genre);
    int64_t ta = lib_track_artist(l, s->artist, s->sort_artist);
    int64_t ar = lib_artist(l, aa_name, aa_sort);
    int64_t al = ar ? lib_album(l, s->album, s->sort_album, ar) : 0;
    int64_t co = lib_composer(l, s->composer);
    int64_t m = master(l);
    if (!genre || !ta || !ar || !al || !co || !m) { if (!l->err[0]) snprintf(l->err, sizeof l->err, "创建艺人/专辑记录失败"); return 0; }
    bool any;
    int64_t mx = ONE0(l, &any, "SELECT MAX(physical_order) FROM item");
    int64_t phys = (any ? mx : -1) + 1;

    char *st = s->sort_title ? NULL : ms_make_sort_name(s->title);
    char *sa = (s->artist && !s->sort_artist) ? ms_make_sort_name(s->artist) : NULL;
    char *sal = (s->album && !s->sort_album) ? ms_make_sort_name(s->album) : NULL;
    char *saa = (s->album_artist && !s->sort_album_artist) ? ms_make_sort_name(s->album_artist) : NULL;
    bool r = X(l, "INSERT INTO item (pid, media_kind, is_song, date_modified, year, is_compilation, artwork_status, artwork_cache_id, "
                  "total_time_ms, track_number, track_count, disc_number, disc_count, genre_id, album_pid, artist_pid, composer_pid, "
                  "title, artist, album, album_artist, composer, sort_title, sort_artist, sort_album, sort_album_artist, sort_composer, "
                  "title_order, artist_order, album_order, genre_order, composer_order, album_artist_order, series_name_order, "
                  "comment, track_artist_pid, physical_order, has_lyrics, date_released) "
                  "VALUES (?, 1, 1, ?, ?, ?, 2, 0, ?, ?, ?, ?, ?, ?, ?, ?, ?, "
                  "?, ?, ?, ?, ?, ?, ?, ?, ?, ?, 0, 0, 0, 0, 0, 0, 100, ?, ?, ?, 0, 0)",
               AI(pid), AI(now), AI(s->year), AI(s->compilation ? 1 : 0), AD((double)(int64_t)(s->duration_ms + 0.5)),
               AI(s->track_number), AI(s->track_count), AI(s->disc_number), AI(s->disc_count), AI(genre), AI(al), AI(ar), AI(co),
               AS(s->title), AS(s->artist), AS(s->album), AS(s->album_artist), AS(s->composer),
               AS(s->sort_title ? s->sort_title : st),
               AS(s->artist ? (s->sort_artist ? s->sort_artist : sa) : NULL),
               AS(s->album ? (s->sort_album ? s->sort_album : sal) : NULL),
               AS(s->album_artist ? (s->sort_album_artist ? s->sort_album_artist : saa) : NULL),
               AS(s->composer), AS(s->comment), AI(ta), AI(phys));
    free(st); free(sa); free(sal); free(saa);
    if (!r) return 0;
    const fmt_t *f = &FORMATS[s->kind];
    int64_t samples = (int64_t)(s->duration_ms / 1000.0 * s->sample_rate + 0.5);
    int64_t base = base_location_id(l), kid = kind_id(l, f->kind);
    if (base < 0 || kid < 0) return 0;
    if (!X(l, "INSERT INTO avformat_info (item_pid, sub_id, audio_format, bit_rate, channels, sample_rate, duration) VALUES (?, 0, ?, ?, 0, ?, ?)",
           AI(pid), AI(f->afmt), AI(s->bitrate), AD(s->sample_rate), AI(samples))) return 0;
    if (!X(l, "INSERT INTO item_to_container (item_pid, container_pid, physical_order, shuffle_order) VALUES (?, ?, ?, NULL)", AI(pid), AI(m), AI(phys))) return 0;
    if (!X(l, "INSERT INTO loc.location (item_pid, sub_id, base_location_id, location_type, location, extension, kind_id, date_created, file_size) "
              "VALUES (?, 0, ?, ?, ?, ?, ?, ?, ?)",
           AI(pid), AI(base), AI(0x46494C45), AS(location), AI(f->ext), AI(kid), AI(now), AI(s->size))) return 0;
    if (!X(l, "INSERT INTO dyn.item_stats (item_pid) VALUES (?)", AI(pid))) return 0;
    ids_add(&l->dirty_items, pid);
    return pid;
}

static void touch_entities(ms_lib_t *l, int64_t pid)
{
    sqlite3_stmt *st = prep(l, "SELECT album_pid, artist_pid, track_artist_pid, composer_pid, genre_id FROM item WHERE pid = ?", (arg_t[]){ AI(pid) }, 1);
    if (!st) return;
    if (sqlite3_step(st) == SQLITE_ROW) {
        idset_t *sets[5] = { &l->albums, &l->artists, &l->track_artists, &l->composers, &l->genres };
        for (int i = 0; i < 5; i++) if (sqlite3_column_type(st, i) != SQLITE_NULL) ids_add(sets[i], sqlite3_column_int64(st, i));
    }
    sqlite3_reset(st);
}

static bool table_exists(ms_lib_t *l, const char *schema, const char *table)
{
    char q[160];
    bool ok;
    snprintf(q, sizeof q, "SELECT 1 FROM %s.sqlite_master WHERE type = 'table' AND name = ?", schema);
    ONE(l, &ok, q, AS(table));
    return ok;
}

bool ms_lib_delete(ms_lib_t *l, int64_t pid)
{
    static const char *const T[][3] = {
        { "main", "item", "pid" }, { "main", "avformat_info", "item_pid" }, { "main", "video_info", "item_pid" },
        { "main", "video_characteristics", "item_pid" }, { "main", "store_info", "item_pid" },
        { "main", "podcast_info", "item_pid" }, { "main", "item_to_container", "item_pid" },
        { "main", "container_seed", "item_pid" }, { "loc", "location", "item_pid" }, { "dyn", "item_stats", "item_pid" },
        { "dyn", "rental_info", "item_pid" }, { "ext", "lyrics", "item_pid" }, { "ext", "chapter", "item_pid" },
    };
    touch_entities(l, pid);
    for (unsigned i = 0; i < sizeof T / sizeof T[0]; i++) {
        if (!table_exists(l, T[i][0], T[i][1])) continue;
        char q[160];
        snprintf(q, sizeof q, "DELETE FROM %s.%s WHERE %s = ?", T[i][0], T[i][1], T[i][2]);
        if (!X(l, q, AI(pid))) return false;
    }
    return true;
}

/* ---------------------------------------------------------------- derived data */
static bool renumber(ms_lib_t *l)
{
    int64_t m = master(l);
    sqlite3_stmt *st = prep(l, "SELECT pid FROM item ORDER BY physical_order, pid", NULL, 0);
    if (!st) return false;
    int n = 0, cap = 0;
    int64_t *pids = NULL;
    while (sqlite3_step(st) == SQLITE_ROW) {
        if (n == cap) { cap = cap ? cap * 2 : 256; int64_t *p = realloc(pids, sizeof(int64_t) * (size_t)cap); if (!p) { free(pids); sqlite3_reset(st); return false; } pids = p; }
        pids[n++] = sqlite3_column_int64(st, 0);
    }
    sqlite3_reset(st);
    bool ok = true;
    for (int i = 0; i < n && ok; i++) {
        ok = X(l, "UPDATE item SET physical_order = ? WHERE pid = ? AND (physical_order IS NULL OR physical_order <> ?)", AI(i), AI(pids[i]), AI(i)) &&
             X(l, "UPDATE item_to_container SET physical_order = ? WHERE item_pid = ? AND container_pid = ? AND (physical_order IS NULL OR physical_order <> ?)",
               AI(i), AI(pids[i]), AI(m), AI(i));
    }
    free(pids);
    return ok;
}

static bool aggregates(ms_lib_t *l)
{
    bool ok;
    for (int i = 0; i < l->albums.n; i++) {
        int64_t a = l->albums.v[i];
        int64_t n = ONE(l, NULL, "SELECT COUNT(*) FROM item WHERE album_pid = ?", AI(a));
        int64_t unk = ONE(l, &ok, "SELECT is_unknown FROM album WHERE pid = ?", AI(a));
        if (n == 0 && !(ok && unk == 1)) { if (!X(l, "DELETE FROM album WHERE pid = ?", AI(a))) return false; continue; }
        if (!X(l, "UPDATE album SET item_count = ?, has_songs = ?, "
                  "artist_count_calc = (SELECT COUNT(DISTINCT track_artist_pid) FROM item WHERE album_pid = ?), "
                  "has_any_compilations = (SELECT IFNULL(MAX(is_compilation), 0) FROM item WHERE album_pid = ?) WHERE pid = ?",
               AI(n), AI(n ? 1 : 0), AI(a), AI(a), AI(a))) return false;
    }
    for (int i = 0; i < l->artists.n; i++) {
        int64_t a = l->artists.v[i];
        int64_t n = ONE(l, NULL, "SELECT COUNT(*) FROM item WHERE artist_pid = ?", AI(a));
        bool used;
        ONE(l, &used, "SELECT 1 FROM album WHERE artist_pid = ? LIMIT 1", AI(a));
        int64_t unk = ONE(l, &ok, "SELECT is_unknown FROM artist WHERE pid = ?", AI(a));
        if (n == 0 && !(ok && unk == 1) && !used) { if (!X(l, "DELETE FROM artist WHERE pid = ?", AI(a))) return false; continue; }
        if (!X(l, "UPDATE artist SET has_songs = ?, album_count = (SELECT COUNT(DISTINCT album_pid) FROM item WHERE artist_pid = ?), "
                  "has_non_compilation_tracks = (SELECT COUNT(*) > 0 FROM item WHERE artist_pid = ? AND IFNULL(is_compilation, 0) = 0) WHERE pid = ?",
               AI(n ? 1 : 0), AI(a), AI(a), AI(a))) return false;
    }
    for (int i = 0; i < l->track_artists.n; i++) {
        int64_t a = l->track_artists.v[i];
        int64_t n = ONE(l, NULL, "SELECT COUNT(*) FROM item WHERE track_artist_pid = ?", AI(a));
        int64_t unk = ONE(l, &ok, "SELECT is_unknown FROM track_artist WHERE pid = ?", AI(a));
        if (n == 0 && !(ok && unk == 1)) { if (!X(l, "DELETE FROM track_artist WHERE pid = ?", AI(a))) return false; continue; }
        if (!X(l, "UPDATE track_artist SET has_songs = ?, album_count = (SELECT COUNT(DISTINCT album_pid) FROM item WHERE track_artist_pid = ?), "
                  "has_non_compilation_tracks = (SELECT COUNT(*) > 0 FROM item WHERE track_artist_pid = ? AND IFNULL(is_compilation, 0) = 0) WHERE pid = ?",
               AI(n ? 1 : 0), AI(a), AI(a), AI(a))) return false;
    }
    for (int i = 0; i < l->composers.n; i++) {
        int64_t a = l->composers.v[i];
        int64_t n = ONE(l, NULL, "SELECT COUNT(*) FROM item WHERE composer_pid = ?", AI(a));
        int64_t unk = ONE(l, &ok, "SELECT is_unknown FROM composer WHERE pid = ?", AI(a));
        if (n == 0 && !(ok && unk == 1)) { if (!X(l, "DELETE FROM composer WHERE pid = ?", AI(a))) return false; continue; }
        if (!X(l, "UPDATE composer SET has_music = ? WHERE pid = ?", AI(n ? 1 : 0), AI(a))) return false;
    }
    for (int i = 0; i < l->genres.n; i++) {
        int64_t g = l->genres.v[i];
        int64_t n = ONE(l, NULL, "SELECT COUNT(*) FROM item WHERE genre_id = ?", AI(g));
        int64_t unk = ONE(l, &ok, "SELECT is_unknown FROM genre_map WHERE id = ?", AI(g));
        if (n == 0 && !(ok && unk == 1)) { if (!X(l, "DELETE FROM genre_map WHERE id = ?", AI(g))) return false; continue; }
        if (!X(l, "UPDATE genre_map SET has_music = ?, "
                  "artist_count_calc = (SELECT COUNT(DISTINCT track_artist_pid) FROM item WHERE genre_id = ?), "
                  "album_count_calc = (SELECT COUNT(DISTINCT album_pid) FROM item WHERE genre_id = ?), "
                  "compilation_count_calc = (SELECT COUNT(DISTINCT album_pid) FROM item WHERE genre_id = ? AND is_compilation = 1), "
                  "album_artist_count_calc = (SELECT COUNT(DISTINCT artist_pid) FROM item WHERE genre_id = ?) WHERE id = ?",
               AI(n ? 1 : 0), AI(g), AI(g), AI(g), AI(g), AI(g))) return false;
    }
    return true;
}

/* ---- merge_rank: dense 1-based ranks keeping the existing order */
typedef struct { int64_t id; char *key; int64_t old; bool has_old, dirty; int64_t rank; } rrow_t;

static bool clean_row(const rrow_t *r) { return !r->dirty && r->has_old && r->old > 0 && r->old < UNKNOWN; }

static int cmp_clean(const void *a, const void *b)
{
    const rrow_t *x = *(rrow_t *const *)a, *y = *(rrow_t *const *)b;
    if (x->old != y->old) return x->old < y->old ? -1 : 1;
    return x->id < y->id ? -1 : x->id > y->id;
}

static int cmp_key(const void *a, const void *b)
{
    const rrow_t *x = *(rrow_t *const *)a, *y = *(rrow_t *const *)b;
    int c = ms_collate(x->key, y->key);
    if (c) return c;
    return x->id < y->id ? -1 : x->id > y->id;     /* deterministic */
}

static int64_t merge_rank(rrow_t *rows, int n)
{
    rrow_t **lst = malloc(sizeof(rrow_t *) * (size_t)(n + 1)), **pend = malloc(sizeof(rrow_t *) * (size_t)(n + 1));
    int nl = 0, np = 0;
    if (!lst || !pend) { free(lst); free(pend); return -1; }
    for (int i = 0; i < n; i++) { if (clean_row(&rows[i])) lst[nl++] = &rows[i]; else pend[np++] = &rows[i]; }
    qsort(lst, (size_t)nl, sizeof *lst, cmp_clean);
    qsort(pend, (size_t)np, sizeof *pend, cmp_key);
    for (int k = 0; k < np; k++) {
        rrow_t *r = pend[k];
        int lo = 0, hi = nl;
        while (lo < hi) {
            int mid = (lo + hi) / 2;
            if (ms_collate(lst[mid]->key, r->key) <= 0) lo = mid + 1; else hi = mid;
        }
        memmove(&lst[lo + 1], &lst[lo], sizeof(rrow_t *) * (size_t)(nl - lo));
        lst[lo] = r;
        nl++;
    }
    int64_t rank = 0;
    rrow_t *prev = NULL;
    for (int i = 0; i < nl; i++) {
        rrow_t *r = lst[i];
        bool same = prev && (clean_row(prev) && clean_row(r) ? prev->old == r->old : ms_collate(prev->key, r->key) == 0);
        if (!same) rank++;
        r->rank = rank;
        prev = r;
    }
    free(lst);
    free(pend);
    return rank;
}

static char *col_text(sqlite3_stmt *st, int i)
{
    return sqlite3_column_type(st, i) == SQLITE_NULL ? NULL : ms_strdup((const char *)sqlite3_column_text(st, i));
}

/* rank one entity table; fills `out` (id -> order) and returns max order (mx * mult) */
static bool rank_table(ms_lib_t *l, const char *table, const char *idc, const char *namec, const char *sortc, const char *orderc,
                       idset_t *dirty, int64_t mult, omap_t *out, int64_t *maxo)
{
    char q[256];
    snprintf(q, sizeof q, "SELECT %s, %s, %s, %s, is_unknown FROM %s", idc, namec, sortc, orderc, table);
    sqlite3_stmt *st;
    if (sqlite3_prepare_v2(l->db, q, -1, &st, NULL) != SQLITE_OK) { fail(l, "rank"); return false; }
    int n = 0, cap = 0;
    struct row { int64_t id; bool has_name, unk, has_old; int64_t old; } *rows = NULL;
    rrow_t *named = NULL;
    int nn = 0;
    bool ok = true;
    /* sized from a count up front: no doubling (and copying) of big arrays */
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM %s", table);
    int64_t cnt = ONE0(l, NULL, q);
    while (sqlite3_step(st) == SQLITE_ROW) {
        if (n == cap) {
            cap = !cap && cnt > 0 && cnt < 1000000 ? (int)cnt + 1 : cap ? cap * 2 : 128;
            void *a = realloc(rows, sizeof *rows * (size_t)cap), *b = realloc(named, sizeof *named * (size_t)cap);
            if (a) rows = a;
            if (b) named = b;
            if (!a || !b) { ok = false; break; }
        }
        struct row *r = &rows[n++];
        r->id = sqlite3_column_int64(st, 0);
        r->has_name = sqlite3_column_type(st, 1) != SQLITE_NULL;
        r->has_old = sqlite3_column_type(st, 3) != SQLITE_NULL;
        r->old = sqlite3_column_int64(st, 3);
        r->unk = sqlite3_column_type(st, 4) != SQLITE_NULL && sqlite3_column_int64(st, 4) == 1;
        if (!r->unk && r->has_name) {
            rrow_t *x = &named[nn++];
            x->id = r->id;
            x->key = col_text(st, sqlite3_column_type(st, 2) != SQLITE_NULL ? 2 : 1);
            x->old = r->old;
            x->has_old = r->has_old;
            x->dirty = ids_has(dirty, r->id);
            x->rank = 0;
        }
    }
    sqlite3_finalize(st);
    int64_t mx = ok ? merge_rank(named, nn) : -1;
    if (mx < 0) ok = false;
    /* id -> rank lookup */
    omap_t rk = { NULL, 0 };
    if (ok) {
        rk.v = malloc(sizeof(kv_t) * (size_t)(nn + 1));
        out->v = malloc(sizeof(kv_t) * (size_t)(n + 1));
        if (!rk.v || !out->v) ok = false;
    }
    if (ok) {
        for (int i = 0; i < nn; i++) rk.v[i] = (kv_t){ named[i].id, named[i].rank };
        rk.n = nn;
        qsort(rk.v, (size_t)nn, sizeof(kv_t), cmp_kv);
        snprintf(q, sizeof q, "UPDATE %s SET %s = ? WHERE %s = ?", table, orderc, idc);
        out->n = 0;
        for (int i = 0; i < n && ok; i++) {
            struct row *r = &rows[i];
            int64_t order, rank = 0;
            if (r->unk) order = UNKNOWN;
            else if (!r->has_name) order = (mx + 1) * mult;
            else { omap_get(&rk, r->id, &rank); order = rank * mult; }
            out->v[out->n++] = (kv_t){ r->id, order };
            if (!r->has_old || r->old != order) ok = X(l, q, AI(order), AI(r->id));
        }
        qsort(out->v, (size_t)out->n, sizeof(kv_t), cmp_kv);
    }
    *maxo = mx * mult;
    for (int i = 0; i < nn; i++) free(named[i].key);
    free(named);
    free(rows);
    free(rk.v);
    return ok;
}

static int64_t pick(const omap_t *m, bool has, int64_t id, int64_t unk)
{
    int64_t o;
    if (!has || !omap_get(m, id, &o) || o == UNKNOWN) return unk;
    return o;
}

static bool orders(ms_lib_t *l)
{
    omap_t genre = { 0 }, ta = { 0 }, artist = { 0 }, comp = { 0 }, alname = { 0 }, album_sort = { 0 };
    int64_t max_genre, max_ta, max_ar, max_co, max_al;
    bool ok = rank_table(l, "genre_map", "id", "genre", "genre", "genre_order", &l->d_genres, 1, &genre, &max_genre) &&
              rank_table(l, "track_artist", "pid", "name", "sort_name", "name_order", &l->d_track_artists, 100, &ta, &max_ta) &&
              rank_table(l, "artist", "pid", "name", "sort_name", "name_order", &l->d_artists, 100, &artist, &max_ar) &&
              rank_table(l, "composer", "pid", "name", "sort_name", "name_order", &l->d_composers, 100, &comp, &max_co) &&
              rank_table(l, "album", "pid", "name", "sort_name", "name_order", &l->d_albums, 100, &alname, &max_al);
    sqlite3_stmt *st = NULL;
    rrow_t *tr = NULL, *aa = NULL;
    struct item { int64_t pid, ot, oa, oaa, oal, og, oc; int64_t tap, alp, gid, cop; bool h_tap, h_alp, h_gid, h_cop;
                  bool h_ot, h_oa, h_oaa, h_oal, h_og, h_oc; } *items = NULL;
    int ni = 0, cap = 0, naa = 0;
    if (!ok) goto out;

    /* albums: sort_order and artist_order */
    {
        int na = 0, acap = 0;
        struct al { int64_t pid, so, ao, apid; bool h_so, h_ao, h_apid, unk, h_name; } *als = NULL;
        if (sqlite3_prepare_v2(l->db, "SELECT pid, sort_order, artist_order, artist_pid, is_unknown, name FROM album", -1, &st, NULL) != SQLITE_OK) { ok = false; goto out; }
        while (sqlite3_step(st) == SQLITE_ROW) {
            if (na == acap) { acap = acap ? acap * 2 : 128; void *p = realloc(als, sizeof *als * (size_t)acap); if (!p) { ok = false; break; } als = p; }
            struct al *a = &als[na++];
            a->pid = sqlite3_column_int64(st, 0);
            a->h_so = sqlite3_column_type(st, 1) != SQLITE_NULL; a->so = sqlite3_column_int64(st, 1);
            a->h_ao = sqlite3_column_type(st, 2) != SQLITE_NULL; a->ao = sqlite3_column_int64(st, 2);
            a->h_apid = sqlite3_column_type(st, 3) != SQLITE_NULL; a->apid = sqlite3_column_int64(st, 3);
            a->unk = sqlite3_column_type(st, 4) != SQLITE_NULL && sqlite3_column_int64(st, 4) == 1;
            a->h_name = sqlite3_column_type(st, 5) != SQLITE_NULL;
        }
        sqlite3_finalize(st);
        st = NULL;
        album_sort.v = malloc(sizeof(kv_t) * (size_t)(na + 1));
        if (!album_sort.v) ok = false;
        for (int i = 0; i < na && ok; i++) {
            struct al *a = &als[i];
            bool h_sort;
            int64_t sort, aorder, tmp;
            bool h_aorder = true;
            if (a->unk) { sort = max_al + 100; h_sort = true; }
            else if (!a->h_name) { sort = a->so; h_sort = a->h_so; }
            else { h_sort = omap_get(&alname, a->pid, &sort); }
            if (a->unk) aorder = UNKNOWN;
            else if (a->h_apid && omap_get(&artist, a->apid, &tmp)) aorder = tmp;
            else { aorder = a->ao; h_aorder = a->h_ao; }
            if (h_sort) album_sort.v[album_sort.n++] = (kv_t){ a->pid, sort };
            bool diff = h_sort != a->h_so || (h_sort && sort != a->so) || h_aorder != a->h_ao || (h_aorder && aorder != a->ao);
            if (diff) {
                ok = x_(l, "UPDATE album SET sort_order = ?, artist_order = ? WHERE pid = ?",
                        (arg_t[]){ h_sort ? AI(sort) : AS(NULL), h_aorder ? AI(aorder) : AS(NULL), AI(a->pid) }, 3);
            }
        }
        free(als);
        if (!ok) goto out;
        qsort(album_sort.v, (size_t)album_sort.n, sizeof(kv_t), cmp_kv);
    }

    int64_t ta_unk = max_ta + 100, co_unk = max_co + 100, genre_unk = (max_genre + 1) * 100;
    if (sqlite3_prepare_v2(l->db, "SELECT pid, title, sort_title, title_order, track_artist_pid, artist_pid, album_pid, genre_id, composer_pid, "
                                  "artist_order, album_artist_order, album_order, genre_order, composer_order, "
                                  "COALESCE(sort_album_artist, album_artist, sort_artist, artist) FROM item", -1, &st, NULL) != SQLITE_OK) { ok = false; goto out; }
    int64_t nitems = ms_lib_track_count(l);
    while (sqlite3_step(st) == SQLITE_ROW) {
        if (ni == cap) {
            cap = !cap && nitems > 0 && nitems < 1000000 ? (int)nitems + 1 : cap ? cap * 2 : 256;
            void *a = realloc(items, sizeof *items * (size_t)cap), *b = realloc(tr, sizeof *tr * (size_t)cap), *c = realloc(aa, sizeof *aa * (size_t)cap);
            if (a) items = a;
            if (b) tr = b;
            if (c) aa = c;
            if (!a || !b || !c) { ok = false; break; }
        }
        struct item *it = &items[ni];
        it->pid = sqlite3_column_int64(st, 0);
#define COL(field, hfield, i) do { it->hfield = sqlite3_column_type(st, i) != SQLITE_NULL; it->field = sqlite3_column_int64(st, i); } while (0)
        COL(ot, h_ot, 3); COL(tap, h_tap, 4); COL(alp, h_alp, 6); COL(gid, h_gid, 7); COL(cop, h_cop, 8);
        COL(oa, h_oa, 9); COL(oaa, h_oaa, 10); COL(oal, h_oal, 11); COL(og, h_og, 12); COL(oc, h_oc, 13);
#undef COL
        bool dirty = ids_has(&l->dirty_items, it->pid);
        rrow_t *t = &tr[ni];
        t->id = it->pid;
        t->key = col_text(st, sqlite3_column_type(st, 2) != SQLITE_NULL ? 2 : 1);
        if (!t->key) t->key = ms_strdup("");
        t->old = it->ot;
        t->has_old = it->h_ot;
        t->dirty = dirty;
        t->rank = 0;
        if (sqlite3_column_type(st, 14) != SQLITE_NULL) {
            rrow_t *x = &aa[naa++];
            x->id = it->pid;
            x->key = col_text(st, 14);
            x->old = it->oaa;
            x->has_old = it->h_oaa;
            x->dirty = dirty;
            x->rank = 0;
        }
        ni++;
    }
    sqlite3_finalize(st);
    st = NULL;
    if (!ok) goto out;
    if (merge_rank(tr, ni) < 0) { ok = false; goto out; }
    int64_t maxaa = merge_rank(aa, naa);
    if (maxaa < 0) { ok = false; goto out; }
    int64_t ar_unk = maxaa * 100 + 100;
    omap_t aam = { malloc(sizeof(kv_t) * (size_t)(naa + 1)), 0 };
    if (!aam.v) { ok = false; goto out; }
    for (int i = 0; i < naa; i++) aam.v[aam.n++] = (kv_t){ aa[i].id, aa[i].rank };
    qsort(aam.v, (size_t)aam.n, sizeof(kv_t), cmp_kv);
    for (int i = 0; i < ni && ok; i++) {
        struct item *it = &items[i];
        int64_t t = tr[i].rank * 100;
        int64_t a = pick(&ta, it->h_tap, it->tap, ta_unk);
        int64_t r, aav = omap_get(&aam, it->pid, &r) ? r * 100 : ar_unk;
        int64_t al = max_al + 100;
        if (it->h_alp && omap_get(&album_sort, it->alp, &r)) al = r;
        int64_t go, g = genre_unk;
        if (it->h_gid && omap_get(&genre, it->gid, &go) && go != UNKNOWN) g = go * 100;
        int64_t c = pick(&comp, it->h_cop, it->cop, co_unk);
        bool same = it->h_ot && it->ot == t && it->h_oa && it->oa == a && it->h_oaa && it->oaa == aav &&
                    it->h_oal && it->oal == al && it->h_og && it->og == g && it->h_oc && it->oc == c;
        if (!same)
            ok = X(l, "UPDATE item SET title_order = ?, artist_order = ?, album_artist_order = ?, album_order = ?, "
                      "genre_order = ?, composer_order = ? WHERE pid = ?", AI(t), AI(a), AI(aav), AI(al), AI(g), AI(c), AI(it->pid));
    }
    free(aam.v);
out:
    if (st) sqlite3_finalize(st);
    for (int i = 0; i < ni && tr; i++) free(tr[i].key);
    for (int i = 0; i < naa; i++) free(aa[i].key);
    free(tr); free(aa); free(items);
    free(genre.v); free(ta.v); free(artist.v); free(comp.v); free(alname.v); free(album_sort.v);
    return ok;
}

bool ms_lib_finish(ms_lib_t *l)
{
    if (!renumber(l)) return false;
    if (!aggregates(l)) return false;
    if (!orders(l)) return false;
    if (!X0(l, "UPDATE track_size_calc SET size = (SELECT IFNULL(SUM(l.file_size), 0) FROM loc.location l JOIN item i ON i.pid = l.item_pid WHERE i.media_kind = 1) WHERE kind = 'audio'"))
        return false;
    return X(l, "UPDATE container SET date_modified = ? WHERE pid = ?", AI((int64_t)ms_unix_now() - 978307200LL), AI(master(l)));
}
