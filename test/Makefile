# Host build of the sync engine (tests on the Mac).
ROOT := ..
TP := $(ROOT)/../third_party
SRCS := test/host_main.c src/ms_sync.c src/ms_lib.c src/ms_cdb.c src/ms_song.c src/ms_zlib.c src/ms_sig.c \
        src/ms_collate.c src/ms_tables.c src/ms_util.c src/ms_memvfs.c src/ms_plat_host.c ../common/ipodlib/hashab.c
CFLAGS := -O1 -g -Wall -Wextra -Wno-unused-parameter -Wno-sign-compare -fsanitize=undefined -fno-sanitize-recover=undefined \
          -Isrc -I../common/ipodlib -I../third_party/sqlite
all: build/mstest build/mstest_cap
build/sqlite3.o: ../third_party/sqlite/sqlite3.c
	@mkdir -p build
	cc -O2 -c -o $@ $< -DSQLITE_THREADSAFE=0 -DSQLITE_OMIT_LOAD_EXTENSION
build/mstest: $(SRCS) build/sqlite3.o src/*.h
	cc $(CFLAGS) -o $@ $(SRCS) build/sqlite3.o

# the same with every allocation capped (abort above 512 KB)
build/sqlite3_cap.o: ../third_party/sqlite/sqlite3.c test/alloc_cap.h
	@mkdir -p build
	cc -O1 -DSQLITE_THREADSAFE=0 -DSQLITE_OMIT_LOAD_EXTENSION -include test/alloc_cap.h -w -c -o $@ $<
build/alloc_cap.o: test/alloc_cap.c
	@mkdir -p build
	cc -O1 -c -o $@ $<
build/mstest_cap: $(SRCS) build/sqlite3_cap.o build/alloc_cap.o test/alloc_cap.h src/*.h
	cc $(CFLAGS) -include test/alloc_cap.h -o $@ $(SRCS) build/alloc_cap.o build/sqlite3_cap.o
