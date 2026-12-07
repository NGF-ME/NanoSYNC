/*
 * ms_memvfs.c — SQLite VFS over chunked in-memory files (see ms_memvfs.h).
 *
 * Only the engine's own connection uses it, from one thread, so there is no
 * locking. Files not added beforehand (journals, if journal_mode is not
 * MEMORY) are created on demand and removed by xDelete or on close.
 * Randomness, sleep and time come from the default VFS.
 */
#include <string.h>
#include <stdlib.h>
#include "sqlite3.h"
#include "ms_memvfs.h"

typedef struct mfile {
    struct mfile *next;
    char *name;            /* NULL: anonymous (temp) */
    ms_cbuf_t data;
    int open;
    bool doomed;           /* deleted while open: free on the last close */
} mfile_t;

typedef struct {
    sqlite3_file base;
    mfile_t *f;
    bool delete_on_close;
} mconn_t;

static mfile_t *g_files;
static sqlite3_vfs *g_orig;

static mfile_t *find(const char *name)
{
    for (mfile_t *f = g_files; f; f = f->next) if (f->name && !strcmp(f->name, name)) return f;
    return NULL;
}

static void unlink_file(mfile_t *f)
{
    for (mfile_t **pp = &g_files; *pp; pp = &(*pp)->next)
        if (*pp == f) { *pp = f->next; break; }
    ms_cbuf_free(&f->data);
    free(f->name);
    free(f);
}

static mfile_t *create(const char *name)
{
    mfile_t *f = calloc(1, sizeof *f);
    if (!f) return NULL;
    if (name && !(f->name = ms_strdup(name))) { free(f); return NULL; }
    f->next = g_files;
    g_files = f;
    return f;
}

/* ---- file methods ---- */
static int m_close(sqlite3_file *pf)
{
    mconn_t *c = (mconn_t *)pf;
    mfile_t *f = c->f;
    if (f && --f->open <= 0 && (c->delete_on_close || f->doomed || !f->name)) unlink_file(f);
    c->f = NULL;
    return SQLITE_OK;
}

static int m_read(sqlite3_file *pf, void *buf, int n, sqlite3_int64 off)
{
    mfile_t *f = ((mconn_t *)pf)->f;
    uint32_t got = off < 0 || off > 0xFFFFFFFFll ? 0 : ms_cbuf_read(&f->data, (uint32_t)off, buf, (uint32_t)n);
    if (got < (uint32_t)n) {
        memset((uint8_t *)buf + got, 0, (size_t)n - got);
        return SQLITE_IOERR_SHORT_READ;
    }
    return SQLITE_OK;
}

static int m_write(sqlite3_file *pf, const void *buf, int n, sqlite3_int64 off)
{
    mfile_t *f = ((mconn_t *)pf)->f;
    if (off < 0 || off + n > 0xFFFFFFFFll) return SQLITE_FULL;
    if (!ms_cbuf_pwrite(&f->data, (uint32_t)off, buf, (uint32_t)n)) { f->data.oom = false; return SQLITE_IOERR_NOMEM; }
    return SQLITE_OK;
}

static int m_truncate(sqlite3_file *pf, sqlite3_int64 size)
{
    mfile_t *f = ((mconn_t *)pf)->f;
    if (size < 0 || size > 0xFFFFFFFFll) return SQLITE_FULL;
    if (!ms_cbuf_truncate(&f->data, (uint32_t)size)) { f->data.oom = false; return SQLITE_IOERR_NOMEM; }
    return SQLITE_OK;
}

static int m_sync(sqlite3_file *pf, int flags) { (void)pf; (void)flags; return SQLITE_OK; }
static int m_size(sqlite3_file *pf, sqlite3_int64 *size) { *size = ((mconn_t *)pf)->f->data.len; return SQLITE_OK; }
static int m_lock(sqlite3_file *pf, int l) { (void)pf; (void)l; return SQLITE_OK; }
static int m_reserved(sqlite3_file *pf, int *out) { (void)pf; *out = 0; return SQLITE_OK; }
static int m_fcntl(sqlite3_file *pf, int op, void *arg) { (void)pf; (void)op; (void)arg; return SQLITE_NOTFOUND; }
static int m_sector(sqlite3_file *pf) { (void)pf; return 512; }
static int m_caps(sqlite3_file *pf) { (void)pf; return 0; }

