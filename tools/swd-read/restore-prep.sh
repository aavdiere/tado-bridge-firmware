#!/usr/bin/env bash
# The work files of a restore, run by tools/restore.sh (not meant to be run
# by hand) on its private copies of a backup, whose SHA-256 it has checked:
# WORK/internal.bin (512 KiB) and WORK/external.bin (2 MiB). Writes what
# tools/swd-read/restore.tcl reads:
#   int/p000.bin .. int/p127.bin   the internal flash in 4 KB pieces
#   int/s0.bin .. int/s7.bin       its 8 sectors (rm0383.txt:2020-2031)
#   int/ffs0.bin .. int/ffs7.bin   blank (0xFF) sectors of the same sizes
#   ff4k.bin                       a blank 4 KB piece
#   ext/x000.bin .. ext/x511.bin   the external flash in 4 KB sectors
#   ext-crc.txt                    tools/swd-read/crc32.py of external.bin
#   ctr.txt                        the backup's frame counter log: "blank",
#                                  or its highest valid reserved_until (-1
#                                  if no entry is valid)
#   code.bin is restore.sh's (it needs the stub).
# Every file holds backup data (keys among it): WORK must be private
# (restore.sh: mktemp -d, umask 077) and is deleted by restore.sh.
#
# Usage: tools/swd-read/restore-prep.sh WORK
set -euo pipefail
umask 077

[ $# -eq 1 ] || { echo "usage: $0 WORK" >&2; exit 2; }
w=$1
here=$(cd "$(dirname "$0")" && pwd)
[ "$(stat -c %s "$w/internal.bin")" = 524288 ] || { echo "$w/internal.bin is not 512 KiB" >&2; exit 1; }
[ "$(stat -c %s "$w/external.bin")" = 2097152 ] || { echo "$w/external.bin is not 2 MiB" >&2; exit 1; }

rm -rf "$w/int" "$w/ext"
mkdir -p "$w/int" "$w/ext"
split -b 4096 -a 3 -d --additional-suffix=.bin "$w/internal.bin" "$w/int/p"
split -b 4096 -a 3 -d --additional-suffix=.bin "$w/external.bin" "$w/ext/x"

blank() { head -c "$1" /dev/zero | tr '\0' '\377'; }
blank 4096 >"$w/ff4k.bin"
# Sector n: first 4 KB piece, number of pieces (16, 16, 16, 16, 64, 128,
# 128, 128 KB).
first=(0 4 8 12 16 32 64 96)
count=(4 4 4 4 16 32 32 32)
for n in 0 1 2 3 4 5 6 7; do
    dd if="$w/internal.bin" of="$w/int/s$n.bin" bs=4096 skip="${first[$n]}" count="${count[$n]}" status=none
    blank $((count[n] * 4096)) >"$w/int/ffs$n.bin"
done

python3 -I "$here/crc32.py" "$w/external.bin" >"$w/ext-crc.txt"

# The counter log, 0x104000-0x105FFF (src/flash_layout.h): 8-byte entries,
# reserved_until (u32 little-endian) then its inverse, valid if they match
# (src/store.c ctr_scan(); docs/design.md "Counter log"). The value stays in
# this private folder; restore.tcl compares the bridge's with it.
python3 -I -c '
import struct, sys
d = open(sys.argv[1], "rb").read()[0x104000:0x106000]
if d == b"\xff" * len(d):
    print("blank")
else:
    vals = [v for v, w in struct.iter_unpack("<II", d) if v ^ w == 0xFFFFFFFF]
    print(max(vals) if vals else -1)
' "$w/external.bin" >"$w/ctr.txt"

# Everything there, at the right size.
[ "$(find "$w/int" -name 'p*.bin' -size 4096c | wc -l)" = 128 ] || { echo "internal pieces missing" >&2; exit 1; }
[ "$(find "$w/ext" -name 'x*.bin' -size 4096c | wc -l)" = 512 ] || { echo "external sectors missing" >&2; exit 1; }
[ "$(wc -l <"$w/ext-crc.txt")" = 514 ] || { echo "ext-crc.txt incomplete" >&2; exit 1; }
grep -qxE 'blank|-1|[0-9]+' "$w/ctr.txt" || { echo "ctr.txt incomplete" >&2; exit 1; }
cat "$w"/int/s{0,1,2,3,4,5,6,7}.bin | cmp -s - "$w/internal.bin" \
    || { echo "the internal sectors do not add up to internal.bin" >&2; exit 1; }
cat "$w"/int/p*.bin | cmp -s - "$w/internal.bin" \
    || { echo "the internal pieces do not add up to internal.bin" >&2; exit 1; }
cat "$w"/ext/x*.bin | cmp -s - "$w/external.bin" \
    || { echo "the external sectors do not add up to external.bin" >&2; exit 1; }
