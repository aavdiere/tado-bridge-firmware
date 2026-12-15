#!/usr/bin/env python3
"""Re-decode tado frames from an IQ file whose stream lost samples inside frames.

Receive-only, offline. Some long rtl_sdr captures lose short runs of samples
(run-1215: the stream fell 0.46 % behind the host clock, and frames longer than
a few ms came out with bit slips: right bits, shifted). demod.py fits one bit
clock per frame, so a slip ruins the rest of the frame and its CRC.

This tool takes frame start positions from a demod.py --csv file, then for each
frame:
  1. mixes the channel to baseband, low-pass filters, decimates and
     FM-demodulates as demod.py does;
  2. samples bits with a decision-directed bit clock that follows every
     transition (so a lost run of samples costs whole bits but not the rest of
     the frame), and records where the clock had to jump;
  3. if the radio CRC (CC110L CRC-16, poly 0x8005, init 0xFFFF, over length and
     frame) fails, tries to put back 1-4 lost bits (every value) near each
     clock jump, one or two jumps per frame, and keeps a repair only if the CRC
     then matches. A repaired frame is marked "fixed(n)".
The radio CRC is 16 bits, so a repair found by search has a false-match chance
of about (number of candidates tried) / 65536 per frame; the tool prints the
number tried, and a frame repaired the same way in several retransmitted copies
is far stronger evidence than one copy.

    python3 -I tools/sdr/slipfix.py --file cap.cu8 --fc 867323950 --fs 2.88e6 \
        --csv frames.csv --base-s 155 --ch 16 [--t0 10 --t1 90] [--all]

--base-s: where the stream that demod.py decoded started inside --file, s.
Captures stay outside git. Prints addresses and payload (our own test network
and devices in pairing; never run it on traffic you may not read).
"""
import argparse
import csv
import itertools

import numpy as np
from scipy import signal

try:
    from cryptography.hazmat.primitives.ciphers.aead import AESCCM
except ImportError:          # MIC checks off
    AESCCM = None

PAIRING_KEY = b"tado pairing key"    # static, public (tanoclo/docs/rf_protocol.md:161-163)


def mic_ok(frame, key):
    """AES-128-CCM*, 4-byte MIC, nonce frame[0:13], aad frame[0:16] (docs/radio.md)."""
    if AESCCM is None or len(frame) < 21:
        return False
    try:
        AESCCM(key, tag_length=4).decrypt(frame[:13], frame[16:], frame[:16])
        return True
    except Exception:
        return False


def which_key(frame, keys):
    for name, k in keys:
        if mic_ok(frame, k):
            return name
    return "-"

CH0_HZ = 863.125e6
CH_STEP_HZ = 199951.0
BAUD = 49987.79
SYNC = 0xD391D391
SYNC_BITS = np.array([(SYNC >> (31 - i)) & 1 for i in range(32)], np.int8)

_T = []
for i in range(256):
    c = i << 8
    for _ in range(8):
        c = ((c << 1) ^ 0x8005) & 0xFFFF if c & 0x8000 else (c << 1) & 0xFFFF
    _T.append(c)


def crc16(data):
    c = 0xFFFF
    for b in data:
        c = ((c << 8) & 0xFFFF) ^ _T[((c >> 8) ^ b) & 0xFF]
    return c


def to_bytes(bits):
    n = len(bits) // 8
    a = np.asarray(bits[: 8 * n], np.uint8).reshape(n, 8)
    return bytes(np.packbits(a, axis=1).ravel())


def crc_ok(bits, length):
    """bits: from the length byte on. True if length+frame+CRC match."""
    need = 8 * (1 + length + 2)
    if len(bits) < need:
        return False
    by = to_bytes(bits[:need])
    return by[0] == length and crc16(by[: 1 + length]) == (by[1 + length] << 8 | by[2 + length])


class Front:
    def __init__(self, a):
        self.a = a
        self.decim = 5 if abs(a.fs - 2.88e6) < 1 else max(1, int(round(a.fs / 600e3)))
        self.fsd = a.fs / self.decim
        self.sps = self.fsd / BAUD
        self.taps = signal.firwin(int(round(64 * a.fs / 2.4e6)) | 1, 70e3, fs=a.fs).astype(np.float32)

    def demod(self, n0, n, ch):
        a = self.a
        raw = np.fromfile(a.file, dtype=np.uint8, count=2 * n, offset=2 * n0).astype(np.float32) - 127.5
        iq = raw[0::2] + 1j * raw[1::2]
        f_off = CH0_HZ + ch * CH_STEP_HZ - a.fc
        k = np.arange(n0, n0 + len(iq), dtype=np.float64) * (f_off / a.fs)
        iq = iq * np.exp(-2j * np.pi * (k - np.floor(k))).astype(np.complex64)
        z = signal.upfirdn(self.taps, iq, down=self.decim)
        d = np.angle(z[1:] * np.conj(z[:-1])).astype(np.float32)
        L = int(round(self.sps))
        ds = np.convolve(d, np.ones(L, np.float32) / L, mode="same")
        return ds, np.abs(z[1:]) ** 2


