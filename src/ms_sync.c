/*
 * ms_sync.c — scan /Music, plan, and apply (see ms_sync.h). The write path
 * follows tools/ipod_import.py's apply(): verify the existing signatures with
 * the device GUID, back up, copy, edit a copy of the databases, re-sign,
 * self-check, and only then write the library back.
 */
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stdarg.h>
#include "ms_sync.h"
#include "ms_plat.h"
#include "ms_util.h"
#include "ms_lib.h"
#include "ms_cdb.h"
#include "ms_sig.h"
#include "ms_collate.h"

#define LIB_DIR  "/iPod_Control/iTunes/iTunes Library.itlp"
#define CDB_PATH "/iPod_Control/iTunes/iTunesCDB"
#define CBK_PATH LIB_DIR "/Locations.itdb.cbk"
#define MUSIC_STORE "/iPod_Control/Music"
#define MAX_DEPTH 8
#define MAX_FILES 4000

static const ms_cfg_t *g_cfg;
static ms_buf_t g_log;

static void logf_(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void logf_(const char *fmt, ...)
{
    char t[600];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(t, sizeof t, fmt, ap);
    va_end(ap);
    ms_log("sync: %s", t);
    ms_buf_puts(&g_log, t);
    ms_buf_puts(&g_log, "\n");
}

static void progress(const char *stage, int done, int total)
{
    if (g_cfg && g_cfg->progress) g_cfg->progress(stage, done, total);
}

static bool cancelled(void) { return g_cfg && g_cfg->cancelled && g_cfg->cancelled(); }

/* ================================================================ plan entries */
static ms_entry_t *entry_add(ms_plan_t *p)
{
    if (p->n == p->cap) {
        int nc = p->cap ? p->cap * 2 : 64;
        ms_entry_t *a = realloc(p->e, sizeof *a * (size_t)nc);
        if (!a) return NULL;
        p->e = a;
        p->cap = nc;
    }
    ms_entry_t *e = &p->e[p->n++];
    memset(e, 0, sizeof *e);
    return e;
}

static void entry_free(ms_entry_t *e)
{
    free(e->rel); free(e->title); free(e->artist); free(e->note); free(e->loc);
    free(e->src); free(e->ncm_id);
    if (e->song) { ms_song_free(e->song); free(e->song); e->song = NULL; }
    memset(e, 0, sizeof *e);
}

void ms_plan_free(ms_plan_t *p)
{
    for (int i = 0; i < p->n; i++) entry_free(&p->e[i]);
    free(p->e);
    memset(p, 0, sizeof *p);
}

static void recount(ms_plan_t *p)
{
    memset(p->count, 0, sizeof p->count);
    p->ncm_pending = 0;
    for (int i = 0; i < p->n; i++) {
        p->count[p->e[i].st]++;
        if (p->e[i].ncm_id && p->e[i].st == MS_E_ADD) p->ncm_pending++;
    }
}

bool ms_plan_has_work(const ms_plan_t *p)
{
    return p->count[MS_E_ADD] || p->count[MS_E_UPDATE] || p->count[MS_E_DELETE];
}

static void set_note(ms_entry_t *e, const char *s) { free(e->note); e->note = ms_strdup(s); }

/* ================================================================ scanning */
typedef struct { char *rel; uint32_t size; int cls; } file_t;
typedef struct { file_t *v; int n, cap; } files_t;

static bool skip_name(const char *name)
{
    return name[0] == '.' || !strcmp(name, "Thumbs.db") || !strcmp(name, "desktop.ini");
}

static void scan_dir(files_t *fs, const char *rel, int depth)
{
    char dir[600];
    snprintf(dir, sizeof dir, rel[0] ? MS_MUSIC_DIR "/%s" : MS_MUSIC_DIR, rel);
    ms_dir_t *d = ms_dopen(dir);
    if (!d) return;
    /* collect names first: no other file handles while the iterator is open */
    char name[300];
    bool isdir;
    char **subs = NULL;
    int nsub = 0, csub = 0;
    while (ms_dnext(d, name, sizeof name, &isdir)) {
        const char *base = strrchr(name, '/');
        base = base ? base + 1 : name;
        if (skip_name(base)) continue;
        char child[600];
        if (rel[0]) snprintf(child, sizeof child, "%s/%s", rel, base);
        else snprintf(child, sizeof child, "%s", base);
        if (isdir) {
            if (!rel[0] && ms_str_ieq(base, "MISC")) continue;
            if (depth + 1 >= MAX_DEPTH) continue;
            if (nsub == csub) { csub = csub ? csub * 2 : 8; char **a = realloc(subs, sizeof(char *) * (size_t)csub); if (!a) break; subs = a; }
            subs[nsub++] = ms_strdup(child);
            continue;
        }
        if (!rel[0] && ms_str_ieq(base, "NOT_SYNCED.txt")) continue;
        int cls = ms_song_ext_class(base);
        if (cls < 0) continue;
        if (fs->n >= MAX_FILES) continue;
        if (fs->n == fs->cap) { fs->cap = fs->cap ? fs->cap * 2 : 64; file_t *a = realloc(fs->v, sizeof(file_t) * (size_t)fs->cap); if (!a) break; fs->v = a; }
        fs->v[fs->n].rel = ms_strdup(child);
        fs->v[fs->n].cls = cls;
        fs->v[fs->n].size = 0;
        fs->n++;
    }
    ms_dclose(d);
    for (int i = 0; i < nsub; i++) {
        if (subs[i]) scan_dir(fs, subs[i], depth + 1);
        free(subs[i]);
    }
    free(subs);
}

static int cmp_file(const void *a, const void *b)
{
    return ms_collate(((const file_t *)a)->rel, ((const file_t *)b)->rel);
}

/* ================================================================ state file */
typedef struct { char *rel, *loc; int64_t pid; uint32_t size; bool found, valid; } sent_t;
typedef struct { sent_t *v; int n, cap; } state_t;

/* A state file is used only when complete (ends with "#end"). Both files are
   read and merged: an entry counts only while the library still has its pid at
   its location, so stale entries are harmless. */
static void state_load_file(state_t *s, const char *path)
{
    uint32_t len;
    char *t = (char *)ms_read_all(path, &len);
    if (!t) return;
    if (len < 5 || (memcmp(t + len - 5, "#end\n", 5) && (len < 6 || memcmp(t + len - 6, "#end\r\n", 6)))) {
        ms_log("state: %s incomplete, ignored", path);
        free(t);
        return;
    }
    char *save = NULL;
    for (char *line = strtok_r(t, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        size_t ll = strlen(line);
        if (ll && line[ll - 1] == '\r') line[--ll] = 0;
        if (!ll || line[0] == '#') continue;
        char *f[4] = { 0 };
        int nf = 0;
        char *p = line;
        while (nf < 4) {
            f[nf++] = p;
            if (nf == 4) break;
            char *tab = strchr(p, '\t');
            if (!tab) break;
            *tab = 0;
            p = tab + 1;
        }
        if (nf < 4) continue;
        uint64_t pid;
        if (!ms_parse_hex64(f[0], &pid) || !pid) continue;
        bool dup = false;
        for (int i = 0; i < s->n && !dup; i++) dup = s->v[i].pid == (int64_t)pid;
        if (dup) continue;
        if (s->n == s->cap) { s->cap = s->cap ? s->cap * 2 : 64; sent_t *a = realloc(s->v, sizeof(sent_t) * (size_t)s->cap); if (!a) break; s->v = a; }
        sent_t *e = &s->v[s->n++];
        memset(e, 0, sizeof *e);
        e->pid = (int64_t)pid;
        e->size = (uint32_t)strtoul(f[1], NULL, 10);
        e->loc = ms_strdup(f[2]);
        e->rel = ms_strdup(f[3]);
    }
    free(t);
}

static void state_load(state_t *s)
{
    state_load_file(s, MS_STATE_FILE);
    state_load_file(s, MS_STATE_NEW);
}

static void state_free(state_t *s)
{
    for (int i = 0; i < s->n; i++) { free(s->v[i].rel); free(s->v[i].loc); }
    free(s->v);
    memset(s, 0, sizeof *s);
}

static sent_t *state_find(state_t *s, const char *rel)
{
    sent_t *any = NULL;
    for (int i = 0; i < s->n; i++)
        if (s->v[i].rel && ms_str_ieq(s->v[i].rel, rel)) {     /* FAT names: case-insensitive */
            if (s->v[i].valid) return &s->v[i];
            if (!any) any = &s->v[i];
        }
    return any;
}

/* every entry with a library pid; all_pids also keeps the ones about to be
   deleted (for the copy written before the library) */
static bool state_save(const ms_plan_t *p, const char *path, bool all_pids)
{
    ms_buf_t b = { 0 };
    ms_buf_puts(&b, "# Music Sync: songs this app added to the iPod library (pid, size, location, file in /Music).\n"
                    "# Do not edit. Deleting this file makes the app forget them (they then stay in the library).\n");
    for (int i = 0; i < p->n; i++) {
        const ms_entry_t *e = &p->e[i];
        if (!e->pid || !e->loc || e->ncm_id) continue;    /* NetEase songs: MS_NCM_IMPORTED */
        if (e->st != MS_E_SYNCED && !all_pids) continue;
        char hx[17];
        ms_hex64((uint64_t)e->pid, hx);
        ms_buf_printf(&b, "%s\t%u\t%s\t%s\n", hx, (unsigned)e->size, e->loc, e->rel);
    }
    ms_buf_puts(&b, "#end\n");
    bool ok = !b.oom && ms_write_all(path, b.p, b.len);
    ms_buf_free(&b);
    return ok;
}

static bool write_not_synced(const ms_plan_t *p)
{
    ms_buf_t b = { 0 };
    int n = 0;
    ms_buf_put(&b, "\xEF\xBB\xBF", 3);
    ms_buf_puts(&b, "以下文件没有同步到 iPod 资料库（格式不受支持或无法读取）：\r\n\r\n");
    for (int i = 0; i < p->n; i++) {
        const ms_entry_t *e = &p->e[i];
        if (e->st != MS_E_BAD && e->st != MS_E_FAILED) continue;
        ms_buf_printf(&b, "%s\t%s\r\n", e->rel, e->note ? e->note : "");
        n++;
    }
    bool ok;
    if (!n) ok = !ms_exists(MS_NOT_SYNCED) || ms_remove(MS_NOT_SYNCED);
    else ok = !b.oom && (ms_remove(MS_NOT_SYNCED), ms_write_all(MS_NOT_SYNCED, b.p, b.len));
    ms_buf_free(&b);
    return ok;
}

/* ================================================================ library loading */
/* a whole file into a chunked buffer, front to back */
static bool read_cbuf(const char *path, ms_cbuf_t *out)
{
    int64_t sz = ms_fsize(path);
    if (sz < 0) return false;
    ms_reader_t *r = ms_ropen(path);
    if (!r) return false;
    uint8_t *buf = malloc(MS_SEG);
    bool ok = buf != NULL;
    while (ok) {
        int32_t k = ms_rread(r, buf, MS_SEG);
        if (k < 0) ok = false;
        if (k <= 0) break;
        ok = ms_cbuf_put(out, buf, (uint32_t)k);
    }
    free(buf);
    ms_rclose(r);
    if (ok && out->len != (uint64_t)sz) ok = false;
    if (!ok) ms_cbuf_free(out);
    return ok;
}

static bool read_db(const char *name, ms_cbuf_t *out, char *err, int cap)
{
    char path[200];
    snprintf(path, sizeof path, LIB_DIR "/%s", name);
    if (ms_fsize(path) < 0) { snprintf(err, cap, "找不到 %s", name); return false; }
    if (!read_cbuf(path, out)) { snprintf(err, cap, "读取 %s 失败（内存不足？）", name); return false; }
    return true;
}

static ms_lib_t *open_library(bool readonly, char *err, int cap)
{
    ms_cbuf_t db[MS_DB_COUNT];
    memset(db, 0, sizeof db);
    int n = readonly ? 2 : MS_DB_COUNT;
    for (int i = 0; i < n; i++) {
        if (!read_db(ms_db_files[i], &db[i], err, cap)) {
            for (int k = 0; k < i; k++) ms_cbuf_free(&db[k]);
            return NULL;
        }
    }
    return ms_lib_open(db, readonly, err, cap);
}

/* ================================================================ plan */
typedef struct { int64_t *v; int n; } pidlist_t;
static bool in_pids(int64_t pid, void *ud)
{
    pidlist_t *l = ud;
    for (int i = 0; i < l->n; i++) if (l->v[i] == pid) return true;
    return false;
}

static bool same_loc(const char *a, const char *b) { return a && b && ms_str_ieq(a, b); }

/* ================================================================ NetEase downloads */
static bool ncm_id_ok(const char *s)
{
    size_t n = strlen(s);
    if (!n || n > 20) return false;
    for (size_t i = 0; i < n; i++) if (s[i] < '0' || s[i] > '9') return false;
    return true;
}

/* the line of MS_NCM_IMPORTED for this id, or NULL */
static const char *ncm_imported_line(const char *list, const char *id)
{
    size_t n = strlen(id);
    for (const char *l = list; l && *l; ) {
        if (!strncmp(l, id, n) && (l[n] == ' ' || l[n] == '\t')) return l;
        l = strchr(l, '\n');
        if (l) l++;
    }
    return NULL;
}

/* the queue shows "网易云下载/<title> - <artist>.mp3" ('/' in names would
   look like folders) */
static char *ncm_display(const char *title, const char *artist, const char *ext)
{
    ms_buf_t b = { 0 };
    ms_buf_puts(&b, MS_NCM_PREFIX);
    char t[600];
    snprintf(t, sizeof t, "%s%s%s.%s", title ? title : "?", artist && *artist ? " - " : "", artist ? artist : "", ext);
    for (const char *c = t; *c; c++) {
        if (*c == '/') ms_buf_puts(&b, "\xEF\xBC\x8F");     /* U+FF0F fullwidth solidus */
        else ms_buf_put(&b, c, 1);
    }
    ms_buf_put(&b, "", 1);
    if (b.oom) { ms_buf_free(&b); return NULL; }
    return (char *)b.p;
}

/* <id>.txt: title, artist, album, duration (ms), one per line */
static void ncm_meta(const char *id, char *f[4])
{
    char path[96];
    snprintf(path, sizeof path, MS_NCM_CACHE "/%s.txt", id);
    uint32_t len;
    char *t = (char *)ms_read_all(path, &len);
    for (int i = 0; i < 4; i++) f[i] = NULL;
    if (!t) return;
    char *p = t;
    for (int i = 0; i < 4 && p; i++) {
        char *nl = strchr(p, '\n');
        size_t n = nl ? (size_t)(nl - p) : strlen(p);
        f[i] = ms_trim_dup(p, n);
        p = nl ? nl + 1 : NULL;
    }
    free(t);
}

static void plan_netease(ms_plan_t *p, ms_lib_t *lib, pidlist_t *del, bool *aborted)
{
    uint32_t len;
    char *idx = (char *)ms_read_all(MS_NCM_INDEX, &len);
    if (!idx) return;
    char *done = (char *)ms_read_all(MS_NCM_IMPORTED, &len);
    int total = 0, k = 0;
    for (const char *c = idx; *c; c++) total += *c == '\n';
    char *save = NULL;
    for (char *line = strtok_r(idx, "\n", &save); line && !*aborted; line = strtok_r(NULL, "\n", &save)) {
        char id[24], ext[8];
        unsigned rank = 0, kept = 0;
        unsigned long size = 0, stamp = 0;
        k++;
        if (sscanf(line, "%23s %u %7s %lu %lu %u", id, &rank, ext, &size, &stamp, &kept) < 6 || !kept || !ncm_id_ok(id))
            continue;
        bool alnum = ext[0] != 0;
        for (const char *c = ext; *c; c++) alnum = alnum && ((*c >= 'a' && *c <= 'z') || (*c >= '0' && *c <= '9'));
        if (!alnum) continue;
        char src[96];
        snprintf(src, sizeof src, MS_NCM_CACHE "/%s.%s", id, ext);
        int64_t sz = ms_fsize(src);
        if (sz <= 0) continue;

        char *meta[4];
        ncm_meta(id, meta);
        ms_entry_t *e = entry_add(p);
        if (!e) { for (int i = 0; i < 4; i++) free(meta[i]); break; }
        e->src = ms_strdup(src);
        e->ncm_id = ms_strdup(id);
        e->size = (uint32_t)sz;
        e->rel = ncm_display(meta[0] ? meta[0] : id, meta[1], ext);
        const char *rec = ncm_imported_line(done, id);
        if (rec) {
            /* added earlier (by this app or ipod_import.py): shown, never touched */
            e->st = MS_E_SYNCED;
            e->ncm_recorded = true;
            e->title = meta[0]; meta[0] = NULL;
            e->artist = meta[1]; meta[1] = NULL;
            for (int i = 0; i < 4; i++) free(meta[i]);
            continue;
        }
        progress("读取网易云下载", k, total);
        if (cancelled()) {
            e->st = MS_E_FAILED;
            e->note = ms_strdup("已取消");
            *aborted = true;
            for (int i = 0; i < 4; i++) free(meta[i]);
            break;
        }
        char why[160];
        ms_song_t *song = calloc(1, sizeof *song);
        if (!song) { e->st = MS_E_FAILED; e->note = ms_strdup("内存不足"); for (int i = 0; i < 4; i++) free(meta[i]); continue; }
        if (!ms_song_read(src, song, why, sizeof why)) {
            free(song);
            e->st = MS_E_BAD;
            e->note = ms_strdup(!strcmp(ext, "flac") ? "FLAC 无法在 iPod 上转换：请在 Mac 上用 NanoNCM 的 ipod_import.py 导入"
                                                     : why);
            e->title = meta[0]; meta[0] = NULL;
            e->artist = meta[1]; meta[1] = NULL;
            for (int i = 0; i < 4; i++) free(meta[i]);
            continue;
        }
        /* the app's own record of the song beats the tags */
        if (meta[0]) { free(song->title); song->title = meta[0]; meta[0] = NULL; song->title_from_name = false; }
        if (meta[1]) { free(song->artist); song->artist = meta[1]; meta[1] = NULL; }
        if (meta[2]) { free(song->album); song->album = meta[2]; meta[2] = NULL; }
        for (int i = 0; i < 4; i++) free(meta[i]);
        e->song = song;
        e->title = ms_strdup(song->title);
        e->artist = ms_strdup(song->artist);
        if (ms_lib_find_skip(lib, song->title, song->artist, in_pids, del)) {
            ms_song_free(song); free(song); e->song = NULL;
            e->st = MS_E_DUP;
            e->note = ms_strdup("资料库中已有同名歌曲");
            continue;
        }
        const ms_entry_t *twin = NULL;
        for (int j = 0; j < p->n - 1 && !twin; j++) {
            const ms_entry_t *o = &p->e[j];
            if ((o->st == MS_E_ADD || o->st == MS_E_UPDATE) && o->song &&
                !strcmp(o->song->title ? o->song->title : "", song->title ? song->title : "") &&
                !strcmp(o->song->artist ? o->song->artist : "", song->artist ? song->artist : "")) twin = o;
        }
        if (twin) {
            char t[400];
            snprintf(t, sizeof t, "与 %s 重复", twin->rel);
            ms_song_free(song); free(song); e->song = NULL;
            e->st = MS_E_DUP;
            e->note = ms_strdup(t);
            continue;
        }
        e->st = MS_E_ADD;
    }
    free(idx);
    free(done);
}

/* after the library is written: add this round's NetEase songs to MS_NCM_IMPORTED */
static void ncm_record(ms_plan_t *p)
{
    ms_buf_t b = { 0 };
    int n = 0;
    for (int i = 0; i < p->n; i++) {
        ms_entry_t *e = &p->e[i];
        if (!e->ncm_id || e->ncm_recorded || e->st != MS_E_SYNCED || !e->pid || !e->loc) continue;
        char hx[17];
        ms_hex64((uint64_t)e->pid, hx);
        ms_buf_printf(&b, "%s %s %s\n", e->ncm_id, hx, e->loc);
        e->ncm_recorded = true;
        n++;
    }
    if (!n) { ms_buf_free(&b); return; }
    uint32_t len = 0;
    uint8_t *old = ms_read_all(MS_NCM_IMPORTED, &len);
    ms_buf_t all = { 0 };
    if (old && len) {
        ms_buf_put(&all, old, len);
        if (old[len - 1] != '\n') ms_buf_puts(&all, "\n");
    }
    ms_buf_put(&all, b.p, b.len);
    if (all.oom || !ms_write_all(MS_NCM_IMPORTED, all.p, all.len))
        logf_("警告：无法写入 %s（这些网易云下载下次可能显示为“已有”）", MS_NCM_IMPORTED);
    else
        logf_("已记录 %d 首网易云下载到 %s", n, MS_NCM_IMPORTED);
    free(old);
    ms_buf_free(&all);
    ms_buf_free(&b);
}

bool ms_plan(ms_plan_t *p, const ms_cfg_t *cfg)
{
    g_cfg = cfg;
    memset(p, 0, sizeof *p);
    if (!ms_isdir(MS_MUSIC_DIR) && !ms_mkdir(MS_MUSIC_DIR)) { snprintf(p->msg, sizeof p->msg, "无法创建 /Music 文件夹"); return false; }
    ms_mkdir(MS_MISC_DIR);
    progress("扫描 /Music", 0, 0);
    files_t fs = { 0 };
    scan_dir(&fs, "", 0);
    for (int i = 0; i < fs.n; i++) {
        char path[600];
        snprintf(path, sizeof path, MS_MUSIC_DIR "/%s", fs.v[i].rel);
        int64_t sz = ms_fsize(path);
        fs.v[i].size = sz > 0 ? (uint32_t)sz : 0;
    }
    if (fs.n > 1) qsort(fs.v, (size_t)fs.n, sizeof(file_t), cmp_file);

    progress("读取资料库", 0, 0);
    char err[160] = "";
    ms_lib_t *lib = open_library(true, err, sizeof err);
    if (!lib) {
        snprintf(p->msg, sizeof p->msg, "读取资料库失败：%s", err);
        for (int i = 0; i < fs.n; i++) free(fs.v[i].rel);
        free(fs.v);
        return false;
    }
    p->lib_tracks = (int)ms_lib_track_count(lib);

    bool aborted = false;
    state_t state = { 0 };
    state_load(&state);
    for (int i = 0; i < state.n; i++) {
        char *loc = ms_lib_location(lib, state.v[i].pid);
        state.v[i].valid = same_loc(loc, state.v[i].loc);
        free(loc);
    }
    /* pids that will be removed: state entries whose file is gone or changed */
    pidlist_t del = { calloc((size_t)state.n + 1, sizeof(int64_t)), 0 };
    for (int i = 0; i < state.n; i++) {
        sent_t *s = &state.v[i];
        if (!s->valid) continue;
        bool keep = false;
        for (int k = 0; k < fs.n; k++) if (ms_str_ieq(fs.v[k].rel, s->rel)) { keep = fs.v[k].size == s->size; break; }
        if (!keep && del.v) del.v[del.n++] = s->pid;
    }

    for (int i = 0; i < fs.n; i++) {
        file_t *f = &fs.v[i];
        ms_entry_t *e = entry_add(p);
        if (!e) break;
        e->rel = f->rel;
        f->rel = NULL;
        e->size = f->size;
        sent_t *s = state_find(&state, e->rel);
        if (s) s->found = true;
        if (s && s->valid && s->size == f->size) {
            e->st = MS_E_SYNCED;
            e->pid = s->pid;
            e->loc = ms_strdup(s->loc);
            ms_lib_track_info(lib, s->pid, &e->title, &e->artist);
            continue;
        }
        char why[160];
        char path[600];
        snprintf(path, sizeof path, MS_MUSIC_DIR "/%s", e->rel);
        progress("读取标签", i + 1, fs.n);
        if (cancelled()) { e->st = MS_E_FAILED; e->note = ms_strdup("已取消"); aborted = true; break; }
        ms_song_t *song = calloc(1, sizeof *song);
        if (!song) { e->st = MS_E_FAILED; e->note = ms_strdup("内存不足"); continue; }
        if (!ms_song_read(path, song, why, sizeof why)) {
            free(song);
            e->st = MS_E_BAD;
            e->note = ms_strdup(why);
            if (s && s->valid) {
                /* the synced version was replaced by an unreadable file: still remove the old song */
                ms_entry_t *d = entry_add(p);
                if (d) {
                    e = &p->e[p->n - 2];
                    d->rel = ms_strdup(e->rel);
                    d->st = MS_E_DELETE;
                    d->pid = s->pid;
                    d->loc = ms_strdup(s->loc);
                    d->size = s->size;
                    ms_lib_track_info(lib, s->pid, &d->title, &d->artist);
                }
            }
            continue;
        }
        e->song = song;
        e->title = ms_strdup(song->title);
        e->artist = ms_strdup(song->artist);
        if (s && s->valid) {
            e->st = MS_E_UPDATE;
            e->pid = s->pid;
            e->loc = ms_strdup(s->loc);
            continue;
        }
        /* duplicates: the library (minus songs about to be removed), then earlier files of this plan */
        if (ms_lib_find_skip(lib, song->title, song->artist, in_pids, &del)) {
            ms_song_free(song); free(song); e->song = NULL;
            e->st = MS_E_DUP;
            e->note = ms_strdup("资料库中已有同名歌曲");
            continue;
        }
        const ms_entry_t *twin = NULL;
        for (int k = 0; k < p->n - 1 && !twin; k++) {
            const ms_entry_t *o = &p->e[k];
            if ((o->st == MS_E_ADD || o->st == MS_E_UPDATE) && o->song &&
                !strcmp(o->song->title ? o->song->title : "", song->title ? song->title : "") &&
                !strcmp(o->song->artist ? o->song->artist : "", song->artist ? song->artist : "")) twin = o;
        }
        if (twin) {
            char t[400];
            snprintf(t, sizeof t, "与 %s 重复", twin->rel);
            ms_song_free(song); free(song); e->song = NULL;
            e->st = MS_E_DUP;
            e->note = ms_strdup(t);
            continue;
        }
        e->st = MS_E_ADD;
    }
    if (!aborted) plan_netease(p, lib, &del, &aborted);
    /* songs whose file was removed from /Music */
    for (int i = 0; i < state.n; i++) {
        sent_t *s = &state.v[i];
        if (s->found || !s->valid) continue;
        ms_entry_t *e = entry_add(p);
        if (!e) break;
        e->rel = s->rel;
        s->rel = NULL;
        e->st = MS_E_DELETE;
        e->pid = s->pid;
        e->loc = ms_strdup(s->loc);
        e->size = s->size;
        ms_lib_track_info(lib, s->pid, &e->title, &e->artist);
    }
    /* names the firmware's directory listing gave with bytes missing (seen
       with some long names): the file still opens by that name, the user is
       told and the screen shows '?' for the missing part */
    for (int i = 0; i < p->n; i++) {
        ms_entry_t *e = &p->e[i];
        if (e->rel && !e->note && !ms_utf8_valid((const uint8_t *)e->rel, strlen(e->rel)))
            set_note(e, "文件名没有读全（iPod 固件读长文件名的问题），建议在电脑上改短文件名");
    }
    free(del.v);
    state_free(&state);
    ms_lib_close(lib);
    for (int i = 0; i < fs.n; i++) free(fs.v[i].rel);
    if (aborted) {
        free(fs.v);
        snprintf(p->msg, sizeof p->msg, "已取消");
        return false;
    }
    free(fs.v);
    recount(p);
    snprintf(p->msg, sizeof p->msg, "资料库 %d 首", p->lib_tracks);
    progress("完成", 1, 1);
    return true;
}

/* ================================================================ apply helpers */
typedef struct { char **v; int n, cap; } strs_t;
static void strs_add(strs_t *s, const char *v)
{
    if (s->n == s->cap) { s->cap = s->cap ? s->cap * 2 : 64; char **a = realloc(s->v, sizeof(char *) * (size_t)s->cap); if (!a) return; s->v = a; }
    s->v[s->n] = ms_strdup(v);
    if (s->v[s->n]) s->n++;
}
static bool strs_has_i(const strs_t *s, const char *v)
{
    for (int i = 0; i < s->n; i++) if (ms_str_ieq(s->v[i], v)) return true;
    return false;
}
static void strs_free(strs_t *s) { for (int i = 0; i < s->n; i++) free(s->v[i]); free(s->v); memset(s, 0, sizeof *s); }
static void add_loc_cb(const char *loc, void *ud) { strs_add(ud, loc); }

static void music_folders(strs_t *out)
{
    ms_dir_t *d = ms_dopen(MUSIC_STORE);
    char name[64];
    bool isdir;
    if (d) {
        while (ms_dnext(d, name, sizeof name, &isdir)) {
            const char *b = strrchr(name, '/');
            b = b ? b + 1 : name;
            if (isdir && strlen(b) == 3 && b[0] == 'F' && b[1] >= '0' && b[1] <= '9' && b[2] >= '0' && b[2] <= '9') strs_add(out, b);
        }
        ms_dclose(d);
    }
    if (!out->n) {
        for (int i = 0; i < 20; i++) { char f[4]; snprintf(f, sizeof f, "F%02d", i); strs_add(out, f); }
    }
}

static bool new_location(strs_t *taken, const strs_t *folders, const char *ext, char out[40])
{
    for (int tries = 0; tries < 1000; tries++) {
        uint8_t r[5];
        ms_random(r, sizeof r);
        char name[5];
        for (int i = 0; i < 4; i++) name[i] = (char)('A' + r[i] % 26);
        name[4] = 0;
        snprintf(out, 40, "%s/%s%s", folders->v[r[4] % folders->n], name, ext);
        char full[120];
        snprintf(full, sizeof full, MUSIC_STORE "/%s", out);
        if (strs_has_i(taken, out) || ms_exists(full)) continue;
        strs_add(taken, out);
        return true;
    }
    return false;
}

#define COPY_BUF (128u * 1024u)

static bool copy_file(const char *src, const char *dst, ms_entry_t *e, ms_mp3_scan_t *scan, int idx, int total)
{
    ms_reader_t *r = ms_ropen(src);
    if (!r) { set_note(e, "无法打开源文件"); return false; }
    uint8_t *buf = malloc(COPY_BUF);
    if (!buf) { ms_rclose(r); set_note(e, "内存不足"); return false; }
    char dir[120];
    snprintf(dir, sizeof dir, "%s", dst);
    char *sl = strrchr(dir, '/');
    if (sl) { *sl = 0; ms_mkdir(dir); }
    if (!ms_wopen(dst)) { free(buf); ms_rclose(r); set_note(e, "无法在 iPod_Control 中创建文件"); return false; }
    uint32_t total_bytes = 0, last = 0;
    bool ok = true;
    char stage[200];
    for (;;) {
        int32_t n = ms_rread(r, buf, COPY_BUF);
        if (n < 0) { ok = false; set_note(e, "读取源文件出错"); break; }
        if (n == 0) break;
        if (!ms_wwrite(buf, (uint32_t)n)) { ok = false; set_note(e, "写入失败（空间不足？）"); break; }
        if (scan) ms_mp3_scan_feed(scan, buf, (uint32_t)n);
        total_bytes += (uint32_t)n;
        if (total_bytes - last >= 1024u * 1024u) {
            last = total_bytes;
            snprintf(stage, sizeof stage, "复制 %d/%d  %u/%u MB", idx, total, (unsigned)(total_bytes >> 20), (unsigned)(e->size >> 20));
            progress(stage, idx - 1, total);
        }
    }
    if (!ms_wclose() && ok) { ok = false; set_note(e, "写入失败（空间不足？）"); }
    ms_rclose(r);
    free(buf);
    if (ok && total_bytes != e->size) { ok = false; set_note(e, "源文件大小在复制时变化"); }
    if (ok) {
        int64_t sz = ms_fsize(dst);
        if (sz != (int64_t)total_bytes) { ok = false; set_note(e, "复制后的文件大小不一致"); }
    }
    if (!ok) ms_remove(dst);
    return ok;
}

static bool write_file(const char *path, const uint8_t *d, uint32_t n)
{
    if (ms_write_all(path, d, n) && ms_fsize(path) == (int64_t)n) return true;
    logf_("写入失败: %s", path);
    return false;
}

static bool write_cbuf(const char *path, const ms_cbuf_t *b)
{
    bool ok = ms_wopen(path);
    for (uint32_t i = 0; ok && i < b->nseg; i++) {
        uint32_t off = i << MS_SEG_BITS, k = b->len - off < MS_SEG ? b->len - off : MS_SEG;
        ok = ms_wwrite(b->seg[i], k);
    }
    ok = ms_wclose() && ok;
    if (ok && ms_fsize(path) == (int64_t)b->len) return true;
    logf_("写入失败: %s", path);
    return false;
}

/* copy a file as it is, in 64 KB pieces */
static bool copy_plain(const char *src, const char *dst)
{
    int64_t sz = ms_fsize(src);
    if (sz < 0) return false;
    ms_reader_t *r = ms_ropen(src);
    uint8_t *buf = malloc(MS_SEG);
    bool ok = r && buf && ms_wopen(dst);
    bool open = ok;
    uint32_t total = 0;
    while (ok) {
        int32_t k = ms_rread(r, buf, MS_SEG);
        if (k < 0) ok = false;
        if (k <= 0) break;
        ok = ms_wwrite(buf, (uint32_t)k);
        total += (uint32_t)k;
    }
    if (open) ok = ms_wclose() && ok;
    ms_rclose(r);
    free(buf);
    ok = ok && total == (uint64_t)sz && ms_fsize(dst) == sz;
    if (!ok) logf_("复制失败: %s -> %s", src, dst);
    return ok;
}

static const char *const BACKUP_NAMES[6] = { "Library.itdb", "Locations.itdb", "Dynamic.itdb", "Extras.itdb", "Locations.itdb.cbk", "iTunesCDB" };

static void live_path(int i, char *dst, size_t cap)
{
    if (i < 5) snprintf(dst, cap, LIB_DIR "/%s", BACKUP_NAMES[i]);
    else snprintf(dst, cap, "%s", CDB_PATH);
}

/* before anything changes: the library files as they are, to /Music/MISC/Backup */
static bool make_backup(void)
{
    if (!ms_mkdir(MS_BACKUP_DIR)) return false;
    for (int i = 0; i < 6; i++) {
        char src[200], dst[160];
        live_path(i, src, sizeof src);
        snprintf(dst, sizeof dst, MS_BACKUP_DIR "/%s", BACKUP_NAMES[i]);
        if (!ms_exists(src)) { ms_remove(dst); continue; }
        if (!copy_plain(src, dst)) return false;
    }
    return true;
}

static bool restore_backup(void)
{
    bool ok = true;
    for (int i = 0; i < 6; i++) {
        char src[160], dst[200];
        snprintf(src, sizeof src, MS_BACKUP_DIR "/%s", BACKUP_NAMES[i]);
        live_path(i, dst, sizeof dst);
        if (!ms_exists(src)) continue;
        if (!copy_plain(src, dst)) ok = false;
    }
    return ok;
}

/* ================================================================ apply */
bool ms_apply(ms_plan_t *p, const ms_cfg_t *cfg)
{
    g_cfg = cfg;
    ms_buf_free(&g_log);
    logf_("Music Sync: 开始同步（待添加 %d，待更新 %d，待删除 %d）", p->count[MS_E_ADD], p->count[MS_E_UPDATE], p->count[MS_E_DELETE]);
    char err[200] = "";
    bool written = false, ok = false;
    uint8_t *cbk_old = NULL;
    ms_cbuf_t cdb_old = { 0 };
    bool have_cdb = false;
    uint32_t cbk_len = 0;
    ms_lib_t *lib = NULL;
    ms_cdb_t *cdb = NULL;
    strs_t copied = { 0 }, removed = { 0 }, taken = { 0 }, folders = { 0 };
    ms_cbuf_t cdb_new = { 0 };
    uint8_t *cbk_new = NULL;
    uint8_t guid[8];
    int added = 0, deleted = 0;
    uint8_t *later = NULL;     /* per entry: left for the next round */
    p->added = p->deleted = p->deferred = 0;

    /* ---- 1. GUID: the candidate that verifies the existing signatures */
    progress("校验资料库签名", 0, 0);
    {
        ms_cbuf_t loc = { 0 };
        if (!read_db("Locations.itdb", &loc, err, sizeof err)) goto fail;
        cbk_old = ms_read_all(CBK_PATH, &cbk_len);
        if (ms_exists(CDB_PATH)) {
            if (!read_cbuf(CDB_PATH, &cdb_old)) { snprintf(err, sizeof err, "读取 iTunesCDB 失败（内存不足？）"); ms_cbuf_free(&loc); goto fail; }
            have_cdb = true;
        }
        uint8_t cand[12][8];
        int nc = cfg->guid_candidates ? cfg->guid_candidates(cand, 12) : 0;
        int pick = -1;
        for (int i = 0; i < nc && pick < 0; i++) {
            if (cbk_old && ms_cbk_verify(&loc, cbk_old, cbk_len, cand[i])) pick = i;
            else if (!cbk_old && have_cdb && ms_cdb_verify(&cdb_old, cand[i])) pick = i;
        }
        ms_cbuf_free(&loc);
        if (pick < 0) {
            snprintf(err, sizeof err, (cbk_old || have_cdb) ? "无法确认本机 GUID（资料库签名校验不通过），为安全起见未做任何修改"
                                                           : "资料库没有签名文件，无法确认 GUID");
            goto fail;
        }
        memcpy(guid, cand[pick], 8);
        if (have_cdb && !ms_cdb_verify(&cdb_old, guid)) { snprintf(err, sizeof err, "iTunesCDB 签名不一致，为安全起见未做任何修改"); goto fail; }
        logf_("GUID 校验通过（候选 %d/%d）", pick + 1, nc);
    }

    /* ---- 2. back up, load */
    progress("备份资料库", 0, 0);
    if (!make_backup()) { snprintf(err, sizeof err, "备份失败（空间不足？）"); goto fail; }
    free(cbk_old);
    cbk_old = NULL;
    progress("读取资料库", 0, 0);
    lib = open_library(false, err, sizeof err);
    if (!lib) goto fail;
    if (have_cdb) {
        cdb = ms_cdb_parse(&cdb_old, err, sizeof err);   /* takes the contents */
        if (!cdb) goto fail;
    }
    int64_t before = ms_lib_track_count(lib);
    if (cdb && ms_cdb_track_count(cdb) != before)
        logf_("注意: iTunesCDB 有 %d 首，SQLite 有 %lld 首", ms_cdb_track_count(cdb), (long long)before);
    if (!ms_lib_begin(lib)) { snprintf(err, sizeof err, "%s", ms_lib_error(lib)); goto fail; }

    /* this round's songs: at most max_songs added or updated, the rest wait
       (their old versions stay, so they are planned again next time) */
    later = calloc((size_t)p->n + 1, 1);
    if (!later) { snprintf(err, sizeof err, "内存不足"); goto fail; }
    {
        int budget = cfg->max_songs > 0 ? cfg->max_songs : p->n;
        for (int i = 0; i < p->n; i++) {
            ms_entry_t *e = &p->e[i];
            if ((e->st != MS_E_ADD && e->st != MS_E_UPDATE) || !e->song) continue;
            if (budget > 0) budget--;
            else { later[i] = 1; p->deferred++; }
        }
        if (p->deferred) logf_("本轮同步 %d 首，其余 %d 首下一轮继续", p->count[MS_E_ADD] + p->count[MS_E_UPDATE] - p->deferred, p->deferred);
    }

    /* ---- 3. deletions (only songs this app added, still at the recorded location) */
    for (int i = 0; i < p->n; i++) {
        ms_entry_t *e = &p->e[i];
        if ((e->st != MS_E_DELETE && e->st != MS_E_UPDATE) || !e->pid || later[i]) continue;
        char *loc = ms_lib_location(lib, e->pid);
        bool match = same_loc(loc, e->loc);
        free(loc);
        if (!match) {
            logf_("跳过删除（资料库中的记录已变化）: %s", e->rel);
            e->pid = 0;
            if (e->st == MS_E_DELETE) set_note(e, "资料库中的记录已变化，未删除");
            continue;
        }
        if (!ms_lib_delete(lib, e->pid)) { snprintf(err, sizeof err, "删除失败: %s", ms_lib_error(lib)); goto fail; }
        if (cdb && !ms_cdb_delete_track(cdb, e->pid)) { snprintf(err, sizeof err, "iTunesCDB 删除失败"); goto fail; }
        strs_add(&removed, e->loc);
        deleted++;
        logf_("删除: %s (%s)", e->rel, e->loc);
        e->pid = 0;
    }

    /* ---- 4. additions */
    ms_lib_each_location(lib, add_loc_cb, &taken);
    music_folders(&folders);
    int total = p->count[MS_E_ADD] + p->count[MS_E_UPDATE] - p->deferred, idx = 0;
    for (int i = 0; i < p->n; i++) {
        ms_entry_t *e = &p->e[i];
        if ((e->st != MS_E_ADD && e->st != MS_E_UPDATE) || !e->song || later[i]) continue;
        idx++;
        if (cancelled()) { logf_("已取消，剩余歌曲未添加"); break; }
        ms_song_t *s = e->song;
        char loc[40], src[600], dst[120], stage[200];
        if (e->src) snprintf(src, sizeof src, "%s", e->src);
        else snprintf(src, sizeof src, MS_MUSIC_DIR "/%s", e->rel);
        snprintf(stage, sizeof stage, "复制 %d/%d", idx, total);
        progress(stage, idx - 1, total);
        /* the file may have changed since the plan */
        int64_t sz = ms_fsize(src);
        if (sz != (int64_t)e->size) {
            e->st = MS_E_FAILED;
            set_note(e, sz < 0 ? "文件已不存在" : "文件在扫描后发生变化，请重新同步");
            continue;
        }
        if (!new_location(&taken, &folders, s->ext, loc)) { e->st = MS_E_FAILED; set_note(e, "无法分配文件名"); continue; }
        snprintf(dst, sizeof dst, MUSIC_STORE "/%s", loc);
        ms_mp3_scan_t scan;
        if (s->kind == MS_KIND_MP3) ms_mp3_scan_init(&scan, s->mp3_audio_start);
        if (!copy_file(src, dst, e, s->kind == MS_KIND_MP3 ? &scan : NULL, idx, total)) {
            e->st = MS_E_FAILED;
            logf_("复制失败: %s: %s", e->rel, e->note ? e->note : "");
            continue;
        }
        strs_add(&copied, dst);
        if (s->kind == MS_KIND_MP3) ms_mp3_scan_finish(&scan, s);
        s->size = e->size;
        /* final duplicate check against the library as it is now */
        if (ms_lib_find(lib, s->title, s->artist)) {
            ms_remove(dst);
            copied.n--;
            free(copied.v[copied.n]);
            e->st = MS_E_DUP;
            set_note(e, "资料库中已有同名歌曲");
            continue;
        }
        int64_t pid = ms_lib_add(lib, s, loc);
        if (!pid) { snprintf(err, sizeof err, "写入资料库失败: %s", ms_lib_error(lib)); goto fail; }
        if (cdb && !ms_cdb_add_track(cdb, pid, s, loc)) { snprintf(err, sizeof err, "iTunesCDB 添加失败"); goto fail; }
        free(e->loc);
        e->loc = ms_strdup(loc);
        e->pid = pid;
        e->st = MS_E_SYNCED;
        free(e->title); e->title = ms_strdup(s->title);
        free(e->artist); e->artist = ms_strdup(s->artist);
        added++;
        logf_("添加: %s -> %s (%.0f s, %d kbps)", e->rel, loc, s->duration_ms / 1000.0, s->bitrate);
    }

    /* ---- 5. derived data, commit, self-check */
    progress("更新资料库", 0, 0);
    if (!ms_lib_finish(lib) || !ms_lib_commit(lib)) { snprintf(err, sizeof err, "更新资料库失败: %s", ms_lib_error(lib)); goto fail; }
    int64_t expected = before - deleted + added;
    progress("自检", 0, 0);
    if (ms_lib_track_count(lib) != expected) { snprintf(err, sizeof err, "自检失败：曲目数 %lld ≠ 预期 %lld", (long long)ms_lib_track_count(lib), (long long)expected); goto fail; }
    if (ms_lib_empty_locations(lib)) { snprintf(err, sizeof err, "自检失败：存在没有文件位置的曲目"); goto fail; }
    if (!ms_lib_integrity_ok(lib)) { snprintf(err, sizeof err, "自检失败：%s", ms_lib_error(lib)); goto fail; }
    const ms_cbuf_t *img[MS_DB_COUNT];
    for (int i = 0; i < MS_DB_COUNT; i++) {
        img[i] = ms_lib_file(lib, i);
        if (!img[i] || !img[i]->len) { snprintf(err, sizeof err, "导出 %s 失败", ms_db_files[i]); goto fail; }
    }
    uint32_t cbk_size = ms_cbk_size(img[MS_DB_LOCATIONS]->len);
    cbk_new = malloc(cbk_size);
    if (!cbk_new) { snprintf(err, sizeof err, "内存不足"); goto fail; }
    ms_cbk_build(img[MS_DB_LOCATIONS], guid, cbk_new);
    if (!ms_cbk_verify(img[MS_DB_LOCATIONS], cbk_new, cbk_size, guid)) {
        snprintf(err, sizeof err, "自检失败：cbk 签名无效");
        goto fail;
    }
    ms_lib_release_memory(lib);
    if (cdb) {
        progress("压缩 iTunesCDB", 0, 0);
        if (!ms_cdb_build(cdb, guid, &cdb_new)) { snprintf(err, sizeof err, "生成 iTunesCDB 失败"); goto fail; }
        ms_cdb_free(cdb);
        cdb = NULL;
        if (!ms_cdb_verify(&cdb_new, guid)) { snprintf(err, sizeof err, "自检失败：iTunesCDB 签名无效"); goto fail; }
        int nt = ms_cdb_count_file(&cdb_new);
        if (nt < 0) { snprintf(err, sizeof err, "自检失败：iTunesCDB 无法解析"); goto fail; }
        if (nt != (int)expected) logf_("注意: iTunesCDB %d 首，SQLite %lld 首", nt, (long long)expected);
    }
    logf_("自检通过：%lld 首（新增 %d，删除 %d）", (long long)expected, added, deleted);
    if (cancelled() && !added && !deleted) { snprintf(err, sizeof err, "已取消"); goto fail; }

    /* ---- 6. write (from here on, failures restore the backup) */
    progress("写入资料库", 0, 0);
    /* record the new songs first, so a failure between the library and the
       state file cannot make the app forget them */
    if (!state_save(p, MS_STATE_NEW, true)) { snprintf(err, sizeof err, "无法写入 %s", MS_STATE_NEW); goto fail; }
    written = true;
    static const int ORDER[MS_DB_COUNT] = { MS_DB_LOCATIONS, MS_DB_LIBRARY, MS_DB_DYNAMIC, MS_DB_EXTRAS };
    for (int k = 0; k < MS_DB_COUNT; k++) {
        int i = ORDER[k];
        char path[200];
        snprintf(path, sizeof path, LIB_DIR "/%s", ms_db_files[i]);
        if (!write_cbuf(path, img[i])) { snprintf(err, sizeof err, "写入 %s 失败", ms_db_files[i]); goto fail; }
    }
    if (!write_file(CBK_PATH, cbk_new, cbk_size)) { snprintf(err, sizeof err, "写入签名失败"); goto fail; }
    if (cdb_new.len && !write_cbuf(CDB_PATH, &cdb_new)) { snprintf(err, sizeof err, "写入 iTunesCDB 失败"); goto fail; }
    ok = true;
    written = false;

    /* ---- 7. remove the files of deleted songs, record state */
    progress("清理", 0, 0);
    for (int i = 0; i < removed.n; i++) {
        char path[160];
        snprintf(path, sizeof path, MUSIC_STORE "/%s", removed.v[i]);
        if (!ms_remove(path)) logf_("无法删除文件 %s", path);
    }
    /* drop finished deletions from the queue */
    {
        int w = 0;
        for (int i = 0; i < p->n; i++) {
            ms_entry_t *e = &p->e[i];
            if (e->st == MS_E_DELETE) { entry_free(e); continue; }
            if (e->st == MS_E_UPDATE && !later[i]) { e->st = MS_E_FAILED; if (!e->note) set_note(e, "未完成，请重新同步"); }
            p->e[w++] = *e;
        }
        p->n = w;
    }
    p->lib_tracks = (int)expected;
    recount(p);
    ncm_record(p);
    if (state_save(p, MS_STATE_FILE, false)) ms_remove(MS_STATE_NEW);
    else logf_("警告：无法写入 %s（已由 %s 保留记录）", MS_STATE_FILE, MS_STATE_NEW);
    p->added = added;
    p->deleted = deleted;
    snprintf(p->msg, sizeof p->msg, "同步完成：新增 %d 首，删除 %d 首，资料库共 %lld 首", added, deleted, (long long)expected);
    if (p->deferred) {
        size_t n = strlen(p->msg);
        snprintf(p->msg + n, sizeof p->msg - n, "（还有 %d 首待同步）", p->deferred);
    }
    logf_("%s", p->msg);
    goto done;

fail:
    p->deferred = 0;           /* no next round after a failure */
    if (lib) ms_lib_rollback(lib);
    if (written) {
        logf_("写入出错，正在从备份恢复资料库…");
        if (!restore_backup()) logf_("恢复备份失败！备份在 %s", MS_BACKUP_DIR);
    }
    for (int i = 0; i < copied.n; i++) ms_remove(copied.v[i]);
    /* entries go back to their planned state: re-plan after a failure */
    snprintf(p->msg, sizeof p->msg, "同步失败：%s", err[0] ? err : "未知错误");
    logf_("%s", p->msg);
done:
    write_not_synced(p);
    ms_remove(MS_LOG_FILE);       /* a fresh file each time */
    if (!ms_write_all(MS_LOG_FILE, g_log.p ? g_log.p : (uint8_t *)"", g_log.len))
        ms_log("sync: could not write %s", MS_LOG_FILE);
    ms_buf_free(&g_log);
    free(cbk_old);
    ms_cbuf_free(&cdb_old);
    free(cbk_new);
    free(later);
    ms_cbuf_free(&cdb_new);
    if (cdb) ms_cdb_free(cdb);
    if (lib) ms_lib_close(lib);
    strs_free(&copied); strs_free(&removed); strs_free(&taken); strs_free(&folders);
    progress(ok ? "完成" : "失败", 1, 1);
    return ok;
}
