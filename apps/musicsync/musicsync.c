/*
 * Music Sync — mirror the disk-mode folder /Music into the iPod's own music
 * library, on the iPod nano 7 itself.
 *
 * The screen shows the queue the engine (src/ms_sync.c) builds from /Music:
 * already in the library, to add, to update, to delete, already in the library
 * from elsewhere, and unsupported. SYNC carries it out on a worker thread,
 * then asks for a restart so that Music reads the new library.
 */
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include "hb_sdk.h"
#include "hb_lv_surface.h"
#include "hb_shared.h"
#include "hb_heap.h"
#include "lvgl/lvgl.h"
#include "nano_os.h"
#include "ms_font.h"
#include "ms_charset.h"
#include "ms_sync.h"
#include "ms_util.h"
#include "ms_plat.h"
#include "ms_fw.h"

#define C_BG     0x0f1115
#define C_BAR    0x1d4ed8
#define C_CARD   0x1a1d24
#define C_TEXT   0xf1f5f9
#define C_DIM    0x94a3b8
#define C_GREEN  0x22c55e
#define C_BLUE   0x3b82f6
#define C_AMBER  0xf59e0b
#define C_RED    0xef4444
#define C_GRAY   0x64748b
#define C_TEAL   0x14b8a6
#define MAX_ROWS 400

static const lv_font_t *s_font = &lv_font_montserrat_16;
static lv_font_t *s_cjk;          /* NULL: no CJK font, the built-in one is used */
static bool s_font_loaded;

/* ---- worker ------------------------------------------------------------------ */
enum { JOB_NONE, JOB_PLAN, JOB_APPLY };
static volatile int s_job;            /* running job (set by UI, cleared by worker) */
static volatile int s_job_done;       /* worker finished: UI picks up the result */
static volatile bool s_cancel;
static volatile bool s_need_reload;   /* the library was written: Music must reload */
static nano_mutex_t s_mx;
static char s_stage[64];
static int s_pdone, s_ptotal;
static ms_plan_t s_plan;              /* worker-owned while a job runs */
static bool s_plan_ok;
static char s_result[256];            /* message of the last apply */

static void cb_progress(const char *stage, int done, int total)
{
    nano_mutex_lock(&s_mx);
    snprintf(s_stage, sizeof s_stage, "%s", stage);
    s_pdone = done;
    s_ptotal = total;
    nano_mutex_unlock(&s_mx);
}
static bool cb_cancelled(void) { return s_cancel; }

/* songs per round: each round holds the library in memory plus ~2.5 KB per
   song it adds, and the heap is small; rounds follow one another by themselves */
#define SONGS_PER_ROUND 200
static const ms_cfg_t s_cfg = { ms_fw_guid_candidates, cb_progress, cb_cancelled, SONGS_PER_ROUND };

static void *worker(void *arg)
{
    int job = (int)(intptr_t)arg;
    uint32_t t0 = nano_ms();
    if (job == JOB_APPLY) {
        int added = 0, deleted = 0, rounds = 0;
        for (;;) {
            bool wrote = ms_apply(&s_plan, &s_cfg);
            rounds++;
            if (wrote) {
                s_need_reload = true;
                added += s_plan.added;
                deleted += s_plan.deleted;
            }
            ms_log("apply: %s (%lu ms)", s_plan.msg, (unsigned long)(nano_ms() - t0));
            snprintf(s_result, sizeof s_result, "%s", s_plan.msg);
            if (!wrote || s_cancel || s_plan.deferred <= 0) break;
            /* the next round: plan again from what is on disk now */
            ms_plan_free(&s_plan);
            s_plan_ok = ms_plan(&s_plan, &s_cfg);
            if (!s_plan_ok || !ms_plan_has_work(&s_plan)) break;
        }
        if (rounds > 1 && strncmp(s_result, "同步失败", strlen("同步失败")))
            snprintf(s_result, sizeof s_result, "同步完成：新增 %d 首，删除 %d 首，资料库共 %d 首（%d 轮）",
                     added, deleted, s_plan.lib_tracks, rounds);
        else if (rounds > 1) {
            size_t n = strlen(s_result);
            snprintf(s_result + n, sizeof s_result - n, "（之前 %d 轮已新增 %d 首、删除 %d 首）", rounds - 1, added, deleted);
        }
    }
    if (!s_cancel) {
        ms_plan_free(&s_plan);
        s_plan_ok = ms_plan(&s_plan, &s_cfg);
        ms_log("plan: %s, %d entries (%lu ms)", s_plan.msg, s_plan.n, (unsigned long)(nano_ms() - t0));
    }
    unsigned long used = 0, peak = 0;
    int pools = 0;
    nano_malloc_stats(&used, &peak, &pools);
    ms_log("heap used %lu KB peak %lu KB in %d pools, os free %lu KB largest %lu KB, glyphs %lu KB",
           used >> 10, peak >> 10, pools, (unsigned long)(nano_os_heap_free() >> 10),
           (unsigned long)(nano_os_heap_largest() >> 10), (unsigned long)(ms_font_loaded_bytes(s_cjk) >> 10));
    nano_dmb();
    s_job_done = 1;
    s_job = JOB_NONE;
    return NULL;
}

