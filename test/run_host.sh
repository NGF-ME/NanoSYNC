#!/bin/bash
# Host test of the sync engine on a copy of an iPod volume.
#   test/run_host.sh PRISTINE_VOL WORKDIR GUIDHEX
# PRISTINE_VOL: a folder with iPod_Control/ (library + iTunesCDB) and Music/ test files.
set -u
cd "$(dirname "$0")/.."
ORIG=$1; W=$2; GUID=$3
V=$W/vol; T=./build/mstest; VER="python3 -I $(pwd)/test/verify.py"
fail() { echo "FAIL: $*"; exit 1; }
rm -rf "$V"; cp -R "$ORIG" "$V"

echo "== 1. first sync"
$T "$V" $GUID apply > $W/1.txt 2>&1 || { cat $W/1.txt; fail apply; }
grep -q "待添加=0 待更新=0 待删除=0" $W/1.txt || fail "work left after apply"
$VER "$V" $GUID > $W/1v.txt || { cat $W/1v.txt; fail verify; }
grep -q "signatures: OK" $W/1v.txt || fail sig

echo "== 2. idempotent"
$T "$V" $GUID plan | grep -q "待添加=0 待更新=0 待删除=0" || fail "replan has work"

echo "== 3. delete + update + dup promotion"
rm "$V/Music/a_cbr.mp3"
python3 -c "
import sys; t=b'TAG'+b'V1 Title'.ljust(30,b'\0')+b'V1 Artist'.ljust(30,b'\0')+b'V1 Album'.ljust(30,b'\0')+b'1999'+b'\0'*28+b'\0\x05\x0c'
open(sys.argv[1],'ab').write(t)" "$V/Music/c_v1.mp3"
$T "$V" $GUID plan > $W/3p.txt
grep -q "待添加=1 待更新=1 待删除=1" $W/3p.txt || { cat $W/3p.txt; fail "plan 3"; }
$T "$V" $GUID apply > $W/3.txt 2>&1 || { cat $W/3.txt; fail apply3; }
grep -q "c_v1.mp3 | V1 Title - V1 Artist" $W/3.txt || { grep c_v1 $W/3.txt; fail "id3v1 title"; }
$VER "$V" $GUID > $W/3v.txt || { cat $W/3v.txt; fail verify3; }
grep -q "signatures: OK" $W/3v.txt || fail sig3

