# Music Sync — sync the disk-mode folder /Music into the iPod's music library
NAME := musicsync
KIND := app
OUT  := $(CURDIR)/build
MS   := $(abspath $(CURDIR)/../..)
ROOT := $(abspath $(MS)/..)
NANONET ?= $(ROOT)/NanoNET
SQLITE  := $(ROOT)/third_party/sqlite/sqlite3.c

SRCS := $(CURDIR)/musicsync.c $(CURDIR)/ms_font.c \
        $(MS)/src/ms_sync.c $(MS)/src/ms_lib.c $(MS)/src/ms_cdb.c $(MS)/src/ms_song.c \
        $(MS)/src/ms_zlib.c $(MS)/src/ms_sig.c $(MS)/src/ms_collate.c $(MS)/src/ms_tables.c \
        $(MS)/src/ms_util.c $(MS)/src/ms_plat_hb.c $(MS)/src/ms_sqlite_os.c $(MS)/src/ms_memvfs.c $(MS)/src/ms_fw.c \
        $(ROOT)/common/ipodlib/hashab.c $(SQLITE)

# SQLite: in-memory databases only, no threads, no files, no extensions
SQLITE_DEFS := -DSQLITE_OS_OTHER=1 -DSQLITE_THREADSAFE=0 -DSQLITE_OMIT_LOAD_EXTENSION \
    -DSQLITE_OMIT_WAL -DSQLITE_TEMP_STORE=3 -DSQLITE_OMIT_LOCALTIME -DSQLITE_OMIT_JSON \
    -DSQLITE_DEFAULT_MEMSTATUS=0 -DSQLITE_OMIT_DEPRECATED -DSQLITE_OMIT_SHARED_CACHE \
    -DSQLITE_OMIT_UTF16 -DSQLITE_OMIT_TRACE -DSQLITE_OMIT_COMPLETE -DSQLITE_OMIT_AUTHORIZATION \
    -DSQLITE_OMIT_PROGRESS_CALLBACK -DSQLITE_OMIT_GET_TABLE -DSQLITE_OMIT_TCL_VARIABLE \
    -DSQLITE_OMIT_COMPILEOPTION_DIAGS -DSQLITE_OMIT_EXPLAIN -DSQLITE_DEFAULT_LOOKASIDE=0,0 \
    -DSQLITE_MAX_MMAP_SIZE=0

DEFS := -I$(MS)/src -I$(NANONET)/include -I$(ROOT)/common/ipodlib -I$(ROOT)/third_party/sqlite -I$(OUT)/gen $(SQLITE_DEFS)
include $(NANONET)/platform/mk/nano.mk

# the characters of the app's own strings, whose glyphs are loaded at start
CHARSET_SRCS := $(CURDIR)/musicsync.c $(MS)/src/ms_sync.c $(MS)/src/ms_lib.c $(MS)/src/ms_cdb.c $(MS)/src/ms_song.c
$(OUT)/gen/ms_charset.h: $(CHARSET_SRCS) $(MS)/tools/mkcharset.py
	@mkdir -p $(dir $@)
	python3 $(MS)/tools/mkcharset.py $@ $(CHARSET_SRCS)
$(call objpath,$(CURDIR)/musicsync.c): $(OUT)/gen/ms_charset.h

# the amalgamation is not -Wextra clean
$(call objpath,$(SQLITE)): BASE_CFLAGS += -w
