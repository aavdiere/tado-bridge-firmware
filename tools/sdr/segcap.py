#!/usr/bin/env python3
"""Write rtl_sdr's stdout to fixed-length segment files, with host times.

Receive-only. Like timedcap.py, but cuts the stream into segments of
--seg-s seconds (exact in samples), so a long watch can be decoded while it
runs. Usage (captures outside git):

  rtl_sdr -f 867323950 -s 2880000 -g 8.7 - | python3 -I tools/sdr/segcap.py \\
      --out ~/ib01-captures/<run>/seg --fs 2880000 --seg-s 300 --seconds 4500

Writes <out>_NNN.cu8 (NNN from 000), <out>.times.csv with
"host_time,byte_offset" (stream bytes, about every 0.1 s; a row's time is when
the chunk ending at that offset reached the host, good to the USB buffering,
a few ms to tens of ms), and <out>.done with the name of each finished segment.
A stream byte offset b is sample b/2; segment k starts at sample k*fs*seg_s.
Stops after --seconds of samples, on EOF, or when --stopfile exists.
"""
import argparse
import os
import sys
import time

ap = argparse.ArgumentParser()
ap.add_argument("--out", required=True)
ap.add_argument("--fs", type=float, default=2.88e6)
ap.add_argument("--seg-s", type=float, default=300.0)
ap.add_argument("--seconds", type=float, default=4500.0)
ap.add_argument("--stopfile", default=None)
a = ap.parse_args()

seg_bytes = int(round(a.fs * a.seg_s)) * 2
limit = int(round(a.fs * a.seconds)) * 2
src = sys.stdin.buffer
tlog = open(a.out + ".times.csv", "w", buffering=1)
tlog.write("host_time,byte_offset\n")
done = open(a.out + ".done", "a", buffering=1)
off = 0
k = 0
f = open("%s_%03d.cu8" % (a.out, k), "wb")
left = seg_bytes
last = 0.0
while off < limit:
    d = src.read(262144)
    if not d:
        break
    d = d[: limit - off]
    now = time.time()
    p = 0
    while p < len(d):
        n = min(left, len(d) - p)
        f.write(d[p:p + n])
        p += n
        left -= n
        if left == 0:
            f.close()
            done.write(os.path.basename(f.name) + "\n")
            k += 1
            f = open("%s_%03d.cu8" % (a.out, k), "wb")
            left = seg_bytes
    off += len(d)
    if now - last >= 0.1:
        tlog.write("%.6f,%d\n" % (now, off))
        last = now
    if a.stopfile and os.path.exists(a.stopfile):
        break
tlog.write("%.6f,%d\n" % (time.time(), off))
f.close()
if left < seg_bytes:
    done.write(os.path.basename(f.name) + "\n")
else:
    os.remove(f.name)
print("segcap: %d bytes, %.1f s of samples, %d segments" % (off, off / 2 / a.fs, k + (left < seg_bytes)),
      file=sys.stderr)
