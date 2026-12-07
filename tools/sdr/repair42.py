#!/usr/bin/env python3
"""Timeline of a re-pair (#42): the d/pair trains against the spare's CSL grid.

Receive-only, offline. Input: a demod.py --csv file of the test channel
(plain rtl_sdr capture, or the A file of a hopcap.py run together with its
run.segments.csv). Optional: the timedcap.py times.csv for UTC, and the RTT
log of the bridge (with --rtt-from, the first line to read) to put the RTT
events on the capture's time base.

It finds the spare as the sender of a Beacon Request that an Enhanced Beacon
answers (to that sender), the bridge as the beacon's sender, and the d/pair
as the first unicast downlink to the spare after the first such beacon; all
attempts with that MAC seq up to the spare's Enhanced ACK are listed. For each
wake-up train it gives the count, the first and last frame times, the
rendezvous each wake-up implies (wake-up end + rdv x 320 us, against the Data
frame's preamble start) and, for a short (anchored) train, its centre, which
is the sample the bridge's anchor predicted.

The spare's CSL grid is taken from the CSL phase of each of its Enhanced
ACKs: sample = ACK end - phase x 320 us, modulo the 1 s period, the rule of
csl_anchor_store() (src/csl.c). Each train and each spare frame is then given
as an offset to the nearest sample of the grid from the d/pair ACK.

Timing resolution: frame times are demod.py sync fits at 600 kS/s (1.667 us
per sample); the CSL phase is in 320 us units, so a grid point is known to
+-160 us plus the device's convention for the instant the phase refers to
(ACK start or end, 5.9 ms apart; this uses the end, as the bridge does). RTT
't' values are whole ms, mapped by a line through the spare's ACKs by seq.

    python3 -I tools/sdr/repair42.py --csv r3.ch16.frames.csv \\
        [--times r3.cu8.times.csv] [--segments run.segments.csv] \\
        [--rtt t2.rtt.log --rtt-from 1548]

Addresses are never printed: senders show as bridge / spare / other.
Keep the output in ~/ib01-captures/.
"""
import argparse
import csv
import os
import re
import sys
import time

sys.dont_write_bytecode = True

UNIT = 320e-6
PERIOD = 1.0
GUARD0, GUARD_PPM = 40e-3, 30e-6


def utc(t):
    return time.strftime("%H:%M:%S", time.gmtime(t)) + f".{int((t % 1) * 1000):03d}"


