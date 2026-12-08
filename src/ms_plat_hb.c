/*
 * ms_plat_hb.c — ms_plat.h on the iPod nano 7 (RetailOS 1.1.2).
 *
 * Readers and the writer drive the firmware file object directly (the same
 * entry points as NanoApps' hb_fs.c) so that several readers can be open at
 * once, each with its own object and deblock cache, and so that write errors
 * are seen. Everything else goes through hb_fs_*.
 *
 * When the NanoNET service is running (NetEase / BT PAN were opened since
 * boot), its threads may be using files at the same time: NanoNCM plays and
 * downloads songs in the background. Neither hb_fs nor the firmware file
 * calls may run in two tasks at once (a read in the UI task during a copy hung
 * this app), so every call here then takes NanoNET's file lock, the one all of
 * its and NanoNCM's file access goes through.
 */
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <stdarg.h>
#include "hb_sdk.h"
#include "nano_os.h"
#include "ms_plat.h"
#include "nanonet.h"

#define VOL_MAIN    0
#define OBJ_BYTES   0x400      /* the firmware object is ~0x60; hb_fs.c found it writes past that */
#define CACHE_BYTES 0x1010
#define IO_CHUNK    0x40000u   /* one firmware read/write call is capped */

typedef void (*fobj_open_fn) (void *o, const char *path, int a2, int a3, uint32_t a4, uint32_t a5, void *a6);
typedef void (*fobj_close_fn)(void *o);
typedef int  (*fobj_ready_fn)(void *o);
typedef int  (*fobj_read_fn) (void *o, uint32_t n, void *buf, uint32_t *got);
typedef int  (*fobj_write_fn)(void *o, uint32_t n, const void *buf, uint32_t *put);
typedef int  (*fobj_trunc_fn)(void *o, uint32_t len);
typedef int  (*fobj_sync_fn) (void *o);

#define FOBJ_OPEN  ((fobj_open_fn) (0x084137a8u | 1u))
#define FOBJ_CLOSE ((fobj_close_fn)(0x08423be0u | 1u))
#define FOBJ_READY ((fobj_ready_fn)(0x08417e18u | 1u))
#define FOBJ_READ  ((fobj_read_fn) (0x0841cddcu | 1u))
#define FOBJ_WRITE ((fobj_write_fn)(0x0841ba42u | 1u))
#define FOBJ_TRUNC ((fobj_trunc_fn)(0x0841b09eu | 1u))
#define FOBJ_SYNC  ((fobj_sync_fn) (0x0840718cu | 1u))

/* ------------------------------------------------------------ NanoNET lock */
static nano_mutex_t *g_lock;
static bool g_lock_looked;

/* the running NanoNET, as nanonet_client.c finds it (header + a heartbeat of
   this boot); looked up once, before any other file access */
static void find_lock(void)
{
    g_lock_looked = true;
    char buf[48];
    uint32_t n = hb_fs_exists(NANONET_LOC_PATH) ? hb_fs_read(NANONET_LOC_PATH, buf, sizeof buf - 1) : 0;
    if (!n) return;
    buf[n] = 0;
    char *end;
    uint32_t addr = (uint32_t)strtoul(buf, &end, 16), nonce = (uint32_t)strtoul(end, NULL, 16);
    if (addr < 0x08000000u || addr >= 0x0c000000u - sizeof(nanonet_api_t) || (addr & 3u)) return;
    nanonet_api_t *a = (nanonet_api_t *)(uintptr_t)addr;
    if (a->magic != NANONET_MAGIC || a->self != a || a->nonce != nonce || a->size < sizeof(nanonet_api_t)) return;
    for (int i = 0; i < 120; i++) {
        uint32_t now = nano_ms(), alive = a->alive_ms;
        if (alive <= now && now - alive < 1500) {
            g_lock = a->fs_lock();
            ms_log("plat: NanoNET running, sharing its file lock");
            return;
        }
        if (alive > now + 50) return;                 /* from a previous boot */
        nano_sleep_ms(25);
    }
}

static void L(void)
{
    if (!g_lock_looked) find_lock();
    if (g_lock) nano_mutex_lock(g_lock);
}
static void U(void) { if (g_lock) nano_mutex_unlock(g_lock); }

/* one firmware file: object + 32-byte aligned deblock cache in one block */
typedef struct { void *mem; uint8_t *obj, *cache; } fobj_t;

static bool fobj_open(fobj_t *f, const char *path, bool write)
{
    f->mem = malloc(OBJ_BYTES + CACHE_BYTES + 64);
    if (!f->mem) return false;
    uintptr_t p = ((uintptr_t)f->mem + 31) & ~(uintptr_t)31;
    f->cache = (uint8_t *)p;
    f->obj = f->cache + ((CACHE_BYTES + 31) & ~31u);
    memset(f->cache, 0, CACHE_BYTES);
    memset(f->obj, 0, OBJ_BYTES);
    L();
    FOBJ_OPEN(f->obj, path, write ? 0 : 1, VOL_MAIN, 0x1000, 1, f->cache);
    bool ok = FOBJ_READY(f->obj) != 0;
    if (!ok) FOBJ_CLOSE(f->obj);
    U();
    if (ok) return true;
    free(f->mem);
    f->mem = NULL;
    return false;
}