static bool start_job(int job)
{
    if (s_job != JOB_NONE || s_job_done) return false;
    s_cancel = false;
    s_job = job;
    cb_progress(job == JOB_APPLY ? "准备同步" : "扫描 /Music", 0, 0);
    if (nano_thread_create_prio(worker, (void *)(intptr_t)job, 128 * 1024, NANO_PRIO_WORK) != 0) {
        s_job = JOB_NONE;
        return false;
    }
    return true;
}

/* ---- UI ---------------------------------------------------------------------- */
static lv_obj_t *s_summary, *s_list, *s_status, *s_bar, *s_sync, *s_sync_label, *s_refresh;
static lv_obj_t *s_toast;
static uint32_t s_toast_until;

static void toast(const char *t)
{
    if (!s_toast) {
        s_toast = lv_label_create(lv_layer_top());
        lv_obj_set_width(s_toast, 216);
        lv_label_set_long_mode(s_toast, LV_LABEL_LONG_WRAP);
        lv_obj_set_style_text_align(s_toast, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_bg_color(s_toast, lv_color_hex(0x334155), 0);
        lv_obj_set_style_bg_opa(s_toast, LV_OPA_COVER, 0);
        lv_obj_set_style_text_color(s_toast, lv_color_hex(C_TEXT), 0);
        lv_obj_set_style_radius(s_toast, 10, 0);
        lv_obj_set_style_pad_all(s_toast, 10, 0);
        lv_obj_align(s_toast, LV_ALIGN_CENTER, 0, 40);
    }
    lv_label_set_text(s_toast, t);
    lv_obj_remove_flag(s_toast, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(s_toast);
    s_toast_until = nano_ms() + 2500;
}

typedef struct { const char *tag; uint32_t color; int order; } state_ui_t;
static const state_ui_t STATE_UI[MS_E_COUNT] = {
    [MS_E_SYNCED] = { "已存在", C_GREEN, 6 },
    [MS_E_DUP]    = { "已有",   C_TEAL,  5 },
    [MS_E_ADD]    = { "待添加", C_BLUE,  1 },
    [MS_E_UPDATE] = { "待更新", C_AMBER, 2 },
    [MS_E_DELETE] = { "待删除", C_RED,   0 },
    [MS_E_BAD]    = { "不支持", C_GRAY,  4 },
    [MS_E_FAILED] = { "失败",   C_RED,   3 },
};

static void set_text(lv_obj_t *l, const char *t)
{
    const char *cur = lv_label_get_text(l);
    if (cur && !strcmp(cur, t)) return;
    lv_label_set_text(l, t);
}

/* Text for the screen: the firmware's directory listing can give names that
   are not UTF-8 (bytes of a long name lost), which LVGL cannot draw */
static void utf8_clean(char *o, size_t cap, const char *s)
{
    snprintf(o, cap, "%s", s);
    ms_utf8_clean(o);
}

static void add_row(const ms_entry_t *e)
{
    const state_ui_t *u = &STATE_UI[e->st];
    lv_obj_t *row = lv_obj_create(s_list);
    lv_obj_set_size(row, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_bg_color(row, lv_color_hex(C_CARD), 0);
    lv_obj_set_style_border_width(row, 0, 0);
    lv_obj_set_style_radius(row, 8, 0);
    lv_obj_set_style_pad_all(row, 6, 0);
    lv_obj_set_style_pad_left(row, 70, 0);
    lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(row, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(row, LV_OBJ_FLAG_EVENT_BUBBLE);
    /* file name, then title/artist or the note, each as many lines as it needs */
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(row, 2, 0);

    lv_obj_t *tag = lv_label_create(row);
    lv_obj_add_flag(tag, LV_OBJ_FLAG_IGNORE_LAYOUT);
    lv_label_set_text(tag, u->tag);
    lv_obj_set_style_text_color(tag, lv_color_hex(u->color), 0);
    lv_obj_align(tag, LV_ALIGN_LEFT_MID, -64, 0);

    const char *slash = strrchr(e->rel, '/');
    char shown[300];
    utf8_clean(shown, sizeof shown, slash ? slash + 1 : e->rel);
    lv_obj_t *name = lv_label_create(row);
    lv_obj_set_width(name, LV_PCT(100));
    lv_label_set_long_mode(name, LV_LABEL_LONG_WRAP);
    lv_label_set_text(name, shown);

    char sub[300];
    if (e->note) snprintf(sub, sizeof sub, "%s", e->note);
    else if (e->artist && *e->artist) snprintf(sub, sizeof sub, "%s - %s", e->title ? e->title : "", e->artist);
    else snprintf(sub, sizeof sub, "%s", e->title ? e->title : "");
    if (slash) {   /* show the folder too */
        size_t n = strlen(sub);
        snprintf(sub + n, sizeof sub - n, "%s%.*s/", n ? "  ·  " : "", (int)(slash - e->rel), e->rel);
    }
    if (*sub) {
        utf8_clean(shown, sizeof shown, sub);
        lv_obj_t *l2 = lv_label_create(row);
        lv_obj_set_width(l2, LV_PCT(100));
        lv_label_set_long_mode(l2, LV_LABEL_LONG_WRAP);
        lv_obj_set_style_text_color(l2, lv_color_hex(C_DIM), 0);
        lv_label_set_text(l2, shown);
    }
}

static void rebuild_list(void)
{
    lv_obj_clean(s_list);
    lv_obj_scroll_to_y(s_list, 0, LV_ANIM_OFF);
    if (!s_plan_ok) {
        lv_obj_t *l = lv_label_create(s_list);
        lv_obj_set_width(l, LV_PCT(100));
        lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
        lv_obj_set_style_text_color(l, lv_color_hex(C_RED), 0);
        lv_label_set_text(l, s_plan.msg[0] ? s_plan.msg : "无法读取 /Music");
        return;
    }
    if (!s_plan.n) {
        lv_obj_t *l = lv_label_create(s_list);
        lv_obj_set_width(l, LV_PCT(100));
        lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
        lv_obj_set_style_text_color(l, lv_color_hex(C_DIM), 0);
        lv_label_set_text(l, "/Music 里还没有音乐。\n\n在电脑上打开 iPod 磁盘，把 MP3、AAC (.m4a)、"
                             "ALAC、WAV 或 AIFF 文件放进 Music 文件夹（可以有子文件夹），"
                             "然后回到这里点 SYNC。");
        return;
    }
    /* LVGL has a fixed 640 KB pool and does not survive running out of it:
       stop early when it gets low */
    int shown = 0, limit = MAX_ROWS;
    lv_mem_monitor_t mon;
    for (int ord = 0; ord < 7 && shown < limit; ord++)
        for (int i = 0; i < s_plan.n && shown < limit; i++) {
            if (STATE_UI[s_plan.e[i].st].order != ord) continue;
            if (shown % 20 == 0) {
                lv_mem_monitor(&mon);
                if (mon.total_size && mon.free_size < 96 * 1024) { limit = shown; break; }   /* total 0: no monitor */
            }
            add_row(&s_plan.e[i]);
            shown++;
        }
    lv_mem_monitor(&mon);
    ms_log("ui: %d of %d rows, lvgl pool %u of %u KB free", shown, s_plan.n, (unsigned)(mon.free_size >> 10), (unsigned)(mon.total_size >> 10));
    if (shown < s_plan.n) {
        lv_obj_t *l = lv_label_create(s_list);
        lv_obj_set_style_text_color(l, lv_color_hex(C_DIM), 0);
        lv_label_set_text_fmt(l, "…… 还有 %d 个文件未列出", s_plan.n - shown);
    }
}

static void update_summary(void)
{
    char t[200];
    if (!s_plan_ok) { set_text(s_summary, ""); return; }
    const int *c = s_plan.count;
    int n = snprintf(t, sizeof t, "已存在 %d  待添加 %d", c[MS_E_SYNCED], c[MS_E_ADD]);
    if (s_plan.ncm_pending) n += snprintf(t + n, sizeof t - n, "（网易云 %d）", s_plan.ncm_pending);
    if (c[MS_E_UPDATE]) n += snprintf(t + n, sizeof t - n, "  待更新 %d", c[MS_E_UPDATE]);
    n += snprintf(t + n, sizeof t - n, "  待删除 %d", c[MS_E_DELETE]);
    if (c[MS_E_DUP]) n += snprintf(t + n, sizeof t - n, "\n已有(非本 app) %d", c[MS_E_DUP]);
    if (c[MS_E_BAD]) n += snprintf(t + n, sizeof t - n, "%s不支持 %d", c[MS_E_DUP] ? "  " : "\n", c[MS_E_BAD]);
    if (c[MS_E_FAILED]) n += snprintf(t + n, sizeof t - n, "  失败 %d", c[MS_E_FAILED]);
    set_text(s_summary, t);
}

static void set_busy(bool busy)
{
    if (busy) {
        lv_obj_add_state(s_sync, LV_STATE_DISABLED);
        lv_obj_add_state(s_refresh, LV_STATE_DISABLED);
        lv_obj_remove_flag(s_bar, LV_OBJ_FLAG_HIDDEN);
        set_text(s_sync_label, s_job == JOB_APPLY ? "同步中…" : "扫描中…");
    } else {
        lv_obj_remove_state(s_sync, LV_STATE_DISABLED);
        lv_obj_remove_state(s_refresh, LV_STATE_DISABLED);
        lv_obj_add_flag(s_bar, LV_OBJ_FLAG_HIDDEN);
        set_text(s_sync_label, "SYNC");
    }
}

static void on_sync(lv_event_t *ev)
{
    (void)ev;
    if (s_job != JOB_NONE) return;
    if (!s_plan_ok || !ms_plan_has_work(&s_plan)) {
        /* nothing queued: look at /Music again */
        if (start_job(JOB_PLAN)) set_busy(true);
        return;
    }
    s_result[0] = 0;
    if (start_job(JOB_APPLY)) set_busy(true);
    else toast("无法启动同步");
}

static void on_refresh(lv_event_t *ev)
{
    (void)ev;
    if (start_job(JOB_PLAN)) set_busy(true);
}

/* After a sync Music must read the new library. Reloading it in place (as
   NanoSync does, ms_fw_library_reload) never worked on the device: it hung
   the UI task twice and rebooted the iPod once, even with the sync's memory
   given back first (7 MB OS heap free). So the user is asked to restart the
   iPod, unless Music has not loaded the library yet. For experiments, the
   file RELOAD_TRY allows one in-place reload: it is removed before trying, so
   a hang happens at most once per file. */
#define RELOAD_TRY "/Music/MISC/reload.try"
static void do_reload(void)
{
    if (!s_need_reload) return;
    s_need_reload = false;
    int rc = ms_fw_music_loaded() ? -1 : 1;
    if (rc < 0 && ms_exists(RELOAD_TRY) && ms_remove(RELOAD_TRY)) {
        unsigned long gave = nano_malloc_trim();
        ms_log("ui: library reload (gave %lu KB back; os free %lu KB, largest %lu KB)", gave >> 10,
               (unsigned long)(nano_os_heap_free() >> 10), (unsigned long)(nano_os_heap_largest() >> 10));
        rc = ms_fw_library_reload();
    }
    ms_log("ui: library reload -> %d", rc);
    if (rc < 0) {
        size_t n = strlen(s_result);
        snprintf(s_result + n, sizeof s_result - n, "\n请重启 iPod（同时按住睡眠/唤醒键和主屏幕键）后在音乐里查看");
    }
}

/* marker files of earlier builds */
static void remove_old_markers(void)
{
    ms_remove("/Music/MISC/reload.pending");
    ms_remove("/Music/MISC/reload.disabled");
}

static uint32_t s_last_ms;
/* development: <app folder>/dev_autosync makes the first queue sync by itself */
#define DEV_AUTOSYNC "/Apps/MusicSync.nanoapp/dev_autosync"
static bool s_autosync;

static void on_frame(void)
{
    uint32_t now = nano_ms();
    if (now - s_last_ms < 80) return;
    s_last_ms = now;
    /* glyphs drawn blank last frame: load them and draw again. Never while
       the worker runs: the UI task does no file I/O next to it (reading a
       file here while the worker copied songs hung the UI task). */
    if (s_cjk && s_job == JOB_NONE && !s_job_done) {
        uint32_t t0 = nano_ms();
        if (ms_font_pump(s_cjk)) {
            ms_log("ui: glyphs loaded (%lu ms, %lu KB)", (unsigned long)(nano_ms() - t0),
                   (unsigned long)(ms_font_loaded_bytes(s_cjk) >> 10));
            lv_obj_invalidate(lv_screen_active());
            lv_obj_invalidate(lv_layer_top());
        }
    }
    if (s_toast && !lv_obj_has_flag(s_toast, LV_OBJ_FLAG_HIDDEN) && (int32_t)(now - s_toast_until) >= 0)
        lv_obj_add_flag(s_toast, LV_OBJ_FLAG_HIDDEN);

    if (s_job_done) {
        nano_dmb();
        s_job_done = 0;
        do_reload();
        set_busy(false);
        rebuild_list();
        update_summary();
        if (s_result[0]) set_text(s_status, s_result);
        else set_text(s_status, s_plan.msg);
        if (s_autosync && s_plan_ok && ms_plan_has_work(&s_plan)) {
            s_autosync = false;
            ms_log("dev: autosync");
            on_sync(NULL);
        }
        return;
    }
    if (s_job != JOB_NONE) {
        char t[96];
        int d, tot;
        nano_mutex_lock(&s_mx);
        d = s_pdone;
        tot = s_ptotal;
        if (tot > 0) snprintf(t, sizeof t, "%s  %d/%d", s_stage, d, tot);
        else snprintf(t, sizeof t, "%s…", s_stage);
        nano_mutex_unlock(&s_mx);
        set_text(s_status, t);
        if (tot > 0) {
            lv_bar_set_range(s_bar, 0, tot);
            lv_bar_set_value(s_bar, d, LV_ANIM_OFF);
        } else {
            /* unknown length: a slow sweep */
            lv_bar_set_range(s_bar, 0, 100);
            lv_bar_set_value(s_bar, (int32_t)((now / 20) % 100), LV_ANIM_OFF);
        }
    }
}

/* ---- lifecycle ------------------------------------------------------------- */
static nano_log_ring_t *s_ring;

/* The resident asks before unloading the image. While the worker runs (it may
   be writing the library) the answer is "not yet": the image stays loaded and
   the worker finishes; a later launch or Home refresh asks again. */
static int prepare_unload(void)
{
    s_cancel = true;
    if (s_job != JOB_NONE) return 0;
    do_reload();
    nano_log_attach(NULL);
    nano_malloc_release_all();
    return 1;
}

static void load_font(void)
{
    static const char *const paths[] = { "/Apps/MusicSync.nanoapp/cjk16.bin", "/Library/NanoNCM/cjk16.bin" };
    for (unsigned i = 0; i < sizeof paths / sizeof paths[0]; i++) {
        lv_font_t *f = ms_font_load(paths[i], &lv_font_montserrat_16);
        if (f) {
            s_font = s_cjk = f;
            s_font_loaded = true;
            /* the app's own texts (stages, messages) appear while the worker
               runs, when glyphs cannot be loaded: load them now */
            ms_font_want(f, MS_UI_CHARSET);
            ms_font_want(f, " !\"#$%&'()*+,-./0123456789:;<=>?@ABCDEFGHIJKLMNOPQRSTUVWXYZ[\\]^_`abcdefghijklmnopqrstuvwxyz{|}~");
            uint32_t t0 = nano_ms();
            ms_font_pump(f);
            ms_log("font: %s (%lu KB of glyphs in %lu ms)", paths[i], (unsigned long)(ms_font_loaded_bytes(f) >> 10),
                   (unsigned long)(nano_ms() - t0));
            return;
        }
    }
    ms_log("font: no CJK font found");
}

static lv_obj_t *make_button(lv_obj_t *parent, const char *text, uint32_t color, lv_event_cb_t cb, lv_obj_t **label)
{
    lv_obj_t *b = lv_button_create(parent);
    lv_obj_set_style_bg_color(b, lv_color_hex(color), 0);
    lv_obj_set_style_bg_color(b, lv_color_hex(0x334155), LV_STATE_DISABLED);
    lv_obj_set_style_radius(b, 12, 0);
    lv_obj_set_style_shadow_width(b, 0, 0);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *l = lv_label_create(b);
    lv_label_set_text(l, text);
    lv_obj_center(l);
    if (label) *label = l;
    return b;
}

void lv_app_main(void)
{
    /* earlier nano7 builds kept the heap in the resident-freed aux block */
    if (HB_APP_AUX_BLOCK) { hb_os_free(HB_APP_AUX_BLOCK); HB_APP_AUX_BLOCK = NULL; }
    hb_shared->prepare_unload = prepare_unload;
    if (!nano_log_ring()) {
        s_ring = malloc(sizeof(nano_log_ring_t) + 16 * 1024);
        if (s_ring) {
            memset(s_ring, 0, sizeof *s_ring);
            s_ring->size = 16 * 1024;
            s_ring->self = (uint32_t)(uintptr_t)s_ring;
            s_ring->magic = NANO_LOG_MAGIC;
            nano_log_attach(s_ring);
        }
    }
    nano_mutex_init(&s_mx);
    s_job = JOB_NONE;
    s_job_done = 0;
    s_need_reload = false;
    memset(&s_plan, 0, sizeof s_plan);
    s_plan_ok = false;
    s_result[0] = 0;
    s_toast = NULL;
    ms_log("musicsync: start, os free %lu KB largest %lu KB", (unsigned long)(nano_os_heap_free() >> 10),
           (unsigned long)(nano_os_heap_largest() >> 10));
    load_font();

    lv_obj_t *scr = lv_screen_active();
    lv_obj_set_style_bg_color(scr, lv_color_hex(C_BG), 0);
    lv_obj_set_style_text_color(scr, lv_color_hex(C_TEXT), 0);
    lv_obj_set_style_text_font(scr, s_font, 0);
    lv_obj_set_style_text_font(lv_layer_top(), s_font, 0);
    lv_obj_set_flex_flow(scr, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_all(scr, 0, 0);
    lv_obj_set_style_pad_row(scr, 0, 0);
    lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);

    /* title bar */
    lv_obj_t *bar = lv_obj_create(scr);
    lv_obj_set_size(bar, LV_PCT(100), 44);
    lv_obj_set_style_bg_color(bar, lv_color_hex(C_BAR), 0);
    lv_obj_set_style_radius(bar, 0, 0);
    lv_obj_set_style_border_width(bar, 0, 0);
    lv_obj_set_style_pad_hor(bar, 10, 0);
    lv_obj_remove_flag(bar, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_t *title = lv_label_create(bar);
    lv_label_set_text(title, "Music Sync");
    lv_obj_set_style_text_font(title, &lv_font_montserrat_20, 0);
    lv_obj_align(title, LV_ALIGN_LEFT_MID, 0, 0);
    s_refresh = make_button(bar, LV_SYMBOL_REFRESH, 0x1e40af, on_refresh, NULL);
    lv_obj_set_size(s_refresh, 44, 34);
    lv_obj_align(s_refresh, LV_ALIGN_RIGHT_MID, 0, 0);

    /* counts */
    s_summary = lv_label_create(scr);
    lv_obj_set_width(s_summary, LV_PCT(100));
    lv_obj_set_style_pad_hor(s_summary, 10, 0);
    lv_obj_set_style_pad_top(s_summary, 6, 0);
    lv_obj_set_style_text_color(s_summary, lv_color_hex(C_DIM), 0);
    lv_label_set_long_mode(s_summary, LV_LABEL_LONG_WRAP);
    lv_label_set_text(s_summary, "");

    /* queue */
    s_list = lv_obj_create(scr);
    lv_obj_set_width(s_list, LV_PCT(100));
    lv_obj_set_flex_grow(s_list, 1);
    lv_obj_set_flex_flow(s_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_bg_opa(s_list, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_list, 0, 0);
    lv_obj_set_style_radius(s_list, 0, 0);
    lv_obj_set_style_pad_all(s_list, 8, 0);
    lv_obj_set_style_pad_row(s_list, 6, 0);
    lv_obj_set_scrollbar_mode(s_list, LV_SCROLLBAR_MODE_ACTIVE);

    /* status + SYNC */
    lv_obj_t *foot = lv_obj_create(scr);
    lv_obj_set_size(foot, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_bg_color(foot, lv_color_hex(C_CARD), 0);
    lv_obj_set_style_radius(foot, 0, 0);
    lv_obj_set_style_border_width(foot, 0, 0);
    lv_obj_set_style_pad_all(foot, 8, 0);
    lv_obj_set_style_pad_row(foot, 6, 0);
    lv_obj_set_flex_flow(foot, LV_FLEX_FLOW_COLUMN);
    lv_obj_remove_flag(foot, LV_OBJ_FLAG_SCROLLABLE);
    s_status = lv_label_create(foot);
    lv_obj_set_width(s_status, LV_PCT(100));
    lv_label_set_long_mode(s_status, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_color(s_status, lv_color_hex(C_DIM), 0);
    lv_label_set_text(s_status, "");
    s_bar = lv_bar_create(foot);
    lv_obj_set_size(s_bar, LV_PCT(100), 6);
    lv_obj_set_style_bg_color(s_bar, lv_color_hex(C_GREEN), LV_PART_INDICATOR);
    lv_obj_add_flag(s_bar, LV_OBJ_FLAG_HIDDEN);
    s_sync = make_button(foot, "SYNC", C_GREEN, on_sync, &s_sync_label);
    lv_obj_set_size(s_sync, LV_PCT(100), 52);

    remove_old_markers();
    s_autosync = ms_exists(DEV_AUTOSYNC);
    if (ms_exists(MS_NCM_REQUEST)) {          /* opened by the NetEase app's sync button */
        ms_remove(MS_NCM_REQUEST);
        s_autosync = true;
        ms_log("musicsync: sync requested by NetEase");
    }
    if (start_job(JOB_PLAN)) set_busy(true);
    else set_text(s_status, "无法启动扫描");
    ms_log("musicsync: framebuffer %p, font %s", hb_lv_framebuffer(), s_font_loaded ? "cjk" : "builtin");
    hb_lv_set_frame_cb(on_frame);
}
