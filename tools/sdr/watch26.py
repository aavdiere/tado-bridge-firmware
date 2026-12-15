#!/usr/bin/env python3
"""Live watch: our frames on channel 16 and on the protected channel 26.

Receive-only, offline per segment. Follows a tools/sdr/segcap.py capture of
one view that holds both channels (fc 867.32395 MHz, midway, at 2.88 MS/s:
channel 16 at -1.0 MHz, channel 26 at +1.0 MHz), decodes each finished
segment with demod.py (--channels 16,26 --csv, CSVs next to the capture,
outside git) and rewrites a summary file after each segment and once a
minute. Prints no address; roles come from config/local.cmake (gitignored).

A CRC-OK frame counts as OURS when
  src is the bridge (BRIDGE_EUI64, long, or its short form), or
  it is a wake-up in a train of ours by its step: at least 5 CRC-OK wake-ups
  (same seq, gaps of missed wake-ups up to 25 ms bridged) spanning at least
  8 steps, the step from first to last wake-up within --step-us +-25 us and
  the median gap between consecutive CRC-OK wake-ups (or, with fewer than
  3 of those, of all gaps per whole step) within +-15 us, or a
  wake-up to the spare's short address, or a train followed within 20 ms by
  a frame of the bridge. Measured 2026-12-10 (P8.1 stage 4, P10 stage 3):
  our 162 trains 4049.7-4072.0 us first to last, gap medians 4051-4058 us;
  the stock coordinator's trains of 8 or more steps at most 4028.8 us, and
  none passes both tests. Its single gaps jitter 3956-4093 us, so a piece of
  5 wake-ups had a gap median of 4039 us (the false ALERT of P10 stage 3).
  PAN (0xABCD) and carrier offset do not separate the two: the stock
  coordinator on 26 sits within 1.5 kHz of the bridge's offset on 16.
Frames addressed TO the bridge, and frames at the bridge's carrier offset
(median of its own frames on 16, +-1.5 kHz) are listed for review, not
counted. A frame of ours on 26 within 20 us of a channel-16 frame and
25 dB or more weaker is the dongle's IQ image (channel 26 mirrors 16 about
fc) and listed, not alerted. Any other frame of ours on 26 writes a line
"ALERT CH26 <UTC>" to the summary, kept in every later rewrite, and appends
it to the file ALERT in --dir (created only then).

Channel 16 (#65): every Enhanced ACK of ours to a Data frame, gap from the
Data frame's CRC end to the ACK's preamble start (expected 226-234 us,
listed when outside 225-235 us); others' ACK gaps for reference; and every
group of our Data frames to the spare, with the wake-ups before it, a seq
jump (our MAC seq starts at random after a boot), the time since the
spare's first uplink we ACKed after a restart, and the spare's uplinks in
the next 10 s. A single frame 3.5-8 s after that first uplink is tagged as
a z/extui GET candidate (the bridge reads a member 5 s after first hearing
it in a boot, docs/radio-runtime.md, "z/extui read and write"); the
restart anchor is a heuristic, the bridge's RTT log decides.

Pairing (P10, any device): every CRC-OK frame on channel 16 whose source
address was not seen before on 16 in this watch (bridge and, if set, the
spare count as known) is listed once as a NEW SOURCE, with its first-segment
frame types, level, its frame count on channel 26 (a stock-network member
shows up there) and whether our beacon answered it. The summary shows a short
hash per address; the full addresses go only to joiners.csv in --dir.
An Enhanced Beacon is sealed from byte 16 on, so only the first 3 bytes of
its source are clear: a beacon counts as the bridge's when those 3 match.
Every enh-beacon of ours on 16 is paired with the last beacon request on 16
before it (within 50 ms): gap = request CRC end -> beacon preamble start,
accepted 2400-7400 us.

Timing: demod.py sync fits at 576 kS/s (decim 5, 1.736 us per sample),
well under 1 us; UTC from segcap's host-time log, good to tens of ms.

  python3 -I tools/sdr/watch26.py --dir ~/ib01-captures/p81/stage4-sdr \\
      --cmake config/local.cmake
  (P10 stage 3: --dir ~/ib01-captures/p10/s3-sdr)

Long runs (disk): --prune deletes a segment's raw .cu8 once it is decoded
(<seg>.csv.ok) and the next segment is analysed too (a train across the
boundary is then classified), unless the segment holds an ALERT frame (ours
on 26, not an image); segments with an IQ image of ours on 26 are kept up to
--keep-images of them. The CSVs stay. --min-free-gb G with --stopfile F:
when the capture's file system has less than G GB free, F is created (segcap
stops on it) and a DISK GUARD line goes into the summary. 2.88 MS/s cu8 is
5.76 MB/s, 1.73 GB per 300 s segment.
"""
import argparse
import collections
import csv
import datetime
import hashlib
import os
import re
import shutil
import subprocess
import sys
import time

