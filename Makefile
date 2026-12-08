# Music Sync — `make` builds the iPod app, `make test` runs the engine tests on
# the Mac (needs a copy of an iPod volume, see README), `make deploy` installs,
# `make dist` stages the release zip in packages/.
ROOT := $(abspath $(CURDIR)/..)
PY   ?= $(firstword $(wildcard $(ROOT)/third_party/NanoApps/.venv/bin/python) python3)

.PHONY: all app host test stress tables deploy dist clean
all: app

app:
	$(MAKE) -C apps/musicsync

host:
	$(MAKE) -f test/Makefile

# make test VOL=/path/to/pristine/volume GUID=000A27...
test: host
	test/run_host.sh "$(VOL)" "$(or $(WORK),/tmp/musicsync-test)" "$(GUID)"

# make stress VOL=... GUID=... MP3=some.mp3 [N=2000]: big library, allocations capped
stress: host
	test/stress.sh "$(VOL)" "$(or $(WORK),/tmp/musicsync-test)" "$(GUID)" "$(MP3)" $(or $(N),2000)

# regenerate src/ms_tables.c (collation order, needs macOS CoreFoundation)
tables:
	python3 tools/mktables.py src/ms_tables.c

deploy: app
	$(PY) $(ROOT)/tools/deploy.py --app $(CURDIR)/apps/musicsync --launch musicsync \
	    --files $(ROOT)/NanoNCM/assets/build/cjk16.bin:/Apps/MusicSync.nanoapp/cjk16.bin

dist: app
	$(PY) tools/dist.py

clean:
	$(MAKE) -C apps/musicsync clean
	rm -rf build packages