echo "== 4. a failed write at any file leaves the library as it was"
snap() { (cd "$V" && find iPod_Control -type f -exec shasum {} + | sort -k2) > $1; }
cp "$ORIG/Music/a_cbr.mp3" "$V/Music/"
ffmpeg -v error -y -f lavfi -i "sine=frequency=500:duration=3" -c:a libmp3lame -b:a 96k -metadata title="新歌 New" -metadata artist="Someone" "$V/Music/n_new.mp3" || fail ffmpeg
rm "$V/Music/g.wav"
snap $W/before.sha
rm -rf "$V.t"; cp -R "$V" "$V.t"
MS_TRACE_WRITES=1 $T "$V.t" $GUID apply 2>$W/trace.txt >/dev/null || fail "trace run"
nw=$(grep -c '^W' $W/trace.txt); echo "   apply writes $nw files"
for n in $(seq 1 $nw); do
  rm -rf "$V.t"; cp -R "$V" "$V.t"
  MS_FAIL_FILE=$n $T "$V.t" $GUID apply > $W/4_$n.txt 2>&1
  (cd "$V.t" && find iPod_Control -type f -exec shasum {} + | sort -k2) > $W/after.sha
  what=$(grep -m1 '^W' $W/4_$n.txt)
  if grep -q "== apply OK" $W/4_$n.txt; then
     left="待添加=0 待更新=0 待删除=0"; now="$left"
     case "$what" in *iPod_Control/Music/*)   # a song copy failed: only that song is left to add, its file removed
       left="待添加=1 待更新=0 待删除=0"; now="待添加=0 待更新=0 待删除=0 不支持=3 失败=1"
       f=$(echo "$what" | sed 's/^W[0-9]* //; s/  <- fails//')
       [ -e "$V.t$f" ] && fail "torn copy left: $f";;
     esac
     grep -q "$now" $W/4_$n.txt || { cat $W/4_$n.txt; fail "work left: $what"; }
     # failures after the library is written (state, log, NOT_SYNCED) may be reported as warnings
     $VER "$V.t" $GUID | grep -q "signatures: OK" || fail "bad library after late failure: $what"
     $T "$V.t" $GUID plan > $W/4p_$n.txt
     grep -q "$left" $W/4p_$n.txt || { cat $W/4p_$n.txt; fail "state lost after: $what"; }
     echo "   $what -> library written, re-plan: $left"
  else
     diff -q $W/before.sha $W/after.sha >/dev/null || { diff $W/before.sha $W/after.sha | head; fail "iPod_Control changed: $what"; }
     echo "   $what -> rolled back"
  fi
done
rm -rf "$V.t"
$T "$V" $GUID apply > $W/4.txt 2>&1 || fail apply4
$VER "$V" $GUID | grep -q "signatures: OK" || fail sig4

echo "== 5. state lost -> nothing deleted"
mv "$V/Music/MISC/synced.tsv" $W/
$T "$V" $GUID plan > $W/5.txt
grep -q "待删除=0" $W/5.txt || fail "deletes without state"
mv $W/synced.tsv "$V/Music/MISC/"

echo "== 6. rounds: at most 3 songs per apply, until nothing is left"
R=$W/rounds; rm -rf "$R"; cp -R "$ORIG" "$R"
n=0
while ! $T "$R" $GUID plan | grep "^counts:" | grep -q "待添加=0 待更新=0 待删除=0"; do
  n=$((n+1)); [ $n -le 10 ] || fail "rounds do not converge"
  MS_MAX_SONGS=3 $T "$R" $GUID apply > $W/6.txt 2>&1 || { cat $W/6.txt; fail "round $n"; }
  $VER "$R" $GUID > $W/6v.txt || { cat $W/6v.txt; fail "verify round $n"; }
  grep -q "signatures: OK" $W/6v.txt || fail "sig round $n"
  echo "   round $n: $(grep -ao '^msg: .*' $W/6.txt | tail -1)"
done
[ $n -ge 3 ] || fail "expected several rounds, got $n"
diff <(grep -E "^items=" $W/1v.txt) <(grep -E "^items=" $W/6v.txt) || fail "rounds end differently from one sync"

echo "== 7. a deferred update keeps the old version until its round"
python3 -c "
import sys; t=b'TAG'+b'R Title'.ljust(30,b'\0')+b'R Artist'.ljust(30,b'\0')+b'R Album'.ljust(30,b'\0')+b'2001'+b'\0'*28+b'\0\x05\x0c'
open(sys.argv[1],'ab').write(t)" "$R/Music/c_v1.mp3"
cp "$ORIG/Music/c_v1.mp3" "$R/Music/z_new.mp3"
python3 -c "
import sys; t=b'TAG'+b'Z New'.ljust(30,b'\0')+b'Z Artist'.ljust(30,b'\0')+b'Z Album'.ljust(30,b'\0')+b'2002'+b'\0'*28+b'\0\x05\x0c'
open(sys.argv[1],'ab').write(t)" "$R/Music/z_new.mp3"
$T "$R" $GUID plan > $W/7p.txt
grep -q "待添加=1 待更新=1" $W/7p.txt || { grep counts $W/7p.txt; fail "plan 7"; }
before=$(grep -E "^items=" $W/6v.txt)
MS_MAX_SONGS=1 $T "$R" $GUID apply > $W/7.txt 2>&1 || { cat $W/7.txt; fail apply7; }
$VER "$R" $GUID > $W/7v.txt || fail verify7
$T "$R" $GUID plan > $W/7q.txt
grep -q "待添加=0 待更新=1\|待添加=1 待更新=0" $W/7q.txt || { grep counts $W/7q.txt; fail "one of the two left"; }
MS_MAX_SONGS=1 $T "$R" $GUID apply > $W/7b.txt 2>&1 || fail apply7b
$VER "$R" $GUID > $W/7w.txt || fail verify7b
grep -q "signatures: OK" $W/7w.txt || fail sig7
$T "$R" $GUID plan | grep "^counts:" | grep -q "待添加=0 待更新=0 待删除=0" || fail "work left after 7"
grep -q "c_v1.mp3 | R Title - R Artist" $W/7b.txt $W/7.txt || fail "update not applied"
echo "ALL OK"