static void fobj_close(fobj_t *f)
{
    if (!f->mem) return;
    L();
    FOBJ_CLOSE(f->obj);
    U();
    free(f->mem);
    f->mem = NULL;
}

/* ------------------------------------------------------------------ readers */
/* The firmware fails a read that starts at the end of the file (instead of
   returning 0 bytes), so a reader stops at the size it had when opened: a file
   whose size is a multiple of the caller's buffer must not end in an error. */
struct ms_reader { fobj_t f; bool eof; int64_t size, pos; };

ms_reader_t *ms_ropen(const char *path)
{
    ms_reader_t *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->size = ms_fsize(path);
    if (!fobj_open(&r->f, path, false)) { free(r); return NULL; }
    return r;
}

int32_t ms_rread(ms_reader_t *r, void *buf, uint32_t n)
{
    uint8_t *d = buf;
    uint32_t total = 0;
    while (total < n && !r->eof) {
        uint32_t want = n - total;
        if (want > IO_CHUNK) want = IO_CHUNK;
        if (r->size >= 0) {
            if (r->pos >= r->size) { r->eof = true; break; }
            if ((int64_t)want > r->size - r->pos) want = (uint32_t)(r->size - r->pos);
        }
        uint64_t got64 = 0;   /* the firmware stores 64 bits here */
        L();
        int rc = FOBJ_READ(r->f.obj, want, d + total, (uint32_t *)&got64);
        U();
        if (rc != 0) {
            if (total) { r->eof = true; break; }
            return -1;
        }
        uint32_t got = (uint32_t)got64;
        total += got;
        r->pos += got;
        if (got < want) r->eof = true;
    }
    return (int32_t)total;
}

void ms_rclose(ms_reader_t *r)
{
    if (!r) return;
    fobj_close(&r->f);
    free(r);
}

/* ------------------------------------------------------------------- writer */
static fobj_t g_w;
static uint32_t g_wput, g_wcrc;
static bool g_wbad;
static char g_wpath[256];

static uint32_t crc32_add(uint32_t crc, const uint8_t *p, uint32_t n)
{
    crc = ~crc;
    while (n--) {
        crc ^= *p++;
        for (int k = 0; k < 8; k++) crc = crc >> 1 ^ (0xEDB88320u & (0u - (crc & 1)));
    }
    return ~crc;
}

/* Read a written file back and compare. A file was once found on disk with
   its last partial sector replaced by other data although every call had
   succeeded; library and state files are therefore checked (song copies,
   large and replaceable, only by size). */
static bool readback_ok(const char *path, uint32_t len, uint32_t crc)
{
    if (!strncmp(path, "/iPod_Control/Music/", 20)) return true;
    ms_reader_t *r = ms_ropen(path);
    uint8_t *buf = malloc(4096);
    uint32_t c = 0, total = 0;
    bool ok = r && buf;
    /* exactly len bytes (the size was checked already): the firmware reports
       an error, not 0, for a read that starts at the end of the file */
    while (ok && total < len) {
        int32_t k = ms_rread(r, buf, len - total < 4096 ? len - total : 4096);
        if (k <= 0) { ok = false; break; }
        c = crc32_add(c, buf, (uint32_t)k);
        total += (uint32_t)k;
    }
    free(buf);
    if (r) ms_rclose(r);
    ok = ok && total == len && c == crc;
    if (!ok) ms_log("write %s: read back %u bytes, crc %08x, expected %u bytes crc %08x", path, (unsigned)total,
                    (unsigned)c, (unsigned)len, (unsigned)crc);
    return ok;
}

bool ms_wopen(const char *path)
{
    if (g_w.mem) return false;
    g_wput = 0;
    g_wcrc = 0;
    g_wbad = false;
    snprintf(g_wpath, sizeof g_wpath, "%s", path);
    return fobj_open(&g_w, path, true);
}

bool ms_wwrite(const void *data, uint32_t n)
{
    if (!g_w.mem || g_wbad) return false;
    const uint8_t *p = data;
    while (n) {
        uint32_t chunk = n > IO_CHUNK ? IO_CHUNK : n;
        uint64_t put = 0;
        L();
        int rc = FOBJ_WRITE(g_w.obj, chunk, p, (uint32_t *)&put);
        U();
        if (rc != 0 || (uint32_t)put != chunk) {
            g_wbad = true;
            return false;
        }
        g_wcrc = crc32_add(g_wcrc, p, chunk);
        p += chunk;
        n -= chunk;
        g_wput += chunk;
    }
    return true;
}

