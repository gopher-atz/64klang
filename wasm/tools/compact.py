#!/usr/bin/env python3
"""compact.py <song.k64> <out.k64c>: the song pack with its event times stored compactly (js/k64.mjs expandK64 turns it back).

A 64klang song stores every event time as a 24-bit frame number in three byte planes. Most songs put their events on a
musical grid, so the compact form stores each time as a varint delta in grid rows. The grid is the coarsest of a 16th, a
32nd, a 16th triplet, a 64th and a 32nd triplet at the song's BPM on which every event lands exactly (after the engine's
frame quantisation); a song on no grid falls back to rows of one frame, which is still exact.

Layout (little endian): "K64C", u32 const1Offset, u32 const2Offset, u32 maxOffset, u32 patchBytes, u32 compactSongBytes,
the patch WORDs, then the song: f32 BPM, u32 length (samples), u32 frame size (samples), f32 row length (samples), per
stream u32 info, the row deltas (varint), the values, for note on the velocities; u32 0xffffffff.
Rows -> frames: floor(row * rowSamples / frameSize + 0.5). The expansion is checked byte for byte against the input here
(through node and js/k64.mjs), so a pack that does not round-trip is never written.
"""
import os, struct, subprocess, sys

src, dst = sys.argv[1:3]
d = open(src, 'rb').read()
assert d[:4] == b'K64S', 'not a K64S song pack'
c1, c2, mx, pb, sb = struct.unpack('<5I', d[4:24])
patch, song = d[24:24 + pb], d[24 + pb:24 + pb + sb]
bpm, ln, fr, n = struct.unpack('<fIII', song[:16])
assert song[16 + n:] == b'\xff\xff\xff\xff', 'song stream does not end in the terminator'
raw = bytearray(n); last = 0
for i, x in enumerate(song[16:16 + n]):       # undo the byte-wise delta coding
    last = (last + x) & 255; raw[i] = last

streams = []                                   # (info, frame times, values)
p = 0
while p < n:
    info = struct.unpack('<I', raw[p:p + 4])[0]; p += 4
    cnt, ty = info & 0xffff, (info >> 24) & 15
    ts = [raw[p + i] | raw[p + cnt + i] << 8 | raw[p + 2 * cnt + i] << 16 for i in range(cnt)]; p += 3 * cnt
    nv = cnt * (2 if ty == 1 else 1)
    streams.append((info, ts, bytes(raw[p:p + nv]))); p += nv

f32 = lambda x: struct.unpack('<f', struct.pack('<f', x))[0]
beat = 44100 * 60 / bpm
for row in [f32(beat / k) for k in (4, 8, 6, 16, 12)] + [float(fr)]:
    F = row / fr
    if all(int(int(t / F + .5) * F + .5) == t for _, ts, _ in streams for t in ts):
        break

out = bytearray(struct.pack('<fIIf', bpm, ln, fr, row))
for info, ts, vals in streams:
    out += struct.pack('<I', info); prev = 0
    for r in (int(t / F + .5) for t in ts):
        dl = r - prev; prev = r
        assert dl >= 0, 'event times out of order'
        while dl >= 128: out.append(dl & 127 | 128); dl >>= 7
        out.append(dl)
    out += vals
out += b'\xff\xff\xff\xff'
open(dst, 'wb').write(b'K64C' + struct.pack('<5I', c1, c2, mx, pb, len(out)) + patch + bytes(out))

k64 = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'js', 'k64.mjs')
js = ("import { expandK64 } from %r; import fs from 'node:fs';"
      "const a = fs.readFileSync(%r), b = expandK64(new Uint8Array(fs.readFileSync(%r)));"
      "if (Buffer.compare(a, Buffer.from(b.buffer, b.byteOffset, b.byteLength))) { console.error('expandK64 does not rebuild the pack'); process.exit(1); }"
      ) % (os.path.abspath(k64), os.path.abspath(src), os.path.abspath(dst))
r = subprocess.run(['node', '--input-type=module', '-e', js])
if r.returncode:
    os.remove(dst); sys.exit('compact.py: round trip failed, %s not written' % dst)
print('%s: %d bytes (song %d -> %d, rows of %.4g samples), round trip ok' % (dst, 24 + pb + len(out), sb, len(out), row))
