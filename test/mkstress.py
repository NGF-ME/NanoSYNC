#!/usr/bin/env python3
"""mkstress.py SRC.mp3 DST N — N copies of an MP3 with distinct ID3 tags (stress test)."""
import sys, os, struct, random
src, dst, n = sys.argv[1], sys.argv[2], int(sys.argv[3])
d = open(src, 'rb').read()
if d[:3] == b'ID3':
    sz = (d[6] << 21) | (d[7] << 14) | (d[8] << 7) | d[9]
    d = d[10 + sz:]
def frame(fid, text):
    b = b'\x01' + text.encode('utf-16')
    return fid.encode() + struct.pack('>I', len(b)) + b'\0\0' + b
def syncsafe(v):
    return bytes([(v >> 21) & 127, (v >> 14) & 127, (v >> 7) & 127, v & 127])
rnd = random.Random(7)
words = ['夜', '海', '风', 'Blue', 'Night', '星', 'Love', '雨', 'Road', '光', 'Dream', '城', 'Fire', '月']
os.makedirs(dst, exist_ok=True)
for i in range(n):
    title = ''.join(rnd.choice(words) for _ in range(3)) + f' {i:04d}'
    artist = f'歌手{i % 97}'
    album = f'专辑 {i % 211}'
    body = frame('TIT2', title) + frame('TPE1', artist) + frame('TALB', album) + frame('TRCK', str(i % 15 + 1))
    tag = b'ID3\x03\x00\x00' + syncsafe(len(body)) + body
    sub = os.path.join(dst, f'D{i % 20:02d}')
    os.makedirs(sub, exist_ok=True)
    open(os.path.join(sub, f'{i:04d}.mp3'), 'wb').write(tag + d)