static const sqlite3_io_methods IO = {
    1, m_close, m_read, m_write, m_truncate, m_sync, m_size,
    m_lock, m_lock, m_reserved, m_fcntl, m_sector, m_caps,
    NULL, NULL, NULL, NULL, NULL, NULL
};

/* ---- vfs methods ---- */
static int v_open(sqlite3_vfs *v, sqlite3_filename name, sqlite3_file *pf, int flags, int *out)
{
    (void)v;
    mconn_t *c = (mconn_t *)pf;
    memset(c, 0, sizeof *c);
    mfile_t *f = name ? find(name) : NULL;
    if (!f) {
        if (name && !(flags & SQLITE_OPEN_CREATE)) return SQLITE_CANTOPEN;
        f = create(name);
        if (!f) return SQLITE_NOMEM;
    }
    f->open++;
    c->f = f;
    c->delete_on_close = (flags & SQLITE_OPEN_DELETEONCLOSE) != 0;
    c->base.pMethods = &IO;
    if (out) *out = flags;
    return SQLITE_OK;
}

static int v_delete(sqlite3_vfs *v, const char *name, int sync)
{
    (void)v; (void)sync;
    mfile_t *f = find(name);
    if (f) {
        if (f->open) f->doomed = true;
        else unlink_file(f);
    }
    return SQLITE_OK;
}

static int v_access(sqlite3_vfs *v, const char *name, int flags, int *res)
{
    (void)v; (void)flags;
    mfile_t *f = find(name);
    *res = f && !f->doomed;
    return SQLITE_OK;
}

static int v_fullpath(sqlite3_vfs *v, const char *name, int n, char *out)
{
    (void)v;
    sqlite3_snprintf(n, out, "%s", name);
    return SQLITE_OK;
}

static int v_random(sqlite3_vfs *v, int n, char *out) { (void)v; return g_orig->xRandomness(g_orig, n, out); }
static int v_sleep(sqlite3_vfs *v, int us) { (void)v; return g_orig->xSleep(g_orig, us); }
static int v_time(sqlite3_vfs *v, double *t) { (void)v; return g_orig->xCurrentTime(g_orig, t); }
static int v_lasterr(sqlite3_vfs *v, int n, char *buf) { (void)v; if (n > 0) buf[0] = 0; return 0; }
static int v_time64(sqlite3_vfs *v, sqlite3_int64 *t)
{
    (void)v;
    if (g_orig->iVersion >= 2 && g_orig->xCurrentTimeInt64) return g_orig->xCurrentTimeInt64(g_orig, t);
    double d;
    int rc = g_orig->xCurrentTime(g_orig, &d);
    *t = (sqlite3_int64)(d * 86400000.0);
    return rc;
}

static sqlite3_vfs g_vfs = {
    2, sizeof(mconn_t), 512, NULL, MS_MEMVFS_NAME, NULL,
    v_open, v_delete, v_access, v_fullpath,
    NULL, NULL, NULL, NULL,
    v_random, v_sleep, v_time, v_lasterr, v_time64,
    NULL, NULL, NULL
};

bool ms_memvfs_register(void)
{
    if (g_orig) return true;
    if (sqlite3_initialize() != SQLITE_OK) return false;
    g_orig = sqlite3_vfs_find(NULL);
    if (!g_orig) return false;
    if (sqlite3_vfs_register(&g_vfs, 0) != SQLITE_OK) { g_orig = NULL; return false; }
    return true;
}

bool ms_memvfs_add(const char *name, ms_cbuf_t *data)
{
    mfile_t *f = find(name);
    if (f && f->open) return false;
    if (f) unlink_file(f);
    f = create(name);
    if (!f) return false;
    f->data = *data;
    memset(data, 0, sizeof *data);
    return true;
}

const ms_cbuf_t *ms_memvfs_get(const char *name)
{
    mfile_t *f = find(name);
    return f ? &f->data : NULL;
}

void ms_memvfs_remove(const char *name)
{
    mfile_t *f = find(name);
    if (f) {
        if (f->open) f->doomed = true;
        else unlink_file(f);
    }
}
