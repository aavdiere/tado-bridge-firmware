#!/usr/bin/env python3
"""CRC of a backup file, as the SRAM stub's CMD_CRC computes it on the
bridge (tools/swd-read/stub_policy.h, crc32_update()): CRC-32/MPEG-2,
polynomial 0x04C11DB7, MSB first, initial value 0xFFFFFFFF, no reflection,
no final XOR (check value 0x0376E6E7 for b"123456789"). It is also the CRC
of OpenOCD's verify_image_checksum.

Usage: crc32.py FILE
Prints the CRC of each 4096-byte block of FILE, one per line as 0x%08x,
then "all 0x%08x" for the whole file and "blank 0x%08x" for a 4096-byte
block of 0xFF (an erased sector). Run by tools/restore.sh for
tools/swd-read/restore.tcl; tests/host/test_swd_stub.sh compares it with
the stub's C code. The output depends on the backup's contents: it stays in
restore.sh's private work folder and is never printed or logged.
"""
import sys

POLY = 0x04C11DB7
INIT = 0xFFFFFFFF
BLOCK = 4096


def table():
    t = []
    for i in range(256):
        c = i << 24
        for _ in range(8):
            c = ((c << 1) ^ POLY) if c & 0x80000000 else (c << 1)
            c &= 0xFFFFFFFF
        t.append(c)
    return t


TAB = table()


def crc(data, c=INIT):
    tab = TAB
    for b in data:
        c = ((c << 8) & 0xFFFFFFFF) ^ tab[(c >> 24) ^ b]
    return c


def main(argv):
    if len(argv) != 2:
        sys.stderr.write("usage: crc32.py FILE\n")
        return 2
    with open(argv[1], "rb") as f:
        data = f.read()
    out = []
    whole = INIT
    for off in range(0, len(data), BLOCK):
        block = data[off:off + BLOCK]
        out.append("0x%08x" % crc(block))
        whole = crc(block, whole)
    out.append("all 0x%08x" % whole)
    out.append("blank 0x%08x" % crc(b"\xff" * BLOCK))
    sys.stdout.write("\n".join(out) + "\n")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
