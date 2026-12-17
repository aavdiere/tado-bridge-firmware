#!/usr/bin/env python3
"""Occupied bandwidth (99 % power) of single frames in an RTL-SDR capture
(S2-4, #71). Receive-only, offline.

Input: a raw cu8 capture (rtl_sdr) and the frame list demod.py wrote for it
(--csv). Frames are grouped by who sent them: "ours" = CRC-ok wake-up frames
(only the coordinator sends them) and CRC-ok frames whose source is the
bridge's EUI-64 (read from config/local.cmake, never printed); "valve" = CRC-ok
frames to the bridge from another source.

Per frame: IQ from the envelope's start to its end (demod.py env_on/env_off,
half-amplitude points; t_pre/t_end if missing) plus a margin each side, mixed
from the channel's nominal frequency to 0 Hz, low-passed and decimated to
fs/dec, then a Welch PSD (Hann, nperseg, 50 % overlap). The noise PSD of
quiet stretches (no frame within 20 ms) is subtracted. The 99 % occupied
bandwidth is the width between the frequencies below and above which 0.5 %
of the power lies (EN 300 220-1 V3.1.1 5.6 / ITU-R SM.328 definition),
integrated over +-span. Also printed: the mean PSD of all frames of a group
(each frame normalised to unit power), and its 99 % width.

Usage: obw.py --file cap.cu8 --csv frames.csv --fc 867323950 --fs 2880000
              [--ch 16] [--dec 5] [--nperseg 512] [--span 250e3]
Prints no addresses.
"""
import argparse, csv, os, re
import numpy as np
from scipy import signal

ap = argparse.ArgumentParser()
ap.add_argument("--file", required=True)
ap.add_argument("--csv", required=True)
ap.add_argument("--fc", type=float, required=True)
ap.add_argument("--fs", type=float, required=True)
ap.add_argument("--ch", type=int, default=16)
ap.add_argument("--dec", type=int, default=5)
ap.add_argument("--nperseg", type=int, default=512)
ap.add_argument("--span", type=float, default=250e3)
ap.add_argument("--margin-us", type=float, default=100.0)
ap.add_argument("--cmake", default=os.path.join(os.path.dirname(__file__), "../../config/local.cmake"))
ap.add_argument("--dump", help="write per-frame results (npz) here")
a = ap.parse_args()

m = re.search(r'set\(\s*BRIDGE_EUI64\s+"?([0-9A-Fa-f:\- ]+)"?\s*\)', open(a.cmake).read())
e = re.sub(r"[: -]", "", m.group(1)).lower()
BR = "".join(e[i:i + 2] for i in range(14, -2, -2))  # as demod.py prints it

FCH = 863.125e6 + a.ch * 199.951e3  # docs/radio.md channel plan
f_if = FCH - a.fc
fs2 = a.fs / a.dec
raw = np.memmap(a.file, np.uint8, "r")
N = len(raw) // 2

rows = [r for r in csv.DictReader(open(a.csv)) if r["ch"] == str(a.ch)]
def group(r):
    if r["crc_ok"] != "True":
        return None
    if r["type"] == "wake-up" or r["src"] == BR:
        return "ours"
    if r["dst"] == BR:
        return "valve"
    return "other"

def iq(s0, s1):
    x = np.asarray(raw[2 * s0:2 * s1]).astype(np.float32)
    z = (x[0::2] - 127.4) + 1j * (x[1::2] - 127.4)
    n = np.arange(s0, s1)
    z = z * np.exp(-2j * np.pi * f_if * n / a.fs)
    return signal.decimate(z, a.dec, ftype="fir", zero_phase=True)

def psd(z):
    f, p = signal.welch(z, fs=fs2, window="hann", nperseg=a.nperseg, noverlap=a.nperseg // 2,
                        return_onesided=False, detrend=False, scaling="density")
    o = np.argsort(f)
    return f[o], p[o]

def obw(f, p, frac=0.99):
    sel = np.abs(f) <= a.span
    f, p = f[sel], np.clip(p[sel], 0, None)
    c = np.cumsum(p); c /= c[-1]
    lo = np.interp((1 - frac) / 2, c, f); hi = np.interp(1 - (1 - frac) / 2, c, f)
    return hi - lo, (hi + lo) / 2