def track(ds, p0, sps, nbits, off, gain=0.5):
    """Decision-directed bit clock from bit-centre estimate p0 (ds index)."""
    y = ds - off
    n = len(y)
    bits, jumps = [], []
    p = p0
    prev = None
    for k in range(nbits):
        if p < 1 or p >= n - 2:
            break
        i = int(p)
        v = y[i] * (1 - (p - i)) + y[i + 1] * (p - i)
        b = 1 if v > 0 else 0
        if prev is not None and b != prev:
            # crossing between p - sps and p
            lo, hi = int(p - sps), int(p) + 1
            seg = y[lo:hi + 1]
            s = np.signbit(seg)
            idx = np.where(s[1:] != s[:-1])[0]
            if len(idx):
                exp_ = p - sps / 2
                xs = lo + idx + seg[idx] / (seg[idx] - seg[idx + 1])
                x = xs[np.argmin(np.abs(xs - exp_))]
                e = x - exp_
                if abs(e) > 0.22 * sps:
                    jumps.append((k, e / sps))
                p += gain * e if abs(e) < 0.22 * sps else e
        bits.append(b)
        prev = b
        p += sps
    return np.array(bits, np.int8), jumps


class Syndrome:
    """CRC check as a GF(2)-affine map of the bits: S(b) = S0 ^ xor(col[i] for b[i] = 1).
    S == 0 iff length byte, frame and CRC field agree (the length byte is fixed
    to the expected one by the caller)."""

    def __init__(self, length):
        self.n = 8 * (1 + length + 2)
        self.length = length
        z = bytes(1 + length + 2)
        self.s0 = self._s(z)
        cols = np.zeros(self.n, np.uint16)
        for i in range(self.n):
            b = bytearray(z)
            b[i // 8] |= 0x80 >> (i % 8)
            cols[i] = self._s(bytes(b)) ^ self.s0
        self.cols = cols

    def _s(self, by):
        L = self.length
        return crc16(by[: 1 + L]) ^ (by[1 + L] << 8 | by[2 + L])

    def ok(self, bits):
        if len(bits) < self.n:
            return False
        b = bits[: self.n]
        if to_bytes(b[:8])[0] != self.length:
            return False
        v = np.bitwise_xor.reduce(self.cols[b.astype(bool)]) if b.any() else np.uint16(0)
        return (int(v) ^ self.s0) == 0


def repair(bits, length, jumps, max_ins=4, two=True, accept=None):
    """bits from the length byte on. Try to put back lost bits near jumps.
    accept(bits) -> bool is a further check (a MIC) a candidate must pass."""
    syn = Syndrome(length)
    good = (lambda c: syn.ok(c) and (accept is None or accept(c)))
    tried = 0
    cands = sorted({k for k, _ in jumps})
    pos = sorted({max(8, k - 32 + d) for k in cands for d in range(-3, 4)})
    ops = []
    for n in range(1, max_ins + 1):
        for vals in itertools.product((0, 1), repeat=n):
            ops.append(("ins", vals))
    ops.append(("del", 1))
    ops.append(("del", 2))
    pad = np.zeros(8, np.int8)

    def apply(b, at, op):
        if op[0] == "ins":
            return np.concatenate([b[:at], np.array(op[1], np.int8), b[at:]])
        return np.concatenate([b[:at], b[at + op[1]:], pad[: op[1]]])

    for at in pos:
        for op in ops:
            tried += 1
            c = apply(bits, at, op)
            if good(c):
                return c, 1, tried, [(at, op)]
    if not two:
        return None, 0, tried, []
    for a1 in pos:
        for o1 in ops:
            b1 = apply(bits, a1, o1)
            sh = len(o1[1]) if o1[0] == "ins" else -o1[1]
            for a2 in pos:
                if a2 <= a1 + 4:
                    continue
                for o2 in ops:
                    tried += 1
                    b2 = apply(b1, a2 + sh, o2)
                    if good(b2):
                        return b2, 2, tried, [(a1, o1), (a2, o2)]
    return None, 0, tried, []


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--file", required=True)
    ap.add_argument("--fc", type=float, required=True)
    ap.add_argument("--fs", type=float, default=2.88e6)
    ap.add_argument("--csv", required=True, help="demod.py --csv output for the same stream")
    ap.add_argument("--base-s", type=float, default=0.0)
    ap.add_argument("--ch", type=int, default=16)
    ap.add_argument("--t0", type=float, default=0.0)
    ap.add_argument("--t1", type=float, default=1e9)
    ap.add_argument("--all", action="store_true", help="also wake-up frames")
    ap.add_argument("--len", type=int, default=0, help="only frames of this demod length")
    ap.add_argument("--keyfile", help="file with one 32-hex-digit key of OUR test network "
                    "(never the stock network's); the key itself is never printed")
    ap.add_argument("--min-rssi", type=float, default=-40.0, help="skip frames weaker than this (demod dBFS)")
    ap.add_argument("--two", action="store_true", help="also two-slip repairs (needs a MIC to accept)")
    a = ap.parse_args()
    keys = [("pairing", PAIRING_KEY)]
    if a.keyfile:
        keys.append(("ours", bytes.fromhex(open(a.keyfile).read().split()[0])))
    fr = Front(a)
    base = int(round(a.base_s * a.fs))
    for r in csv.DictReader(open(a.csv)):
        if int(r["ch"]) != a.ch:
            continue
        t = float(r["t_sync"])
        if not (a.t0 <= t < a.t1):
            continue
        if not a.all and r["payload"].startswith("25") and r["len"] == "12":
            continue
        if a.len and int(r["len"]) != a.len:
            continue
        if float(r["rssi_dbfs"]) < a.min_rssi:
            continue
        s_sync = base + float(r["sample_sync"])
        n0 = int(s_sync) - 4000
        length = int(r["len"])
        nbits = 32 + 8 * (1 + length + 2) + 64
        n = 8000 + int(nbits * a.fs / BAUD * 1.1)
        ds, pw = fr.demod(n0, n, a.ch)
        # sync position in ds index: raw -> decimated, plus the FIR delay; ds is "same" filtered.
        q = (s_sync - n0 + (len(fr.taps) - 1) / 2) / fr.decim
        sps = fr.sps
        # refine: search +-1 bit for the best sync correlation, centre of bit 0
        best = None
        for dq in np.arange(-1.0, 1.0, 0.05) * sps:
            pos = q + dq + (np.arange(32) + 0.5) * sps
            v = np.interp(pos, np.arange(len(ds)), ds)
            off = float(np.mean(v))
            sc = float(np.sum((v - off) * (SYNC_BITS * 2 - 1)))
            if best is None or sc > best[0]:
                best = (sc, q + dq, off)
        _, qs, off = best
        bits, jumps = track(ds, qs + 0.5 * sps, sps, nbits, off)
        body = bits[32:]
        ok = crc_ok(body, length)
        how = "ok"
        tried = 0
        if not ok:
            def acc(c, L=length):
                fr_ = to_bytes(c[: 8 * (1 + L)])[1:]
                return which_key(fr_, keys) != "-"
            fixed, nfix, tried, where = repair(body, length, jumps, two=False)
            if fixed is None or (tried > 300 and not acc(fixed)):
                fixed, nfix, tried, where = repair(body, length, jumps, two=a.two, accept=acc)
            if fixed is not None:
                body, how = fixed, f"fixed({nfix})"
                jumps = [(at, op[0] + (str(len(op[1])) if op[0] == "ins" else str(op[1]))) for at, op in where]
            else:
                how = "BAD"
        by = to_bytes(body[: 8 * (1 + length + 2)])
        key = which_key(by[1:1 + length], keys) if how != "BAD" else "?"
        rssi = 10 * np.log10(float(np.median(pw[int(qs):int(qs + nbits * sps)])) + 1e-20)
        sec = a.base_s + t
        print(f"t={t:9.4f} abs={sec:9.4f} ch{a.ch} len={length:3d} {how:9s} tried={tried:6d} key={key:7s} "
              f"jumps={[(k, e if isinstance(e, str) else round(e, 2)) for k, e in jumps][:6]} rssi={rssi:6.1f} | {by[1:1 + length].hex()}")


if __name__ == "__main__":
    main()