bool ms_wclose(void)
{
    if (!g_w.mem) return false;
    L();
    int rt = FOBJ_TRUNC(g_w.obj, g_wput);
    int rs = FOBJ_SYNC(g_w.obj);
    U();
    fobj_close(&g_w);
    /* the size on disk is the real test that the file is complete */
    L();
    uint32_t sz = hb_fs_size(g_wpath);
    bool there = g_wput || hb_fs_exists(g_wpath);
    U();
    bool ok = !g_wbad && sz == g_wput && there;
    if (!ok) ms_log("write %s: %u of %u bytes (trunc %d sync %d)", g_wpath, (unsigned)sz, (unsigned)g_wput, rt, rs);
    return ok && readback_ok(g_wpath, g_wput, g_wcrc);
}

/* --------------------------------------------------------------- whole files */
uint8_t *ms_read_all(const char *path, uint32_t *len)
{
    int64_t fsz = ms_fsize(path);
    if (fsz < 0) return NULL;
    uint32_t sz = (uint32_t)fsz;
    uint8_t *b = malloc(sz + 1);
    if (!b) return NULL;
    ms_reader_t *r = ms_ropen(path);
    if (!r) { free(b); return NULL; }
    int32_t got = sz ? ms_rread(r, b, sz) : 0;
    ms_rclose(r);
    if (got < 0 || (uint32_t)got != sz) { free(b); return NULL; }
    b[sz] = 0;
    *len = sz;
    return b;
}

bool ms_write_all(const char *path, const void *data, uint32_t len)
{
    if (!ms_wopen(path)) return false;
    bool ok = ms_wwrite(data, len);
    return ms_wclose() && ok;
}

/* ------------------------------------------------------------------ metadata */
bool ms_exists(const char *path) { L(); bool r = hb_fs_exists(path); U(); return r; }
bool ms_isdir(const char *path) { L(); bool r = hb_fs_exists(path) && hb_fs_is_dir(path); U(); return r; }
int64_t ms_fsize(const char *path)
{
    L();
    int64_t r = !hb_fs_exists(path) || hb_fs_is_dir(path) ? -1 : (int64_t)hb_fs_size(path);
    U();
    return r;
}
bool ms_mkdir(const char *path) { L(); bool r = hb_fs_mkdir(path); U(); return r || ms_isdir(path); }
bool ms_remove(const char *path)
{
    L();
    if (hb_fs_exists(path)) hb_fs_remove(path);
    bool r = !hb_fs_exists(path);
    U();
    return r;
}

/* --------------------------------------------------------------- directories */
struct ms_dir { hb_dir_t d; };

ms_dir_t *ms_dopen(const char *path)
{
    if (!ms_isdir(path)) return NULL;
    ms_dir_t *d = calloc(1, sizeof *d);
    if (!d) return NULL;
    L();
    bool ok = hb_fs_dir_open(&d->d, path, false);
    U();
    if (!ok) { free(d); return NULL; }
    return d;
}

bool ms_dnext(ms_dir_t *d, char *name, int cap, bool *is_dir)
{
    for (;;) {
        bool dir = false;
        L();
        bool more = hb_fs_dir_next(&d->d, name, cap, &dir);
        U();
        if (!more) return false;
        /* names come relative to the opened folder; keep the last component */
        char *slash = strrchr(name, '/');
        if (slash && slash[1]) memmove(name, slash + 1, strlen(slash + 1) + 1);
        if (!name[0] || !strcmp(name, ".") || !strcmp(name, "..")) continue;
        *is_dir = dir;
        return true;
    }
}

void ms_dclose(ms_dir_t *d)
{
    if (!d) return;
    L();
    hb_fs_dir_close(&d->d);
    U();
    free(d);
}

/* ---------------------------------------------------------------------- misc */
static int64_t days_from_civil(int y, unsigned m, unsigned d)
{
    y -= m <= 2;
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (int64_t)doe - 719468;
}

uint32_t ms_unix_now(void)
{
    hb_rtc_time_t t;
    memset(&t, 0, sizeof t);
    hb_rtc_read(&t);
    if (t.year < 2000 || t.month < 1 || t.month > 12 || t.day_of_month < 1) return 1735689600u;   /* 2025-01-01 */
    return (uint32_t)(days_from_civil(t.year, t.month, t.day_of_month) * 86400 +
                      t.hours * 3600 + t.minutes * 60 + t.seconds);
}

static uint64_t g_rng;

void ms_random(void *out, uint32_t n)
{
    if (!g_rng) g_rng = ((uint64_t)ms_unix_now() << 32) ^ nano_us64() ^ (uintptr_t)out ^ 0x9E3779B97F4A7C15ull;
    uint8_t *o = out;
    while (n) {
        /* xorshift64*, re-stirred with the microsecond clock */
        g_rng ^= nano_us64();
        g_rng ^= g_rng >> 12;
        g_rng ^= g_rng << 25;
        g_rng ^= g_rng >> 27;
        uint64_t v = g_rng * 0x2545F4914F6CDD1Dull;
        for (int i = 0; i < 8 && n; i++, n--) *o++ = (uint8_t)(v >> (i * 8));
    }
}

void ms_log(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    nano_vlog(fmt, ap);
    va_end(ap);
}

void ms_yield(void) { nano_yield(); }
