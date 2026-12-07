/*
 * ms_sqlite_os.c — SQLite's OS layer on the iPod (SQLITE_OS_OTHER).
 *
 * The engine only uses in-memory databases (sqlite3_deserialize into the
 * memdb VFS, ATTACH ':memory:'), so the default VFS never opens a file: it
 * only has to exist and supply randomness, sleep and the time to memdb.
 */
#include <string.h>
#include <stdint.h>
#include "sqlite3.h"
#include "ms_plat.h"
#include "nano_os.h"

static int v_open(sqlite3_vfs *v, sqlite3_filename name, sqlite3_file *f, int flags, int *out)
{
    (void)v; (void)name; (void)flags; (void)out;
    f->pMethods = NULL;
    return SQLITE_CANTOPEN;
}
static int v_delete(sqlite3_vfs *v, const char *name, int sync) { (void)v; (void)name; (void)sync; return SQLITE_OK; }
static int v_access(sqlite3_vfs *v, const char *name, int flags, int *res) { (void)v; (void)name; (void)flags; *res = 0; return SQLITE_OK; }
static int v_fullpath(sqlite3_vfs *v, const char *name, int n, char *out)
{
    (void)v;
    sqlite3_snprintf(n, out, "%s", name);
    return SQLITE_OK;
}
static int v_random(sqlite3_vfs *v, int n, char *out) { (void)v; ms_random(out, (uint32_t)n); return n; }
static int v_sleep(sqlite3_vfs *v, int us) { (void)v; nano_sleep_ms(us < 1000 ? 1 : (uint32_t)(us / 1000)); return us; }
static int v_time64(sqlite3_vfs *v, sqlite3_int64 *t)
{
    (void)v;
    /* Julian day number in milliseconds */
    *t = (sqlite3_int64)ms_unix_now() * 1000 + 210866760000000LL;
    return SQLITE_OK;
}
static int v_time(sqlite3_vfs *v, double *t)
{
    sqlite3_int64 i;
    v_time64(v, &i);
    *t = i / 86400000.0;
    return SQLITE_OK;
}
static int v_lasterr(sqlite3_vfs *v, int n, char *buf) { (void)v; if (n > 0) buf[0] = 0; return 0; }

static sqlite3_vfs g_vfs = {
    2,                 /* iVersion */
    sizeof(int),       /* szOsFile (never opened) */
    256,               /* mxPathname */
    NULL, "nano", NULL,
    v_open, v_delete, v_access, v_fullpath,
    NULL, NULL, NULL, NULL,   /* no dlopen */
    v_random, v_sleep, v_time, v_lasterr, v_time64,
    NULL, NULL, NULL
};

int sqlite3_os_init(void) { return sqlite3_vfs_register(&g_vfs, 1); }
int sqlite3_os_end(void) { return SQLITE_OK; }

/* the mini libc has no libm; SQLite only needs fabs */
double fabs(double x)
{
    union { double d; uint64_t u; } v = { x };
    v.u &= ~(1ull << 63);
    return v.d;
}
