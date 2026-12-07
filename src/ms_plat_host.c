/* ms_plat_host.c — POSIX platform for host tests: volume paths live under
   $MS_ROOT (a copy of the iPod's disk). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <dirent.h>
#include <errno.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "ms_plat.h"

static char g_root[512];
static FILE *g_w;

void ms_host_set_root(const char *root) { snprintf(g_root, sizeof g_root, "%s", root); }

static const char *P(const char *path)
{
    static char buf[4][1200];
    static int k;
    k = (k + 1) & 3;
    snprintf(buf[k], sizeof buf[k], "%s%s", g_root, path);
    return buf[k];
}

struct ms_reader { FILE *f; };
ms_reader_t *ms_ropen(const char *path)
{
    FILE *f = fopen(P(path), "rb");
    if (!f) return NULL;
    ms_reader_t *r = malloc(sizeof *r);
    r->f = f;
    return r;
}
int32_t ms_rread(ms_reader_t *r, void *buf, uint32_t n)
{
    size_t k = fread(buf, 1, n, r->f);
    if (!k && ferror(r->f)) return -1;
    return (int32_t)k;
}
void ms_rclose(ms_reader_t *r) { if (r) { fclose(r->f); free(r); } }

/* test hooks: MS_TRACE_WRITES prints every file written; MS_FAIL_FILE=N makes
   the N-th file written fail half way (a torn write) */
static int g_wn, g_wfail;
bool ms_wopen(const char *path)
{
    if (g_w) return false;
    g_wn++;
    g_wfail = getenv("MS_FAIL_FILE") && atoi(getenv("MS_FAIL_FILE")) == g_wn;
    if (getenv("MS_TRACE_WRITES") || g_wfail) fprintf(stderr, "W%d %s%s\n", g_wn, path, g_wfail ? "  <- fails" : "");
    g_w = fopen(P(path), "wb");
    return g_w != NULL;
}
bool ms_wwrite(const void *d, uint32_t n)
{
    if (!g_w) return false;
    if (g_wfail) { fwrite(d, 1, n / 2, g_w); return false; }
    return fwrite(d, 1, n, g_w) == n;
}
bool ms_wclose(void) { if (!g_w) return false; bool ok = fclose(g_w) == 0; g_w = NULL; return ok; }

uint8_t *ms_read_all(const char *path, uint32_t *len)
{
    FILE *f = fopen(P(path), "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *b = malloc((size_t)n + 1);
    *len = (uint32_t)fread(b, 1, (size_t)n, f);
    b[*len] = 0;
    fclose(f);
    return b;
}
bool ms_write_all(const char *path, const void *data, uint32_t len)
{
    if (!ms_wopen(path)) return false;
    bool ok = ms_wwrite(data, len);
    return ms_wclose() && ok;
}

bool ms_exists(const char *path) { struct stat st; return stat(P(path), &st) == 0; }
bool ms_isdir(const char *path) { struct stat st; return stat(P(path), &st) == 0 && S_ISDIR(st.st_mode); }
int64_t ms_fsize(const char *path) { struct stat st; if (stat(P(path), &st) || S_ISDIR(st.st_mode)) return -1; return st.st_size; }
bool ms_mkdir(const char *path)
{
    char t[1200];
    snprintf(t, sizeof t, "%s", P(path));
    for (char *p = t + strlen(g_root) + 1; *p; p++) if (*p == '/') { *p = 0; mkdir(t, 0755); *p = '/'; }
    mkdir(t, 0755);
    return ms_isdir(path);
}
bool ms_remove(const char *path) { unlink(P(path)); return !ms_exists(path); }

struct ms_dir { DIR *d; char path[1200]; };
ms_dir_t *ms_dopen(const char *path)
{
    DIR *d = opendir(P(path));
    if (!d) return NULL;
    ms_dir_t *r = malloc(sizeof *r);
    r->d = d;
    snprintf(r->path, sizeof r->path, "%s", P(path));
    return r;
}
bool ms_dnext(ms_dir_t *d, char *name, int cap, bool *is_dir)
{
    struct dirent *e;
    while ((e = readdir(d->d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        snprintf(name, (size_t)cap, "%s", e->d_name);
        char full[1600];
        snprintf(full, sizeof full, "%s/%s", d->path, e->d_name);
        struct stat st;
        *is_dir = stat(full, &st) == 0 && S_ISDIR(st.st_mode);
        return true;
    }
    return false;
}
void ms_dclose(ms_dir_t *d) { if (d) { closedir(d->d); free(d); } }

uint32_t ms_unix_now(void) { return (uint32_t)time(NULL); }
void ms_random(void *out, uint32_t n) { arc4random_buf(out, n); }
/* the capped test build (test/alloc_cap.c) reports the bytes live */
__attribute__((weak)) size_t cap_live(void) { return 0; }
void ms_log(const char *fmt, ...)
{
    if (!getenv("MS_VERBOSE")) return;
    if (cap_live()) fprintf(stderr, "[%6zu KB] ", cap_live() >> 10);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}
void ms_yield(void) {}