# noise: quiet stretches, 20 ms clear of any frame (any CRC)
edges = sorted((float(r["t_pre"]), float(r["t_end"])) for r in rows)
L = a.nperseg * a.dec * 4
quiet = []
t = 0.05
for s, en in edges + [(N / a.fs, N / a.fs)]:
    while t + L / a.fs < s - 0.02 and len(quiet) < 400:
        quiet.append(int(t * a.fs)); t += 0.25
    t = max(t, en + 0.02)
pn = []
for s0 in quiet:
    f, p = psd(iq(s0, s0 + L))
    pn.append(p)
pn = np.median(np.array(pn), axis=0) if pn else 0.0

res = {}
mean_psd = {}
for r in rows:
    g = group(r)
    if g is None:
        continue
    t0 = float(r["env_on"]) if r["env_on"] not in ("", "nan") else float(r["t_pre"])
    t1 = float(r["env_off"]) if r["env_off"] not in ("", "nan") else float(r["t_end"])
    if not np.isfinite(t0):
        t0 = float(r["t_pre"])
    if not np.isfinite(t1):
        t1 = float(r["t_end"])
    s0 = int((t0 - a.margin_us * 1e-6) * a.fs); s1 = int((t1 + a.margin_us * 1e-6) * a.fs)
    if s0 < 0 or s1 > N or (s1 - s0) < a.nperseg * a.dec:
        continue
    f, p = psd(iq(s0, s1))
    p = p - pn
    w, fc0 = obw(f, p)
    kind = r["type"] + ("/" + r["len"] if r["type"] != "wake-up" else "")
    res.setdefault(g, []).append((w, fc0, kind, float(r["rssi_dbfs"]), float(r["snr_db"]), float(r["off_hz"])))
    pp = np.clip(p, 0, None); pp = pp / np.trapezoid(pp[np.abs(f) <= a.span], f[np.abs(f) <= a.span])
    mean_psd.setdefault(g, []).append(pp)

print("channel %d %.4f MHz at %+.1f kHz from fc; decimated to %.0f kS/s; Welch Hann nperseg %d (bin %.2f kHz, ENBW %.2f kHz); "
      "noise PSD from %d quiet stretches subtracted; integration +-%.0f kHz; margin %.0f us each side of the envelope" % (
          a.ch, FCH / 1e6, f_if / 1e3, fs2 / 1e3, a.nperseg, fs2 / a.nperseg / 1e3, 1.5 * fs2 / a.nperseg / 1e3,
          len(quiet), a.span / 1e3, a.margin_us))
for g, L_ in sorted(res.items()):
    w = np.array([x[0] for x in L_]) / 1e3; c = np.array([x[1] for x in L_]) / 1e3
    print("%-6s frames %4d  99%% OBW kHz: median %.1f  5-95 %% %.1f-%.1f  min %.1f max %.1f  | centre of the 99%% band %+.1f kHz (median)"
          " | level median %.1f dBFS, SNR median %.1f dB" % (
              g, len(w), np.median(w), *np.percentile(w, [5, 95]), w.min(), w.max(), np.median(c),
              np.median([x[3] for x in L_]), np.median([x[4] for x in L_])))
    kinds = sorted(set(x[2] for x in L_))
    for k in kinds:
        wk = np.array([x[0] for x in L_ if x[2] == k]) / 1e3
        print("    %-14s n %4d median %.1f  min %.1f max %.1f" % (k, len(wk), np.median(wk), wk.min(), wk.max()))
    mp = np.mean(np.array(mean_psd[g]), axis=0)
    wm, cm = obw(f, mp)
    # x dB widths of the mean PSD (in a 1 kHz-ish bin), for reference
    pk = mp.max()
    def xdb(x):
        s = np.where(mp >= pk * 10 ** (-x / 10))[0]
        return (f[s[-1]] - f[s[0]]) / 1e3
    print("    mean PSD of the group: 99%% OBW %.1f kHz (centre %+.1f kHz); -20 dB width %.1f kHz, -26 dB width %.1f kHz" % (
        wm / 1e3, cm / 1e3, xdb(20), xdb(26)))
if a.dump:
    np.savez(a.dump, f=f, noise=pn, **{g + "_w": np.array([x[0] for x in L_]) for g, L_ in res.items()},
             **{g + "_psd": np.mean(np.array(mean_psd[g]), axis=0) for g in mean_psd})
