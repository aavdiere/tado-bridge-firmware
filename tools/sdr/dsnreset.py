#!/usr/bin/env python3
"""Offline: our MAC seq to one device, its Enhanced ACKs, its retries (#63).

Reads the per-segment CSVs that tools/sdr/watch26.py has written next to a
segcap.py capture (demod.py output, nothing is demodulated here) and lists,
for channel 16, every CRC-OK frame that is not a wake-up, plus one line per
wake-up train: UTC, sender and receiver ROLE (bridge, spare, other; no
address is printed), type, MAC seq, length, the Enhanced ACK's CSL phase,
gaps between frames, and for our broadcasts the clear low 16 bits of the
frame counter (mac_build_broadcast(), src/mac.c:268). For each Data frame
of ours it says whether an Enhanced ACK with the same seq from its
destination follows within 20 ms, and compares the clear parts of the
frames (header bytes, length) without printing them.

Roles come from config/local.cmake (gitignored), as in watch26.py.
Timing: demod.py sync fits at 576 kS/s (1.736 us per sample); frame start
is t_pre (preamble start) and t_end the end of the CRC; UTC from segcap's
host-time log, good to tens of ms.

    python3 -I tools/sdr/dsnreset.py --dir ~/ib01-captures/p10/s3-sdr \\
        --cmake config/local.cmake --from 16:44 --to 17:14
"""
import argparse
import csv
import datetime
import os
import re
import sys

sys.dont_write_bytecode = True
ap = argparse.ArgumentParser()
ap.add_argument("--dir", required=True)
ap.add_argument("--prefix", default="seg")
ap.add_argument("--cmake", required=True)
ap.add_argument("--fs", type=float, default=2.88e6)
ap.add_argument("--seg-s", type=float, default=300.0)
ap.add_argument("--from", dest="t_from", default="00:00")
ap.add_argument("--to", dest="t_to", default="23:59")
ap.add_argument("--trains", action="store_true", help="also print one line per wake-up train")
a = ap.parse_args()
D = os.path.expanduser(a.dir)
P = os.path.join(D, a.prefix)


def wire(txt, key):
    m = re.search(r'set\(\s*' + key + r'\s+"?([0-9A-Fa-f:\- ]+)"?\s*\)', txt)
    if m is None:
        return None
    e = re.sub(r"[: -]", "", m.group(1)).lower()
    return "".join(e[i:i + 2] for i in range(14, -2, -2))


txt = open(os.path.expanduser(a.cmake)).read()
BR, SP = wire(txt, "BRIDGE_EUI64"), wire(txt, "PAIR_TARGET_EUI64")
short = lambda w: w[2:4] + w[0:2] if w else None


def role(addr):
    if not addr:
        return "-"
    if addr in (BR, short(BR)):
        return "bridge"
    if SP and addr in (SP, short(SP)):
        return "spare"
    if addr in ("ffff",):
        return "bcast"
    if SP and len(addr) == 16 and addr[:10] == SP[:10]:
        return "spare"        # data src: 5 clear bytes + fixed suffix
    if len(addr) == 16 and addr[:10] == BR[:10]:
        return "bridge"
    return "other"


with open(P + ".times.csv") as f:
    r0 = next(csv.DictReader(f))
H0 = float(r0["host_time"]) - int(r0["byte_offset"]) / 2 / a.fs


def utc(t):
    return datetime.datetime.fromtimestamp(H0 + t, datetime.timezone.utc)


def hm(s):
    h, m = s.split(":")[:2]
    return int(h) * 60 + int(m)


rows = []
k = 0
while os.path.exists("%s_%03d.csv.ok" % (P, k)):
    with open("%s_%03d.csv" % (P, k)) as f:
        for r in csv.DictReader(f):
            if r["ch"] != "16" or r["crc_ok"] != "True":
                continue
            for x in ("t_pre", "t_sync", "t_end", "rssi_dbfs", "off_hz"):
                r[x] = float(r[x])
            off = k * a.seg_s
            r["T"], r["Tpre"], r["Tend"] = r["t_sync"] + off, r["t_pre"] + off, r["t_end"] + off
            r["by"] = bytes.fromhex(r["payload"])
            rows.append(r)
    k += 1
