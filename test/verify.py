import sys, os, sqlite3, zlib
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "../../tools"))
import ipod_import as ii
vol, guid = sys.argv[1], bytes.fromhex(sys.argv[2])
ld = ii.lib_dir(vol)
print("signatures:", ii.verify_device(vol, guid) or "OK")
for f in ["Library.itdb", "Locations.itdb", "Dynamic.itdb", "Extras.itdb"]:
    c = sqlite3.connect(os.path.join(ld, f))
    print(f, c.execute("PRAGMA integrity_check").fetchone()[0])
c = sqlite3.connect(os.path.join(ld, "Library.itdb"))
c.execute("ATTACH ? AS loc", (os.path.join(ld, "Locations.itdb"),))
c.execute("ATTACH ? AS dyn", (os.path.join(ld, "Dynamic.itdb"),))
n = c.execute("SELECT COUNT(*) FROM item").fetchone()[0]
nl = c.execute("SELECT COUNT(*) FROM loc.location").fetchone()[0]
nd = c.execute("SELECT COUNT(*) FROM dyn.item_stats").fetchone()[0]
cdb = ii.CdbEditor(open(ii.cdb_path(vol), "rb").read())
def count(ch, tag):
    return (ch.tag == tag) + sum(count(k, tag) for k in (ch.kids or []))
mhit = sum(count(s, b"mhit") for s in cdb.sections)
print(f"items={n} locations={nl} item_stats={nd} cdb_mhit={mhit}")
missing = [l for (l,) in c.execute("SELECT location FROM loc.location")
           if not os.path.exists(os.path.join(vol, "iPod_Control", "Music", l))]
print("missing files:", len(missing), missing[:5])
print("orphans:", c.execute("SELECT COUNT(*) FROM item WHERE pid NOT IN (SELECT item_pid FROM loc.location)").fetchone()[0])
for line in open(os.path.join(vol, "Music/MISC/synced.tsv"), encoding="utf-8", errors="surrogateescape"):
    if line.startswith("#") or line.count("\t") < 3: continue
    pid = int(line.split("\t")[0], 16)
    if pid >= 1 << 63: pid -= 1 << 64
    r = c.execute("""SELECT title, artist, album, total_time_ms, media_kind, title_order, artist_order,
        album_order, track_number, year, physical_order FROM item WHERE pid=?""", (pid,)).fetchone()
    print("  ", line.split("\t")[3].strip(), "->", r)
try:
    print("noop_check (changed rows, order diffs):", ii.noop_check(ld))
except Exception as e:
    print("noop_check failed:", e)
