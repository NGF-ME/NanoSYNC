/* host_main.c — run the sync engine on the Mac against a copy of the iPod disk.
     mstest ROOT GUIDHEX plan|apply|sync */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ms_sync.h"
#include "ms_util.h"

void ms_host_set_root(const char *root);
static uint8_t g_guid[8];

static int cands(uint8_t out[][8], int max)
{
    /* a wrong candidate first, to exercise the selection */
    memset(out[0], 0x11, 8);
    memcpy(out[1], g_guid, 8);
    return max >= 2 ? 2 : 1;
}
static void prog(const char *stage, int d, int t) { if (getenv("MS_VERBOSE")) fprintf(stderr, "  [%s %d/%d]\n", stage, d, t); }

static const char *const ST[] = { "已存在", "已有(非本app)", "待添加", "待更新", "待删除", "不支持", "失败" };

static void dump(const ms_plan_t *p)
{
    for (int i = 0; i < p->n; i++) {
        const ms_entry_t *e = &p->e[i];
        printf("%-14s %s | %s - %s%s%s\n", ST[e->st], e->rel, e->title ? e->title : "", e->artist ? e->artist : "",
               e->note ? "  # " : "", e->note ? e->note : "");
    }
    printf("counts:");
    for (int i = 0; i < MS_E_COUNT; i++) printf(" %s=%d", ST[i], p->count[i]);
    printf("\nmsg: %s\n", p->msg);
}

int main(int argc, char **argv)
{
    if (argc < 4) { fprintf(stderr, "usage: mstest ROOT GUIDHEX plan|apply\n"); return 2; }
    ms_host_set_root(argv[1]);
    uint64_t g;
    if (!ms_parse_hex64(argv[2], &g)) return 2;
    for (int i = 0; i < 8; i++) g_guid[i] = (uint8_t)(g >> (56 - 8 * i));
    ms_cfg_t cfg = { cands, prog, NULL, getenv("MS_MAX_SONGS") ? atoi(getenv("MS_MAX_SONGS")) : 0 };
    ms_plan_t p;
    if (!ms_plan(&p, &cfg)) { printf("plan failed: %s\n", p.msg); return 1; }
    dump(&p);
    if (!strcmp(argv[3], "apply")) {
        bool ok = ms_apply(&p, &cfg);
        printf("== apply %s\n", ok ? "OK" : "FAILED");
        dump(&p);
        ms_plan_free(&p);
        return ok ? 0 : 1;
    }
    ms_plan_free(&p);
    return 0;
}
