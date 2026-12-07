/* ms_memvfs.h — an SQLite VFS ("msmem") whose files are chunked buffers in
   memory. The library databases are loaded into it and edited there; unlike
   sqlite3_deserialize, no database ever needs one contiguous block, and
   growing it never copies it. */
#ifndef MS_MEMVFS_H
#define MS_MEMVFS_H
#include <stdbool.h>
#include "ms_util.h"

#define MS_MEMVFS_NAME "msmem"

bool ms_memvfs_register(void);
/* Make `data` the file `name` (its contents move into the VFS; *data is
   left empty). Replaces a file of the same name. */
bool ms_memvfs_add(const char *name, ms_cbuf_t *data);
/* the contents of a file, NULL if there is none */
const ms_cbuf_t *ms_memvfs_get(const char *name);
void ms_memvfs_remove(const char *name);

#endif