sys.dont_write_bytecode = True
HERE = os.path.dirname(os.path.abspath(__file__))

ap = argparse.ArgumentParser()
ap.add_argument("--dir", required=True)
ap.add_argument("--prefix", default="seg")
ap.add_argument("--cmake", required=True)
ap.add_argument("--fc", type=float, default=867323950)
ap.add_argument("--fs", type=float, default=2.88e6)
ap.add_argument("--seg-s", type=float, default=300.0)
ap.add_argument("--step-us", type=float, default=4051.0)
ap.add_argument("--summary", default="summary.txt")
ap.add_argument("--prune", action="store_true")
ap.add_argument("--keep-images", type=int, default=3)
ap.add_argument("--min-free-gb", type=float, default=0.0)
ap.add_argument("--stopfile", default=None)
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
BR_S, SP_S = short(BR), short(SP)        # SP is None when PAIR_TARGET_EUI64 is not set
BR_ADDR = {BR, BR_S}


def host0():
    with open(P + ".times.csv") as f:
        r = next(csv.DictReader(f))
    return float(r["host_time"]) - int(r["byte_offset"]) / 2 / a.fs


def utc(t):
    try:
        h = host0()
    except Exception:
        return "?"
    return datetime.datetime.fromtimestamp(h + t, datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%S.%fZ")[:-4]


def load(k):
    rows = []
    with open("%s_%03d.csv" % (P, k)) as f:
        for r in csv.DictReader(f):
            r["ch"] = int(r["ch"])
            for x in ("t_pre", "t_sync", "t_end", "rssi_dbfs", "off_hz"):
                r[x] = float(r[x])
            r["t"] = r["t_sync"] + k * a.seg_s
            r["ok"] = r["crc_ok"] == "True"
            r["seg"] = k
            if r["type"] == "enh-beacon" and r["src"]:
                # sealed from byte 16 on: only the source's first 3 bytes are clear
                # (docs/radio-runtime.md, "Transmit gate"); 8-byte parse is wrong
                r["src"] = BR if r["src"][:6] == BR[:6] else "beacon-clear3-" + r["src"][:6]
            rows.append(r)
    rows.sort(key=lambda r: r["t"])
    return rows


def trains(rows):
    """Groups of consecutive wake-ups on one channel, gaps under 10 ms."""
    out, cur = [], []
    for r in rows:
        if r["type"] != "wake-up":
            continue
        if cur and (r["t"] - cur[-1]["t"] > 0.025 or r["seq"] != cur[-1]["seq"]):
            out.append(cur)
            cur = []
        cur.append(r)
    if cur:
        out.append(cur)
    return out


def median(v):
    s = sorted(v)
    return s[len(s) // 2] if s else None


state = dict(segs=[], rows={16: [], 26: []})
alerts = []          # persistent ALERT lines
disk_lines = []      # persistent DISK GUARD and prune lines
pruned, kept = [], {}
review = []          # lines for review (images, offset matches, frames to the bridge)


def analyse():
    res = {}
    br_off = median([r["off_hz"] for r in state["rows"][16] if r["ok"] and r["src"] in BR_ADDR])
    for ch in (16, 26):
        rows = state["rows"][ch]
        ok = [r for r in rows if r["ok"]]
        ours, to_br, stock = [], [], []
        ours_ids = set()
        tr = trains(ok)
        n_our_tr = n_stock_tr = n_other_tr = 0
        idx = {id(r): i for i, r in enumerate(ok)}
        for g in tr:
            # a CRC-failed wake-up leaves a gap of 2 or 3 steps: count whole steps
            gaps = [(g[i + 1]["t"] - g[i]["t"]) * 1e6 for i in range(len(g) - 1)]
            n_steps = [max(1, round(dt / 4020.0)) for dt in gaps]
            m = median([dt / n for dt, n in zip(gaps, n_steps)])
            span = sum(n_steps)
            step_end = sum(gaps) / span if span else None          # first to last wake-up
            m1 = [dt for dt, n in zip(gaps, n_steps) if n == 1]    # consecutive wake-ups only
            step_one = median(m1) if len(m1) >= 3 else m
            to_spare = SP_S is not None and any(r["dst"] == SP_S for r in g)
            j = idx[id(g[-1])] + 1
            nxt = ok[j] if j < len(ok) and ok[j]["t_pre"] - g[-1]["t_end"] + (ok[j]["seg"] - g[-1]["seg"]) * a.seg_s < 0.02 else None
            nxt_src = nxt["src"] if nxt is not None and nxt["type"] not in ("enh-ack", "wake-up") else None
            if nxt_src and nxt_src not in BR_ADDR and (SP is None or nxt_src != SP):
                ours_by_step = False          # followed by another sender's frame: not our train
            else:
                # stock steps jitter by tens of us per gap, so a short piece can look like ours
                # in its gap median alone: the step over the whole train must agree too
                ours_by_step = (len(g) >= 5 and span >= 8 and abs(step_end - a.step_us) <= 25
                                and abs(step_one - a.step_us) <= 15)
            if ours_by_step or to_spare or (nxt_src in BR_ADDR):
                n_our_tr += 1
                for r in g:
                    ours_ids.add(id(r))
            elif m is not None and abs(m - 3993) <= 15:
                n_stock_tr += 1
            else:
                n_other_tr += 1
        for r in ok:
            if r["src"] in BR_ADDR:
                ours_ids.add(id(r))
            if id(r) in ours_ids:
                ours.append(r)
            else:
                stock.append(r)
                if r["dst"] in BR_ADDR:
                    to_br.append(r)
        res[ch] = dict(n_rows=len(rows), n_ok=len(ok), ours=ours, stock=stock, to_br=to_br,
                       n_our_tr=n_our_tr, n_stock_tr=n_stock_tr, n_other_tr=n_other_tr,
                       types=collections.Counter(r["type"] for r in ours))
    # channel 26: image check and offset matches
    c16 = [r for r in state["rows"][16]]
    t16 = sorted((r["t"], r["rssi_dbfs"]) for r in c16)
    import bisect
    keys = [t for t, _ in t16]

    def image_of(r):
        i = bisect.bisect_left(keys, r["t"] - 20e-6)
        while i < len(keys) and keys[i] <= r["t"] + 20e-6:
            if t16[i][1] - r["rssi_dbfs"] >= 25:
                return True
            i += 1
        return False

    real26, img26 = [], []
    for r in res[26]["ours"]:
        (img26 if image_of(r) else real26).append(r)
    res[26]["real"], res[26]["img"] = real26, img26
    offm = []
    if br_off is not None:
        offm = [r for r in res[26]["stock"] if abs(r["off_hz"] - br_off) <= 1500]
    res["br_off"], res["offm"] = br_off, offm
    res["new"], res["beacons"] = joiners()
    res["c16"] = ch16_acks_downlinks()
    return res


ACK_LO, ACK_HI = 225.0, 235.0     # our Enhanced ACK turnaround, data CRC end -> ACK preamble start: 226-234 us
                                  # expected (225.1-239.3 us measured, #16/#18), 1 us kept for the measurement


def ch16_acks_downlinks():
    """Channel 16: Enhanced ACK gaps, and our Data downlinks to the spare (#65)."""
    ok16 = [r for r in state["rows"][16] if r["ok"]]
    T = lambda r, x: r[x] + r["seg"] * a.seg_s
    spa = {SP, SP_S} if SP else set()
    acks_br, acks_other, unacked_up = [], [], []
    acked = set()
    for i, d in enumerate(ok16):
        if d["type"] != "data":
            continue
        for k in ok16[i + 1:i + 4]:
            if T(k, "t_pre") - T(d, "t_end") > 0.002:
                break
            if k["type"] == "enh-ack" and k["seq"] == d["seq"]:
                gap = (T(k, "t_pre") - T(d, "t_end")) * 1e6
                (acks_br if k["src"] in BR_ADDR else acks_other).append((d, k, gap))
                acked.add(id(d))
                break
        if d["dst"] in BR_ADDR and id(d) not in acked:
            unacked_up.append(d)
    # our own-seq frames (data, bcast, wake-ups of our trains carry the frame's seq):
    # the seq starts at random after a boot (src/csl.c seq_seed_*), then steps +1..+20
    own = [r for r in ok16 if r["src"] in BR_ADDR and r["type"] in ("data", "bcast")]
    jumps = set()
    for p_, r in zip(own, own[1:]):
        if (int(r["seq"]) - int(p_["seq"])) % 256 > 24:
            jumps.add(id(r))
    up_sp = [r for r in ok16 if r["type"] == "data" and r["src"] in spa]
    wk_sp = [r for r in ok16 if r["type"] == "wake-up" and r["dst"] in spa]
    dl = [r for r in ok16 if r["type"] == "data" and r["src"] in BR_ADDR and r["dst"] in spa]
    events, cur = [], []
    for r in dl:
        if cur and r["t"] - cur[-1]["t"] > 0.3:
            events.append(cur)
            cur = []
        cur.append(r)
    if cur:
        events.append(cur)
    ack_of = {id(d): g for d, k, g in acks_other}
    acked_br = {id(d) for d, k, g in acks_br}
    ev = []
    for g in events:
        t0 = g[0]["t"]
        before = [u["t"] for u in up_sp if u["t"] < t0]
        # restart anchor (heuristic): the spare's last uplink we left unACKed (bridge restarting),
        # or our last own frame before the latest seq jump (the new run's first own frame), within
        # 600 s; the spare's first uplink we ACKed after it is "first heard this boot"
        lost = [u["t"] for u in up_sp if t0 - 600 < u["t"] < t0 and id(u) not in acked_br]
        jt = [i for i, r in enumerate(own) if id(r) in jumps and t0 - 600 < r["t"] <= t0 + 0.001 and i > 0]
        anchors = lost[-1:] + ([own[jt[-1] - 1]["t"]] if jt else [])
        first_since = ([u["t"] for u in up_sp if max(anchors) < u["t"] < t0 and id(u) in acked_br]
                       if anchors else [])
        after = [u for u in up_sp if t0 < u["t"] <= t0 + 10]
        ev.append(dict(g=g, jump=any(id(r) in jumps for r in g),
                       wk=sum(1 for w in wk_sp if t0 - 1.2 <= w["t"] < t0),
                       dt_last=(t0 - before[-1]) if before else None,
                       dt_first=(t0 - first_since[0]) if first_since else None,
                       first_t=first_since[0] if first_since else None,
                       gaps=[ack_of.get(id(r)) for r in g],
                       after=[int(u["len"]) for u in after]))
    return dict(acks_br=acks_br, acks_other=acks_other, unacked_up=unacked_up, events=ev,
                n_jumps=len(jumps))


def tag(src):
    return "dev-" + hashlib.sha256(src.encode()).hexdigest()[:6]


def joiners():
    ok16 = [r for r in state["rows"][16] if r["ok"]]
    src26 = collections.Counter(r["src"] for r in state["rows"][26] if r["ok"] and r["src"])
    known = set(BR_ADDR) | ({SP} if SP else set())
    first = {}
    for r in ok16:
        s = r["src"]
        if s and s not in known and s not in first:
            first[s] = r
    beacons = []
    reqs = [r for r in ok16 if r["type"] == "beacon-req"]
    for b in ok16:
        if b["type"] != "enh-beacon" or b["src"] not in BR_ADDR:
            continue
        bt = b["t_pre"] + b["seg"] * a.seg_s
        prev = [q for q in reqs if 0 <= bt - (q["t_end"] + q["seg"] * a.seg_s) < 0.05]
        if prev:
            q = prev[-1]
            gap = (bt - (q["t_end"] + q["seg"] * a.seg_s)) * 1e6
            beacons.append(dict(b=b, req=q, gap=gap, okgap=2400 <= gap <= 7400, to_req=(b["dst"] == q["src"])))
        else:
            beacons.append(dict(b=b, req=None, gap=None, okgap=False, to_req=False))
    new = []
    for s, r in sorted(first.items(), key=lambda kv: kv[1]["t"]):
        mine = [x for x in ok16 if x["src"] == s]
        seg_types = collections.Counter(x["type"] for x in mine if x["seg"] == r["seg"])
        answered = [bb for bb in beacons if bb["b"]["dst"] == s]
        new.append(dict(src=s, r=r, n=len(mine), seg_types=seg_types, n26=src26[s],
                        rssi=median([x["rssi_dbfs"] for x in mine]), off=median([x["off_hz"] for x in mine]),
                        beacons=answered,
                        to_br=sum(1 for x in mine if x["dst"] in BR_ADDR)))
    return new, beacons


def write_summary(res, note=""):
    now = datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
    try:
        with open(P + ".times.csv") as f:
            last = f.read().strip().splitlines()[-1].split(",")
        cap_s = int(last[1]) / 2 / a.fs
        cap_age = time.time() - float(last[0])
    except Exception:
        cap_s, cap_age = 0, -1
    dec_s = len(state["segs"]) * a.seg_s
    L = []
    for line in alerts:
        L.append(line)
    L += disk_lines
    if a.prune:
        free = shutil.disk_usage(D).free / 1e9
        L.append(f"prune: raw segments deleted {len(pruned)}, kept {len(kept)} "
                 f"({', '.join(f'{k:03d} {v}' for k, v in sorted(kept.items())) or '-'}); free {free:.1f} GB")
    try:
        L += [l.rstrip("\n") for l in open(os.path.join(D, "notes.txt"))]
    except FileNotFoundError:
        pass
    L.append(f"updated {now}  capture start {utc(0)}  captured {cap_s:.0f} s (last data {cap_age:.0f} s ago)  "
             f"decoded {len(state['segs'])} segments = {min(dec_s, cap_s):.0f} s")
    L.append(f"view: fc 867.32395 MHz, 2.88 MS/s, gain 8.7 dB, channels 16 and 26 both 100 % of the time {note}")
    if res:
        L.append("bridge carrier offset on 16 (median of its own frames): "
                 + (f"{res['br_off']:+.0f} Hz" if res["br_off"] is not None else "n/a"))
        for ch in (16, 26):
            r = res[ch]
            L.append(f"ch{ch}: frames decoded {r['n_rows']} (CRC OK {r['n_ok']}); OURS {len(r['ours'])} "
                     f"({dict(r['types'])}), our wake-up trains {r['n_our_tr']}; other CRC-OK {len(r['stock'])}, "
                     f"stock-step (3993 us) trains {r['n_stock_tr']}, other trains {r['n_other_tr']}; "
                     f"frames to the bridge {len(r['to_br'])}")
        L.append(f"OURS ON CH26 (real, not image): {len(res[26]['real'])}; IQ images of ch16 on ch26: {len(res[26]['img'])}; "
                 f"ch26 frames at the bridge's offset +-1.5 kHz (review, not counted): {len(res['offm'])}")
        for r in res[26]["img"][:20]:
            L.append(f"  image ch26 {utc(r['t'])} {r['type']} {r['rssi_dbfs']:.1f} dBFS")
        for r in res["offm"][:0]:
            L.append(f"  offset-match ch26 {utc(r['t'])} {r['type']} {r['rssi_dbfs']:.1f} dBFS off {r['off_hz']:+.0f} Hz")
        for r in res[26]["to_br"][:20]:
            L.append(f"  to-bridge ch26 {utc(r['t'])} {r['type']} {r['rssi_dbfs']:.1f} dBFS")
        L.append("spare's role from PAIR_TARGET_EUI64: " + ("set" if SP else "not set (spare counts as a new source)"))
        L.append(f"NEW SOURCES ON CH16 (CRC-OK, source not seen before on 16 in this watch): {len(res['new'])}"
                 " (full addresses in joiners.csv)")
        for j in res["new"]:
            r = j["r"]
            bs = "; ".join(f"beacon {utc(bb['b']['t'])} gap {bb['gap']:.0f} us {'OK' if bb['okgap'] else 'OUT OF 2400-7400'}"
                           if bb["gap"] is not None else f"beacon {utc(bb['b']['t'])} no request within 50 ms"
                           for bb in j["beacons"]) or "no beacon of ours to it"
            L.append(f"  seg {r['seg']:03d} {utc(r['t'])} {tag(j['src'])} first {r['type']} {r['rssi_dbfs']:.1f} dBFS "
                     f"off {j['off']:+.0f} Hz; frames on 16 {j['n']} (first segment {dict(j['seg_types'])}), "
                     f"to the bridge {j['to_br']}; on ch26 {j['n26']}; {bs}")
        L.append(f"OUR BEACONS ON CH16: {len(res['beacons'])}; gap = request CRC end -> beacon preamble start, "
                 "accept 2400-7400 us; out of range or unmatched: "
                 f"{sum(1 for bb in res['beacons'] if not bb['okgap'])}")
        for bb in res["beacons"]:
            b = bb["b"]
            if bb["gap"] is None:
                L.append(f"  {utc(b['t'])} beacon seq {b['seq']} to {tag(b['dst'])}: NO beacon request within 50 ms before it")
            else:
                L.append(f"  {utc(b['t'])} beacon seq {b['seq']} to {tag(b['dst'])} gap {bb['gap']:.1f} us "
                         f"{'OK' if bb['okgap'] else 'OUT OF RANGE'}{'' if bb['to_req'] else ' (dst is not the requester)'}")
        c = res["c16"]
        gb = sorted(g for _, _, g in c["acks_br"])
        bad = [(d, k, g) for d, k, g in c["acks_br"] if not ACK_LO <= g <= ACK_HI]
        L.append(f"CH16 OUR ENHANCED ACKS (Data CRC end -> ACK preamble start, demod sync fit at 576 kS/s, "
                 f"well under 1 us): {len(gb)}"
                 + (f", min {gb[0]:.1f} median {gb[len(gb) // 2]:.1f} max {gb[-1]:.1f} us" if gb else "")
                 + f"; outside 226-234 us: {sum(1 for g in gb if not 226 <= g <= 234)}"
                 f"; ALERTABLE outside {ACK_LO:.0f}-{ACK_HI:.0f} us: {len(bad)}; frames to the bridge with no ACK of ours "
                 f"within 2 ms: {len(c['unacked_up'])}")
        for d, k, g in bad[:30]:
            L.append(f"  ACK GAP OUT OF RANGE {utc(k['t'])} seq {k['seq']} gap {g:.1f} us (segment {k['seg']:03d})")
        go = sorted(g for _, _, g in c["acks_other"])
        L.append(f"CH16 OTHERS' ENHANCED ACKS to Data (info): {len(go)}"
                 + (f", min {go[0]:.1f} median {go[len(go) // 2]:.1f} max {go[-1]:.1f} us" if go else ""))
        L.append(f"CH16 OUR DATA DOWNLINKS TO THE SPARE: {len(c['events'])} groups (frames within 0.3 s); "
                 f"bridge MAC seq jumps (boot: random seq start): {c['n_jumps']}. Per group: UTC, frames, lengths, "
                 "seqs, spare's ACK gaps, wake-ups to the spare in the 1.2 s before, time since the spare's last "
                 "uplink and since its first uplink we ACKed after a restart (after its last uplink we left unACKed or "
                 "our last frame before a seq jump, within 600 s; heuristic, RTT decides), spare uplink lengths in the next 10 s")
        for e in c["events"]:
            g = e["g"]
            fmt = lambda v: "-" if v is None else f"{v:.2f} s"
            tagx = ""
            if len(g) == 1 and e["dt_first"] is not None and 3.5 <= e["dt_first"] <= 8:
                tagx += " EXTUI-GET CANDIDATE"
            if e["jump"]:
                tagx += " SEQJUMP(boot?)"
            L.append(f"  {utc(g[0]['t'])} n {len(g)} len {[int(r['len']) for r in g]} seq {[int(r['seq']) for r in g]} "
                     f"ack {['-' if x is None else round(x, 1) for x in e['gaps']]} wk {e['wk']} "
                     f"since-last {fmt(e['dt_last'])} since-first {fmt(e['dt_first'])}"
                     + (f" (at {utc(e['first_t'])})" if e["first_t"] is not None else "")
                     + f" then {e['after']}{tagx}")
        nb = collections.Counter(bb["b"]["seg"] for bb in res["beacons"])
        nq = collections.Counter(r["seg"] for r in state["rows"][16] if r["ok"] and r["type"] == "beacon-req")
        nn = collections.Counter(j["r"]["seg"] for j in res["new"])
        per = collections.Counter((r["seg"], 16) for r in res[16]["ours"])
        per.update((r["seg"], 26) for r in res[26]["real"])
        st = collections.Counter(r["seg"] for r in res[26]["stock"])
        L.append("per segment (5 min): seg start-UTC ours16 ours26 stock26 new16 breq16 beacon16")
        for k in state["segs"]:
            L.append(f"  {k:03d} {utc(k * a.seg_s)} {per[(k, 16)]:5d} {per[(k, 26)]:5d} {st[k]:6d} "
                     f"{nn[k]:5d} {nq[k]:6d} {nb[k]:8d}")
        with open(os.path.join(D, "joiners.csv.tmp"), "w") as f:
            f.write("tag,first_utc,segment,src_wire_order,first_type,frames16,frames26,rssi_dbfs,off_hz\n")
            for j in res["new"]:
                f.write(f"{tag(j['src'])},{utc(j['r']['t'])},{j['r']['seg']},{j['src']},{j['r']['type']},"
                        f"{j['n']},{j['n26']},{j['rssi']:.1f},{j['off']:.0f}\n")
        os.replace(os.path.join(D, "joiners.csv.tmp"), os.path.join(D, "joiners.csv"))
    tmp = os.path.join(D, a.summary + ".tmp")
    with open(tmp, "w") as f:
        f.write("\n".join(L) + "\n")
    os.replace(tmp, os.path.join(D, a.summary))


def prune(final=False):
    """Delete decoded raw segments that hold nothing to keep (see --prune)."""
    if not a.prune or res is None:
        return
    real = {r["seg"] for r in res[26]["real"]}
    img = {r["seg"] for r in res[26]["img"]}
    last = max(state["segs"])
    for k in sorted(state["segs"]):
        if k in kept or k in pruned or (k == last and not final):
            continue
        raw = "%s_%03d.cu8" % (P, k)
        if not os.path.exists("%s_%03d.csv.ok" % (P, k)) or not os.path.exists(raw):
            continue
        if k in real:
            kept[k] = "ALERT"
        elif k in img and sum(1 for v in kept.values() if v == "image") < a.keep_images:
            kept[k] = "image"
        else:
            os.remove(raw)
            pruned.append(k)


def disk_guard():
    if a.min_free_gb <= 0 or not a.stopfile:
        return
    free = shutil.disk_usage(D).free / 1e9
    if free < a.min_free_gb and not os.path.exists(a.stopfile):
        open(a.stopfile, "a").write(f"watch26 disk guard {datetime.datetime.now(datetime.timezone.utc):%Y-%m-%dT%H:%M:%SZ} "
                                    f"free {free:.1f} GB < {a.min_free_gb} GB\n")
        disk_lines.append(f"DISK GUARD {datetime.datetime.now(datetime.timezone.utc):%Y-%m-%dT%H:%M:%SZ}: free {free:.1f} GB "
                          f"< {a.min_free_gb} GB, created {a.stopfile} (SDR capture stops)")


res = None
last_write = 0
while True:
    disk_guard()
    try:
        done = [l.strip() for l in open(P + ".done") if l.strip()]
    except FileNotFoundError:
        done = []
    todo = [d for d in done if int(d.rsplit("_", 1)[1].split(".")[0]) not in state["segs"]]
    for d in todo:
        k = int(d.rsplit("_", 1)[1].split(".")[0])
        if not os.path.exists("%s_%03d.csv.ok" % (P, k)):    # a restart reuses finished decodes
            subprocess.run([sys.executable, "-I", os.path.join(HERE, "demod.py"), "--fc", str(a.fc), "--fs", str(a.fs),
                            "--channels", "16,26", "--file", os.path.join(D, d), "--quiet",
                            "--csv", "%s_%03d.csv" % (P, k)], stdout=subprocess.DEVNULL, check=True)
            open("%s_%03d.csv.ok" % (P, k), "w").close()
        rows = load(k)
        for ch in (16, 26):
            state["rows"][ch] += [r for r in rows if r["ch"] == ch]
            state["rows"][ch].sort(key=lambda r: r["t"])
        state["segs"].append(k)
        res = analyse()
        seen = set(alerts)
        for r in res[26]["real"]:
            # the frame's own segment: analyse() reclassifies all segments each time
            line = f"ALERT CH26 {utc(r['t'])} our frame on channel 26: {r['type']} seq {r['seq']} {r['rssi_dbfs']:.1f} dBFS (segment {r['seg']:03d}, t {r['t']:.6f} s)"
            if line not in seen:
                seen.add(line)
                alerts.append(line)
                with open(os.path.join(D, "ALERT"), "a") as f:     # for whoever polls the folder
                    f.write(line + "\n")
        prune()
        write_summary(res)
        last_write = time.time()
    if time.time() - last_write >= 60:
        write_summary(res, "(heartbeat)")
        last_write = time.time()
    finished = os.path.exists(P + ".done") and os.path.exists(os.path.join(D, "capture.start")) \
        and "end " in open(os.path.join(D, "capture.start")).read()
    if finished and not todo and len(state["segs"]) == len(done):
        prune(final=True)
        write_summary(res, "(final)")
        print("watch26: done", len(state["segs"]), "segments")
        break
    time.sleep(5)
