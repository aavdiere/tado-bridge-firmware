#!/usr/bin/env python3
"""Summarise the bridge's minute lines in an RTT log (tools/sdr/rttlog.py format).

Reads lines "<unix time> <text>" and reports, over a time range:

  * CSL anchor error (S2-1, #68; src/anchor_err.c): from the lines
      csl: 60 s anchor err us (new N, no stamp N, not kept N): s<slot> n<count> min/med/max age <s> base <us>; ...
      csl: 60 s anchor err us, more: ...
    per slot: minutes seen, samples, min of the minute minima, median of the
    minute medians (the log holds no single samples, so this is the median of
    medians, not of all samples), max of the minute maxima, max 'base' (with
    its time) and the oldest anchor age; plus the header counters summed and
    "+N slots not shown" counts.
  * Transmit airtime by kind (src/txkind.c): the two lines
      tx: 60 s by kind (count ms): srv req N ms, ...
      tx: 60 s by kind: RA per N ms, ...; retries N ms; total N ms
    summed per UTC hour (bucket of the line's host time; each line covers the
    60 s before it) and over the whole range. 'retries' is shown apart: it is
    not part of 'total' (txkind_lines()).
  * Boot banners ("tado-bridge: build ...") inside the range, for context.

Usage:
  rttsum.py RTT_LOG [--from T] [--to T]
T is unix seconds or UTC ISO time ("2026-12-15T22:33", "2026-12-15 22:33:10").
Read-only; standard library only.
"""

import argparse
import datetime as dt
import re
import statistics
import sys
from collections import OrderedDict, defaultdict

ANCHOR_HEAD = re.compile(
    r"csl: 60 s anchor err us \(new (\d+), no stamp (\d+), not kept (\d+)\):(.*)$")
ANCHOR_MORE = re.compile(r"csl: 60 s anchor err us, more:(.*)$")
ANCHOR_ENTRY = re.compile(
    r"s(\d+) n(\d+) ([+-]\d+)/([+-]\d+)/([+-]\d+) age (\d+) base ([+-]\d+);")
NOT_SHOWN = re.compile(r"\+(\d+) slots not shown")
TX_PREFIX = "tx: 60 s by kind"
KIND_PAIR = re.compile(r"([A-Za-z/][A-Za-z/ ]*?) (\d+) (\d+)(?=[,;]|$)")
TOTAL = re.compile(r"total (\d+) ms")
BOOT = re.compile(r"tado-bridge: build (\S+)")


def parse_time(s):
    try:
        return float(s)
    except ValueError:
        pass
    t = dt.datetime.fromisoformat(s.replace(" ", "T").rstrip("Z"))
    return t.replace(tzinfo=dt.timezone.utc).timestamp()


def utc(t, fmt="%Y-%m-%d %H:%M:%S"):
    return dt.datetime.fromtimestamp(t, dt.timezone.utc).strftime(fmt)


class Slot:
    def __init__(self):
        self.minutes = 0
        self.samples = 0
        self.mins = []
        self.meds = []
        self.maxs = []
        self.base = None
        self.base_t = None
        self.age = 0


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("log")
    ap.add_argument("--from", dest="t0", type=parse_time)
    ap.add_argument("--to", dest="t1", type=parse_time)
    a = ap.parse_args()

    slots = defaultdict(Slot)
    head = {"lines": 0, "new": 0, "no stamp": 0, "not kept": 0, "not shown": 0}
    kinds_hour = OrderedDict()  # hour -> {kind: [count, ms]}
    totals_hour = defaultdict(lambda: [0, 0])  # hour -> [minute lines, total ms]
    boots = []
    first = last = None

    with open(a.log, "r", errors="replace") as f:
        for line in f:
            ts, _, text = line.rstrip("\n").partition(" ")
            try:
                t = float(ts)
            except ValueError:
                continue
            if (a.t0 is not None and t < a.t0) or (a.t1 is not None and t > a.t1):
                continue
            first = t if first is None else first
            last = t
            m = BOOT.search(text)
            if m:
                boots.append((t, m.group(1)))
                continue
            m = ANCHOR_HEAD.search(text)
            rest = None
            if m:
                head["lines"] += 1
                head["new"] += int(m.group(1))
                head["no stamp"] += int(m.group(2))
                head["not kept"] += int(m.group(3))
                rest = m.group(4)
            else:
                m = ANCHOR_MORE.search(text)
                if m:
                    rest = m.group(1)
            if rest is not None:
                for e in ANCHOR_ENTRY.finditer(rest):
                    s = slots[int(e.group(1))]
                    s.minutes += 1
                    s.samples += int(e.group(2))
                    s.mins.append(int(e.group(3)))
                    s.meds.append(int(e.group(4)))
                    s.maxs.append(int(e.group(5)))
                    s.age = max(s.age, int(e.group(6)))
                    b = int(e.group(7))
                    if s.base is None or b > s.base:
                        s.base, s.base_t = b, t
                ns = NOT_SHOWN.search(rest)
                if ns:
                    head["not shown"] += int(ns.group(1))
                continue
            i = text.find(TX_PREFIX)
            if i >= 0:
                body = text[i + len(TX_PREFIX):]
                body = body.split(":", 1)[1] if ":" in body else body
                hour = utc(t, "%Y-%m-%d %H:00")
                k = kinds_hour.setdefault(hour, OrderedDict())
                tm = TOTAL.search(body)
                if tm:
                    totals_hour[hour][0] += 1
                    totals_hour[hour][1] += int(tm.group(1))
                    body = body[:tm.start()]
                for p in KIND_PAIR.finditer(body):
                    name = p.group(1).strip()
                    c = k.setdefault(name, [0, 0])
                    c[0] += int(p.group(2))
                    c[1] += int(p.group(3))

    if first is None:
        print("no lines in range")
        return 1
    print(f"range {utc(first)} -> {utc(last)} UTC ({(last - first) / 3600:.2f} h of log)")
    for t, b in boots:
        print(f"boot banner {utc(t)} (host time it was read) build {b}")

    print(f"\nCSL anchor error, us ({head['lines']} minute lines; new {head['new']}, "
          f"no stamp {head['no stamp']}, not kept {head['not kept']}, "
          f"slots not shown {head['not shown']})")
    if slots:
        print("  slot minutes samples    min  med-of-med    max  max-base (at, UTC)   oldest age s")
        for n in sorted(slots):
            s = slots[n]
            med = statistics.median(s.meds)
            print(f"  s{n:<3} {s.minutes:7} {s.samples:7} {min(s.mins):+6} {med:+11.0f} "
                  f"{max(s.maxs):+6}  {s.base:+8} ({utc(s.base_t, '%H:%M:%S')}) {s.age:8}")

    print("\nTransmit by kind per UTC hour (count / ms); total = sum of kinds without retries")
    grand = OrderedDict()
    gl = gt = 0
    for hour, k in kinds_hour.items():
        n, tot = totals_hour[hour]
        gl += n
        gt += tot
        parts = []
        for name, (c, ms) in k.items():
            if c or ms:
                parts.append(f"{name} {c}/{ms}")
            g = grand.setdefault(name, [0, 0])
            g[0] += c
            g[1] += ms
        print(f"  {hour}  minutes {n:3}  total {tot:6} ms  " + (", ".join(parts) or "nothing sent"))
    if kinds_hour:
        parts = [f"{name} {c}/{ms}" for name, (c, ms) in grand.items() if c or ms]
        print(f"  all      minutes {gl:3}  total {gt:6} ms  " + ", ".join(parts))
    return 0


if __name__ == "__main__":
    sys.exit(main())
