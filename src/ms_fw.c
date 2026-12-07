/*
 * ms_fw.c — firmware specifics for iPod nano 7, RetailOS 1.1.2 (39A10023).
 *
 * Every fixed address was checked against a RAM dump of this firmware, and
 * every step checks the code or data it relies on first and does nothing on a
 * different firmware.
 */
#include <string.h>
#include <stdlib.h>
#include "ms_fw.h"
#include "ms_plat.h"
#include "ms_util.h"
#include "ms_sync.h"

/* ------------------------------------------------------------------ GUID */
static int add(uint8_t out[][8], int n, int max, const uint8_t g[8])
{
    if (n >= max) return n;
    int zero = 1, ones = 1;
    for (int i = 0; i < 8; i++) { zero &= g[i] == 0; ones &= g[i] == 0xFF; }
    if (zero || ones) return n;
    for (int i = 0; i < n; i++) if (!memcmp(out[i], g, 8)) return n;
    memcpy(out[n], g, 8);
    return n + 1;
}

static int add_hex(uint8_t out[][8], int n, int max, const char *s)
{
    uint64_t v;
    while (*s == ' ' || *s == '\t' || *s == '"') s++;
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) s += 2;
    char h[17];
    int k = 0;
    while (k < 16 && ((*s >= '0' && *s <= '9') || (*s >= 'a' && *s <= 'f') || (*s >= 'A' && *s <= 'F'))) h[k++] = *s++;
    h[k] = 0;
    if (k != 16 || !ms_parse_hex64(h, &v)) return n;
    uint8_t g[8];
    for (int i = 0; i < 8; i++) g[i] = (uint8_t)(v >> (56 - 8 * i));
    return add(out, n, max, g);
}

/* the value after `key` in a text file (SysInfo "FirewireGuid: 0x...",
   SysInfoExtended "<key>FireWireGUID</key><string>...") */
static int from_file(uint8_t out[][8], int n, int max, const char *path, const char *key)
{
    uint32_t len;
    char *t = (char *)ms_read_all(path, &len);
    if (!t) return n;
    if (!*key) {                       /* the whole file is the GUID */
        n = add_hex(out, n, max, t[0] == '\xEF' ? t + 3 : t);
        free(t);
        return n;
    }
    for (char *p = t; (p = strstr(p, key)); p += strlen(key)) {
        char *v = p + strlen(key);
        while (*v == ':' || *v == ' ' || *v == '\t' || *v == '\r' || *v == '\n') v++;
        if (!strncmp(v, "</key>", 6)) {
            v = strstr(v, "<string>");
            if (!v) break;
            v += 8;
        }
        n = add_hex(out, n, max, v);
    }
    free(t);
    return n;
}

int ms_fw_guid_candidates(uint8_t out[][8], int max)
{
    int n = 0;
    /* copies the firmware keeps in RAM: two as stored, one byte-reversed */
    n = add(out, n, max, (const uint8_t *)0x089143dcu);
    n = add(out, n, max, (const uint8_t *)0x089187f8u);
    uint8_t r[8];
    const volatile uint8_t *p = (const volatile uint8_t *)0x08a8d670u;
    for (int i = 0; i < 8; i++) r[i] = p[7 - i];
    n = add(out, n, max, r);
    n = from_file(out, n, max, "/iPod_Control/Device/SysInfo", "FirewireGuid");
    n = from_file(out, n, max, "/iPod_Control/Device/SysInfoExtended", "FireWireGUID");
    n = from_file(out, n, max, MS_GUID_FILE, "");
    return n;
}

/* ---------------------------------------------------------- library reload
 * The firmware keeps the library open from boot. After a sync:
 *  1. the music model (TMusicModel, vtable 0x08799df0, instance in 0x08812dfc)
 *     drops its data: UnloadData, vtable +0x90;
 *  2. the firmware's SQLite connection (object in 0x08811220, vtable
 *     0x087b06e8, sqlite3* at +4) still holds the files opened at boot: for
 *     each database, the pager's file is closed with its own xClose and opened
 *     again in place with the VFS's xOpen, so the pager sees the new files;
 *  3. the DBAccess layer is re-initialised (Init 0x0848f058, state byte
 *     0x088111f8 back to its boot value 3);
 *  4. the model loads again: ReloadData, vtable +0x80.
 * From NanoSync (third_party/NanoEmu/apps/nanosync-gl). */
#define FW_MUSIC_MODEL_PTR 0x08812dfcu
#define FW_MUSIC_MODEL_VT  0x08799df0u
#define FW_RELOAD_DATA     0x081b03e1u
#define FW_UNLOAD_DATA     0x081b0ca1u

static int fw_is(uint32_t a, uint32_t w0, uint32_t w1)
{
    const volatile uint32_t *p = (const volatile uint32_t *)a;
    return p[0] == w0 && p[1] == w1;
}

static int reopen_db_files(void)
{
    void **conn = *(void ***)0x08811220u;
    if (!conn || (uint32_t)conn[0] != 0x087b06e8u || !conn[1] ||
        *(uint32_t *)((uint8_t *)conn[1] + 0x38) != 0xa029a697u) return 0;   /* SQLITE_MAGIC_OPEN */
    uint8_t *db = (uint8_t *)conn[1];
    int nDb = *(int *)(db + 4), done = 0;
    uint8_t *aDb = *(uint8_t **)(db + 8);
    for (int k = 0; k < nDb && k < 8; k++) {
        uint8_t *bt = *(uint8_t **)(aDb + 16 * k + 4), *shared, *pager, *vfs;
        if (!bt || !(shared = *(uint8_t **)(bt + 4)) || !(pager = *(uint8_t **)shared)) continue;
        vfs = *(uint8_t **)pager;
        void **fd = *(void ***)(pager + 0x3c);
        const char *name = *(const char **)(pager + 0x90);
        if (!vfs || !fd || !name || *(uint32_t *)(vfs + 0x18) != 0x0844b745u ||
            (uint32_t)fd[0] != 0x0875d9d8u || !((uint8_t *)fd)[8]) continue;
        int flags = *(int *)((uint8_t *)fd + 0xc), out = 0;
        ((int (*)(void *))((uint32_t *)fd[0])[1])(fd);                                    /* xClose */
        ((int (*)(void *, const char *, void *, int, int *))*(uint32_t *)(vfs + 0x18))(vfs, name, fd, flags, &out);
        done++;
    }
    return done;
}

bool ms_fw_music_loaded(void) { return *(void *volatile *)FW_MUSIC_MODEL_PTR != NULL; }

int ms_fw_library_reload(void)
{
    void **obj = *(void ***)FW_MUSIC_MODEL_PTR;
    if (!obj) return 1;           /* Music has not loaded the library yet: it will read the new files */
    void **vt = (void **)obj[0];
    if ((uint32_t)vt != FW_MUSIC_MODEL_VT || (uint32_t)vt[0x80 / 4] != FW_RELOAD_DATA ||
        (uint32_t)vt[0x90 / 4] != FW_UNLOAD_DATA) return -1;
    ((int (*)(void *))vt[0x90 / 4])(obj);                        /* UnloadData */
    int files = reopen_db_files();
    if (fw_is(0x0848f058u, 0x4c06b510u, 0x1c406860u)) {
        ((void (*)(void))0x0848f059u)();                          /* DBAccess Init */
        *(volatile uint8_t *)0x088111f8u = 3;
    }
    ((void (*)(void *, int))vt[0x80 / 4])(obj, 0);                /* ReloadData */
    ms_log("library reload: %d database files reopened", files);
    return 0;
}