def wrap(x):
    """x modulo the period, into -0.5..0.5 s."""
    return (x + PERIOD / 2) % PERIOD - PERIOD / 2


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--csv", required=True)
    ap.add_argument("--times")
    ap.add_argument("--segments", help="hopcap run.segments.csv: map A-file time to stream time")
    ap.add_argument("--rtt")
    ap.add_argument("--rtt-from", type=int, default=1)
    ap.add_argument("--fs", type=float, default=2.4e6)
    ap.add_argument("--after", type=float, default=0.0, help="ignore frames before this time (s)")
    a = ap.parse_args()
    ex = os.path.expanduser

    seg = []
    if a.segments:
        with open(ex(a.segments)) as f:
            for r in csv.DictReader(f):
                if r["tag"] == "A":
                    seg.append((int(r["file_sample0"]), int(r["stream_sample0"])))
        seg.sort()

    def stream(tf):
        if not seg:
            return tf
        s = tf * a.fs
        f0, s0 = max((x for x in seg if x[0] <= s), default=seg[0])
        return (s0 + s - f0) / a.fs

    host = None
    if a.times:
        tb, th = [], []
        with open(ex(a.times)) as f:
            for r in csv.DictReader(f):
                tb.append(int(r["byte_offset"]) / 2 / a.fs)
                th.append(float(r["host_time"]))
        n = len(tb)
        mx, my = sum(tb) / n, sum(th) / n
        sl = sum((x - mx) * (y - my) for x, y in zip(tb, th)) / sum((x - mx) ** 2 for x in tb)
        res = sorted(y - (my + sl * (x - mx)) for x, y in zip(tb, th))
        ic = my - sl * mx + res[int(0.01 * (n - 1))]
        host = lambda t: ic + sl * t  # noqa: E731

    def when(t):
        return f"{t:9.4f}" + (f" ({utc(host(t))})" if host else "")

    rows = []
    with open(ex(a.csv)) as f:
        for r in csv.DictReader(f):
            if r["ch"] != "16":
                continue
            for k in ("t_pre", "t_sync", "t_end", "rssi_dbfs", "off_hz"):
                r[k] = float(r[k])
            for k in ("t_pre", "t_sync", "t_end"):
                r[k] = stream(r[k])
            r["crc_ok"] = r["crc_ok"] == "True"
            r["seq"] = int(r["seq"]) if r["seq"] not in ("", "None") else None
            r["len"] = int(r["len"])
            if r["t_pre"] >= a.after:
                rows.append(r)
    rows.sort(key=lambda r: r["t_pre"])
    ok = [r for r in rows if r["crc_ok"]]

    # spare and bridge from the first answered Beacon Request
    spare = bridge = None
    first_req = None
    for p, b in zip(ok, ok[1:]):
        if p["type"] == "beacon-req" and b["type"] == "enh-beacon" and b["dst"] == p["src"] \
                and b["t_pre"] - p["t_end"] < 0.01:
            spare, bridge = p["src"], b["src"]
            break
    if not spare:
        print("no answered Beacon Request")
        return 1
    reqs = [r for r in ok if r["type"] == "beacon-req" and r["src"] == spare]
    first_req = reqs[0]

    def who(r):
        if r["type"] == "wake-up":
            return "bridge"
        if r["src"] == spare:
            return "spare"
        if r["src"] and (r["src"][:10] == bridge[:10]
                         or (r["type"] == "enh-beacon" and r["src"][:6] == bridge[:6])):
            return "bridge"
        return "other"

    def to(r):
        if r["type"] == "wake-up":
            return "spare" if r["dst"] == short else ("ffff" if r["dst"] == "ffff" else "other")
        if not r["dst"]:
            return ""
        if r["dst"] == spare or r["dst"][:6] == spare[:6]:
            return "spare"
        if r["dst"][:10] == bridge[:10]:
            return "bridge"
        return "ffff" if set(r["dst"]) == {"f"} else "other"

    # trains: wake-ups chained < 10 ms, then the frame 0.4 ms later
    trains = []
    i = 0
    while i < len(ok):
        if ok[i]["type"] != "wake-up":
            i += 1
            continue
        j = i
        while j + 1 < len(ok) and ok[j + 1]["type"] == "wake-up" and ok[j + 1]["t_pre"] - ok[j]["t_end"] < 0.01:
            j += 1
        d = ok[j + 1] if j + 1 < len(ok) and ok[j + 1]["t_pre"] - ok[j]["t_end"] < 0.02 else None
        trains.append(dict(w=ok[i:j + 1], d=d))
        i = j + 1
    uni = [t for t in trains if t["d"] and t["d"]["type"] in ("data", "data+pend")]
    short = None
    for t in uni:
        if t["d"]["dst"] == spare:
            short = t["w"][0]["dst"]
            bridge = t["d"]["src"]   # a beacon's source is partly ciphertext
            break

    # d/pair: first unicast downlink to the spare after the first beacon to it
    beac = [r for r in ok if r["type"] == "enh-beacon" and r["dst"] == spare]
    t0 = beac[0]["t_end"] if beac else first_req["t_pre"]
    dp = [t for t in uni if t["d"]["dst"] == spare and t["d"]["t_pre"] > t0]
    if not dp:
        print("no downlink to the spare after the beacon")
        return 1
    seq = dp[0]["d"]["seq"]
    atts = []
    acked = None
    for t in dp:
        if t["d"]["seq"] != seq:
            break
        nx = [r for r in ok if t["d"]["t_end"] < r["t_pre"] < t["d"]["t_end"] + 0.03]
        ack = [r for r in nx if r["type"] == "enh-ack" and r["src"] == spare and r["seq"] == seq]
        atts.append((t, ack[0] if ack else None, nx))
        if ack:
            acked = ack[0]
            break

    # the spare's grid from each of its ACKs
    sacks = [r for r in ok if r["type"] == "enh-ack" and r["src"] == spare]

    def grid_of(r):
        ph = int(r["extra"].split("=")[1])
        return r["t_end"] - ph * UNIT, ph
    print(f"spare's Enhanced ACKs and the CSL sample each implies (ACK end - phase x 320 us):")
    ref = grid_of(acked)[0] if acked else None
    for r in sacks:
        s, ph = grid_of(r)
        rel = f", {wrap(s - ref) * 1e3:+7.2f} ms against the d/pair ACK's grid" if ref is not None else ""
        print(f"  seq {r['seq']:02x} ACK end {when(r['t_end'])} phase {ph:4d} -> sample {s:9.4f}{rel}")

    def gtxt(t):
        return f"{wrap(t - ref) * 1e3:+8.1f} ms" if ref is not None else "n/a"

    # a full (1 s) train is this much longer than 1 s: start latency + last frame
    fulls = [t["w"][-1]["t_end"] - t["w"][0]["t_pre"] for t in trains if len(t["w"]) > 200]
    overhead = (sorted(fulls)[len(fulls) // 2] - PERIOD) if fulls else 0.0
    print(f"\nfull trains: first wake-up start to last wake-up end exceeds 1 s by {overhead * 1e3:.1f} ms "
          f"(median of {len(fulls)}); taken off a short train's length for its guard")

    # timeline
    t_end = (acked["t_end"] if acked else atts[-1][0]["d"]["t_end"]) + 0.05
    print(f"\ntimeline from the spare's first Beacon Request to the d/pair ACK (seq {seq:02x}); "
          f"'grid' = offset to the nearest sample of the spare's grid from the d/pair ACK:")
    tr_by_first = {id(t["w"][0]): t for t in trains}
    k = 0
    for r in rows:
        if r["t_pre"] < first_req["t_pre"] - 0.001 or r["t_pre"] > t_end:
            continue
        if r["type"] == "wake-up" and r["crc_ok"]:
            t = tr_by_first.get(id(r))
            if not t:
                continue
            w = t["w"]
            rdv = [int(x["extra"][4:]) for x in w]
            d = t["d"]
            span = w[-1]["t_end"] - w[0]["t_pre"]
            line = (f"  {when(w[0]['t_pre'])}  bridge wake-up train x{len(w)} to {to(w[0])}, "
                    f"{w[0]['t_pre']:.4f}-{w[-1]['t_end']:.4f} ({span * 1e3:.1f} ms), rdv {rdv[0]}..{rdv[-1]}")
            if d:
                imp = [x["t_end"] + int(x["extra"][4:]) * UNIT - d["t_pre"] for x in w]
                line += (f"; rendezvous implied {w[0]['t_end'] + rdv[0] * UNIT:.4f}, "
                         f"vs the frame's preamble {min(imp) * 1e3:+.2f}..{max(imp) * 1e3:+.2f} ms")
            if len(w) < 200:
                c = (w[0]["t_pre"] + w[-1]["t_end"]) / 2
                g = (span - overhead) / 2
                line += (f"\n{'':14}short train: centre (predicted sample) {c:.4f}, grid {gtxt(c)}; "
                         f"half-length {g * 1e3:.1f} ms -> anchor age {(g - GUARD0) / GUARD_PPM:.0f} s; "
                         f"train edges vs grid {gtxt(w[0]['t_pre'])} .. {gtxt(w[-1]['t_end'])}")
            else:
                if ref is not None:
                    smp = w[0]["t_pre"] + (ref - w[0]["t_pre"]) % PERIOD
                    hit = min(w, key=lambda x: abs(x["t_pre"] - smp))
                    line += (f"\n{'':14}full train: the grid's sample {smp:.4f} falls {(smp - w[0]['t_pre']) * 1e3:.1f} ms "
                             f"after its start; nearest wake-up rdv {hit['extra'][4:]}")
            print(line)
            continue
        if r["type"] == "wake-up":
            continue
        if not r["crc_ok"]:
            if r["rssi_dbfs"] > -50:
                print(f"  {when(r['t_pre'])}  CRC-bad frame len {r['len']} {r['rssi_dbfs']:.1f} dBFS")
            continue
        s = who(r)
        extra = f" {r['extra']}" if r["type"] == "enh-ack" else ""
        dur = (r["t_end"] - r["t_pre"]) * 1e3
        line = (f"  {when(r['t_pre'])}  {s:6} {r['type']:10} len {r['len']:3d} seq {r['seq']:02x} to {to(r)}"
                f"{extra}, {dur:.2f} ms, {r['rssi_dbfs']:.1f} dBFS, grid {gtxt(r['t_pre'])}")
        print(line)
    for n_, (t, ack, nx) in enumerate(atts, 1):
        d = t["d"]
        res = (f"ACK after {(ack['t_pre'] - d['t_end']) * 1e6:.1f} us" if ack
               else "no ACK" + ("; other frames in 30 ms: " + ", ".join(f"{who(r)} {r['type']}" for r in nx) if nx else ""))
        print(f"  attempt {n_}: {len(t['w'])} wake-ups, Data len {d['len']} at {d['t_pre']:.4f}: {res}")

    # later anchored trains to the spare against the grid (does the grid hold?)
    print("\nlater trains to the spare (after the d/pair ACK), centre vs grid:")
    for t in uni:
        if acked and t["d"]["dst"] == spare and t["w"][0]["t_pre"] > acked["t_end"] and len(t["w"]) < 200:
            w = t["w"]
            c = (w[0]["t_pre"] + w[-1]["t_end"]) / 2
            print(f"  seq {t['d']['seq']:02x} x{len(w)} centre {c:.4f} grid {gtxt(c)}")

    if a.rtt and acked:
        lines = open(ex(a.rtt), errors="replace").read().splitlines()[a.rtt_from - 1:]
        rx = []
        for ln in lines:
            m = re.search(r"rx: t (\d+) len (\d+) crc ok .* hdr (\w\w) (\w\w) (\w\w): (.*)$", ln)
            if m:
                rx.append(dict(t=int(m.group(1)) / 1e3, len=int(m.group(2)), fcf=m.group(3) + m.group(4),
                               seq=int(m.group(5), 16), what=m.group(6)))
        pairs = [(s["t_end"], x["t"]) for x in rx if x["fcf"] == "42ee" for s in sacks if s["seq"] == x["seq"]]
        pairs = [p for p in pairs if abs((p[1] - p[0]) - (pairs[0][1] - pairs[0][0])) < 0.5]
        off = sorted(p[1] - p[0] for p in pairs)[len(pairs) // 2]
        cap = lambda tr: tr - off  # noqa: E731  (over seconds the clocks agree to ppm)
        print(f"\nRTT on the capture's time base: {len(pairs)} spare ACKs matched by seq, "
              f"RTT - capture = {off:.3f} s (spread {(max(p[1] - p[0] for p in pairs) - min(p[1] - p[0] for p in pairs)) * 1e3:.1f} ms; "
              f"rx t is whole ms, logged after the frame)")
        for x in rx:
            if first_req["t_pre"] - 1 < cap(x["t"]) < t_end + 1:
                print(f"  RTT rx t {x['t']:.3f} -> {cap(x['t']):9.4f}: len {x['len']} {x['fcf']} seq {x['seq']:02x}: {x['what'][:60]}")
        print("  last spare ACK before the window in the RTT (the stale anchor's refresh):")
        prev = [ln for ln in open(ex(a.rtt), errors="replace").read().splitlines()[:a.rtt_from - 1]
                if " hdr 42 ee " in ln and "ack for our frame" in ln]
        if prev:
            m = re.search(r"rx: t (\d+)", prev[-1])
            tr = int(m.group(1)) / 1e3
            print(f"    RTT t {tr:.3f} -> capture {cap(tr):.3f} s")
    return 0


if __name__ == "__main__":
    sys.exit(main())
