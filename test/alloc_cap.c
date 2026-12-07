#include <stdio.h>
#include <stdlib.h>
#include <execinfo.h>
#include <malloc/malloc.h>
#undef malloc
#undef calloc
#undef realloc
#undef free
#ifndef MS_ALLOC_CAP
#define MS_ALLOC_CAP (512u * 1024u)
#endif
size_t cap_max_seen;
static void check(size_t n)
{
    if (n > cap_max_seen) cap_max_seen = n;
    if (n > MS_ALLOC_CAP) {
        void *bt[24];
        fprintf(stderr, "ALLOC CAP: %zu bytes requested\n", n);
        backtrace_symbols_fd(bt, backtrace(bt, 24), 2);
        abort();
    }
}
/* bytes live at once (malloc_size: what the allocator really handed out) */
static size_t live, live_peak;
static void *track(void *p) { if (p) { live += malloc_size(p); if (live > live_peak) live_peak = live; } return p; }
void *cap_malloc(size_t n) { check(n); return track(malloc(n)); }
void *cap_calloc(size_t n, size_t k) { check(n * k); return track(calloc(n, k)); }
void *cap_realloc(void *p, size_t n)
{
    check(n);
    size_t old = p ? malloc_size(p) : 0;
    void *q = realloc(p, n);
    if (q || !n) live -= old;
    return track(q);
}
size_t cap_live(void) { return live; }
void cap_free(void *p) { if (p) { live -= malloc_size(p); free(p); } }
__attribute__((destructor)) static void report(void)
{
    if (getenv("MS_VERBOSE_ALLOC"))
        fprintf(stderr, "largest allocation: %zu, peak live: %zu KB\n", cap_max_seen, live_peak >> 10);
}
