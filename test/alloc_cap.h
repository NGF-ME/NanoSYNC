/* test build: every allocation of the engine and SQLite goes through these,
   which fail loudly above MS_ALLOC_CAP (the iPod's OS heap cannot give much
   over 1 MB in one block). */
#include <stddef.h>
void *cap_malloc(size_t n);
void *cap_calloc(size_t n, size_t k);
void *cap_realloc(void *p, size_t n);
void cap_free(void *p);
#define malloc cap_malloc
#define calloc cap_calloc
#define realloc cap_realloc
#define free cap_free