rows.sort(key=lambda r: r["T"])
u = lambda r: utc(r["T"])
lo, hi = hm(a.t_from), hm(a.t_to)
rows = [r for r in rows if lo <= u(r).hour * 60 + u(r).minute <= hi]
print(f"segments decoded: {k}; ch16 CRC-OK frames in window: {len(rows)}")

# wake-up trains: consecutive wake-ups with the same seq, gaps < 25 ms
trains, cur = [], []
for r in rows:
    if r["type"] != "wake-up":
        continue
    if cur and (r["T"] - cur[-1]["T"] > 0.025 or r["seq"] != cur[-1]["seq"]):
        trains.append(cur)
        cur = []
    cur.append(r)
if cur:
    trains.append(cur)

ref = {}   # clear-part fingerprints of our data frames, by length
events = [("train", g[0]["T"], g) for g in trains] + [("f", r["T"], r) for r in rows if r["type"] != "wake-up"]
events.sort(key=lambda e: e[1])
prev_end = None
for kind, t, x in events:
    if kind == "train":
        if not a.trains:
            continue
        g = x
        st = [(g[i + 1]["T"] - g[i]["T"]) * 1e6 for i in range(len(g) - 1)]
        st = [s / max(1, round(s / 4020.0)) for s in st]
        med = sorted(st)[len(st) // 2] if st else 0
        print(f"{utc(g[0]['T']).strftime('%H:%M:%S.%f')[:-3]}  train  seq {int(g[0]['seq']):02x} to {role(g[0]['dst']):6s} "
              f"{len(g):3d} wake-ups CRC-OK, last {g[-1]['extra']}, step {med:6.1f} us")
        prev_end = g[-1]["Tend"]
        continue
    r = x
    by = r["by"]
    seq = int(r["seq"]) if r["seq"] not in ("", "None") else -1
    gap = (r["Tpre"] - prev_end) * 1e3 if prev_end is not None else float("nan")
    line = (f"{u(r).strftime('%H:%M:%S.%f')[:-3]}  {r['type']:9s} seq {seq:02x} {role(r['src']):6s}->{role(r['dst']):6s} "
            f"len {int(r['len']):3d}  gap {gap:8.2f} ms  rssi {r['rssi_dbfs']:6.1f} dBFS off {r['off_hz']:+6.0f} Hz")
    if r["type"] == "enh-ack":
        line += f"  {r['extra']}  ie {by[19:21].hex()}/{by[23:27].hex()}"
    if r["type"] in ("bcast", "bcast+pend"):
        line += f"  secctl {by[13]:02x} counter-low {by[14] | by[15] << 8}"
    if r["type"] in ("data", "data+pend") and role(r["src"]) == "bridge":
        # header bytes 0-15 clear: FCF(2) seq dst(8) src(5); compare all but seq
        fp = (by[0:2] + by[3:16]).hex()
        line += f"  fcf {by[0]:02x}{by[1]:02x} hdr-same-as-first {'yes' if ref.setdefault(len(by), fp) == fp else 'NO'}"
        ack = [q for q in rows if q["type"] == "enh-ack" and 0 <= q["Tpre"] - r["Tend"] < 0.02]
        if ack:
            q = ack[0]
            ok = int(q["seq"]) == seq and role(q["src"]) == role(r["dst"]) and role(q["dst"]) == "bridge"
            line += f"  ACK {'match' if ok else 'MISMATCH'} start {(q['Tpre'] - r['Tend']) * 1e3:.3f} ms after our end"
        else:
            line += "  NO ACK within 20 ms"
    print(line)
    prev_end = r["Tend"]
