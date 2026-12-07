/* ms_collate.h — browse-order comparison and sort names (see tools/ipod_import.py). */
#ifndef MS_COLLATE_H
#define MS_COLLATE_H
int ms_collate(const char *a, const char *b);   /* NULL == "" */
char *ms_make_sort_name(const char *name);      /* malloc'd; NULL for NULL */
#endif
