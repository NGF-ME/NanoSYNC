#!/usr/bin/env python3
"""Stage a NanoSYNC release in packages/ (run `make dist`, not this directly).

    packages/NanoSYNC-<ver>/
        Apps/MusicSync.nanoapp/         the app, with its CJK font (cjk16.bin)
        LICENSE, NOTICE, THIRD_PARTY_LICENSES.md, README.md
    packages/NanoSYNC-<ver>.zip

The app folder is made by NanoApps' packager, through NanoNET's tools/dist.py.
The font is NanoNCM's assets/build/cjk16.bin (Droid Sans Fallback, 16 px).
"""
import os, shutil, sys, zipfile
from pathlib import Path

HERE = Path(__file__).resolve().parent.parent                  # NanoSYNC/
ROOT = HERE.parent                                              # nano7/
NANONET = Path(os.environ.get('NANONET', ROOT / 'NanoNET')).resolve()
FONT = Path(os.environ.get('FONT', ROOT / 'NanoNCM/assets/build/cjk16.bin'))
APP = HERE / 'apps/musicsync'
DOCS = ['LICENSE', 'NOTICE', 'THIRD_PARTY_LICENSES.md', 'README.md']
sys.path.insert(0, str(NANONET / 'tools'))
import dist as nanonet_dist                                     # NanoNET/tools/dist.py


def main():
    ver = (HERE / 'VERSION').read_text().strip()
    missing = [str(p) for p in (APP / 'build/musicsync.hbapp', FONT) if not p.exists()]
    if missing:
        sys.exit('build first (make): ' + ', '.join(missing))
    out = HERE / 'packages'
    stage = out / f'NanoSYNC-{ver}'
    if stage.exists():
        shutil.rmtree(stage)
    bundles = set()
    with zipfile.ZipFile(nanonet_dist.package(APP)) as z:
        for info in z.infolist():
            if not info.is_dir():
                dst = stage / 'Apps' / info.filename
                dst.parent.mkdir(parents=True, exist_ok=True)
                dst.write_bytes(z.read(info))
                bundles.add(Path(info.filename).parts[0])
    if bundles != {'MusicSync.nanoapp'}:
        sys.exit(f'unexpected app folder(s): {sorted(bundles)}')
    shutil.copyfile(FONT, stage / 'Apps/MusicSync.nanoapp/cjk16.bin')
    for doc in DOCS:
        shutil.copyfile(HERE / doc, stage / doc)
    archive = out / f'NanoSYNC-{ver}.zip'
    nanonet_dist.zipdir(archive, stage, out)
    for f in sorted(stage.rglob('*')):
        if f.is_file():
            print(f'{f.stat().st_size:>8}  {f.relative_to(out)}')
    print('zip:', archive)


if __name__ == '__main__':
    main()
