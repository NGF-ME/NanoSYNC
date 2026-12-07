#!/bin/bash
# Large-library test with every allocation capped at 512 KB (build/mstest_cap):
#   test/stress.sh PRISTINE_VOL WORKDIR GUIDHEX MP3 [N]
# adds N songs, verifies, deletes half of them, verifies.
set -eu
cd "$(dirname "$0")/.."
ORIG=$1; W=$2; GUID=$3; MP3=$4; N=${5:-2000}
V=$W/big
rm -rf "$V"; cp -R "$ORIG" "$V"
python3 test/mkstress.py "$MP3" "$V/Music/Stress" "$N"
MS_VERBOSE_ALLOC=1 ./build/mstest_cap "$V" "$GUID" apply 2>&1 | grep -aoE "^msg.*|largest allocation: [0-9]+, peak live: [0-9]+ KB|ALLOC CAP.*"
python3 -I test/verify.py "$V" "$GUID" | grep -E "signatures|items|noop"
for d in 00 01 02 03 04 05 06 07 08 09; do rm -rf "$V/Music/Stress/D$d"; done
MS_VERBOSE_ALLOC=1 ./build/mstest_cap "$V" "$GUID" apply 2>&1 | grep -aoE "^msg.*|largest allocation: [0-9]+, peak live: [0-9]+ KB|ALLOC CAP.*"
python3 -I test/verify.py "$V" "$GUID" | grep -E "signatures|items|noop"
