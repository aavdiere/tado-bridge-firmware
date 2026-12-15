#!/usr/bin/env python3
"""Follow one paired device's CSL exchanges on one channel from demod CSVs.

Receive-only analysis of demod.py CSVs (segments written by segcap.py; keep
captures and CSVs outside git). For each CRC-OK frame on --ch it lists:
  - every Enhanced ACK (payload 42ee...): sender, seq, CSL phase and period
    (bytes 21-22 and 23-24, little-endian, units of 320 us; 3125 = 1 s);
  - every unicast Data frame, with the Enhanced ACK that answers it (same
    seq, from the destination, within --ack-ms) and its turnaround;
  - every wake-up train (wake-ups less than --train-gap-ms apart): start,
    end, count, first and last rendezvous value;
  - per device uplink: uplink end -> our ACK -> next train start -> next
    Data to that device -> its ACK.

Times are stream seconds (segment k starts at k * --seg-s) and UTC from
<prefix>.times.csv: UTC = stream time + min(host_time - offset/2/fs), i.e.
the earliest host arrival; good to the USB buffering (a few to tens of ms).
Intervals between frames come from demod.py's sync fits (576 kS/s at
fs 2.88 MS/s, decim 5; sub-us precision, docs/bench-radio.md).

  python3 -I tools/sdr/csltrack.py --dir ~/ib01-captures/<run> --ch 16
"""
import argparse
import csv
import datetime
import glob
import os

ap = argparse.ArgumentParser()
ap.add_argument("--dir", required=True)
ap.add_argument("--prefix", default="seg")
ap.add_argument("--fs", type=float, default=2.88e6)
ap.add_argument("--seg-s", type=float, default=60.0)
ap.add_argument("--ch", default="16")
ap.add_argument("--ack-ms", type=float, default=10.0)
ap.add_argument("--train-gap-ms", type=float, default=25.0)
ap.add_argument("--quick-s", type=float, default=0.3, help="answer counts as quick within this")
a = ap.parse_args()

P = os.path.join(os.path.expanduser(a.dir), a.prefix)
t0 = None
with open(P + ".times.csv") as f:
    for r in csv.DictReader(f):
        v = float(r["host_time"]) - int(r["byte_offset"]) / 2 / a.fs
        t0 = v if t0 is None else min(t0, v)


def utc(t):
    return datetime.datetime.fromtimestamp(t0 + t, datetime.timezone.utc).strftime("%H:%M:%S.%f")[:-3]


fr = []
for path in sorted(glob.glob(P + "_[0-9][0-9][0-9].csv")):
    k = int(path[-7:-4])
    with open(path) as f:
        for r in csv.DictReader(f):
            if r["ch"] != a.ch or r["crc_ok"] != "True":
                continue
            r["T"] = k * a.seg_s + float(r["t_pre"])
            r["E"] = k * a.seg_s + float(r["t_end"])
            r["S"] = k * a.seg_s + float(r["t_sync"])
            fr.append(r)
fr.sort(key=lambda r: r["T"])

acks, data, wakes = [], [], []
for r in fr:
    p = r["payload"]
    if p.startswith("42ee") and len(p) >= 50:
        b = bytes.fromhex(p)
        r["phase"] = b[21] | b[22] << 8
        r["period"] = b[23] | b[24] << 8
        r["aseq"] = b[2]
        r["adst"] = b[3:11].hex()
        r["asrc"] = b[11:19].hex()
        acks.append(r)
    elif r["type"] == "data":
        data.append(r)
    elif r["type"] == "wake-up":
        wakes.append(r)

trains = []
for w in wakes:
    if trains and (w["T"] - trains[-1][-1]["E"]) * 1e3 < a.train_gap_ms:
        trains[-1].append(w)
    else:
        trains.append([w])

names = {}
devs = sorted({d["src"] for d in data} | {d["dst"] for d in data} | {k["asrc"] for k in acks})
print("addresses on ch %s:" % a.ch)
for x in devs:
    up = sum(1 for d in data if d["src"] == x)
    down = sum(1 for d in data if d["dst"] == x)
    print("  %s data sent %d, received %d, eacks sent %d" % (x, up, down, sum(1 for k in acks if k["asrc"] == x)))

print("\nEnhanced ACKs (UTC, stream s, sender, seq, phase units/ms, period units/ms, answers):")
for k in acks:
    ans = [d for d in data if d["seq"] and int(d["seq"]) == k["aseq"] and 0 <= (k["T"] - d["E"]) * 1e3 < a.ack_ms]
    gap = ("data len %s from %s, turnaround %.1f us" % (ans[-1]["len"], ans[-1]["src"][:6], (k["T"] - ans[-1]["E"]) * 1e6)) if ans else "no data seen"
    print("  %s %9.4f %s seq %3d phase %5d (%7.2f ms) period %5d (%7.1f ms)  %s"
          % (utc(k["T"]), k["T"], k["asrc"][:6], k["aseq"], k["phase"], k["phase"] * 0.32, k["period"], k["period"] * 0.32, gap))

print("\nwake-up trains (UTC, start, end, n, first/last extra, next data):")
for tr in trains:
    nxt = [d for d in data if 0 <= d["T"] - tr[-1]["E"] < 0.05]
    nd = ("data len %s to %s after %.2f ms" % (nxt[0]["len"], nxt[0]["dst"][:6], (nxt[0]["T"] - tr[-1]["E"]) * 1e3)) if nxt else "no data"
    print("  %s %9.4f-%9.4f n %3d  %s .. %s  %s" % (utc(tr[0]["T"]), tr[0]["T"], tr[-1]["E"], len(tr), tr[0]["extra"], tr[-1]["extra"], nd))

print("\nuplinks to the coordinator and what followed (ms after the uplink's end):")
for d in data:
    has_ack = [k for k in acks if k["asrc"] == d["dst"] and k["aseq"] == int(d["seq"]) and 0 <= (k["T"] - d["E"]) * 1e3 < a.ack_ms]
    tr = [t for t in trains if t[0]["T"] > d["E"]]
    tr = tr[0] if tr else None
    dn = [x for x in data if x["dst"] == d["src"] and x["T"] > d["E"]]
    dn = dn[0] if dn else None
    dack = None
    if dn:
        dk = [k for k in acks if k["asrc"] == d["src"] and k["aseq"] == int(dn["seq"]) and 0 <= (k["T"] - dn["E"]) * 1e3 < a.ack_ms]
        dack = dk[0] if dk else None
    nxt_up = [x for x in data if x["src"] == d["src"] and x["T"] > d["E"]]
    print("  %s %9.4f %s->%s len %3s seq %3s ack %s | train %s | data %s | dev ack %s%s"
          % (utc(d["T"]), d["T"], d["src"][:6], d["dst"][:6], d["len"], d["seq"],
             ("%.0f us" % ((has_ack[0]["T"] - d["E"]) * 1e6)) if has_ack else "NONE",
             ("%+.1f ms (n %d)" % ((tr[0]["T"] - d["E"]) * 1e3, len(tr))) if tr else "-",
             ("%+.1f ms len %s" % ((dn["T"] - d["E"]) * 1e3, dn["len"])) if dn else "-",
             ("per %d ph %d" % (dack["period"], dack["phase"])) if dack else "-",
             "" if (dn and dn["T"] - d["E"] < a.quick_s) else "  [no data within %.1f s]" % a.quick_s))
