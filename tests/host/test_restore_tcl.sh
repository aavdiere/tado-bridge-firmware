#!/usr/bin/env bash
# Host test of the restore phases tools/swd-read/restore.tcl against a
# simulated bridge (restore_sim.tcl), in OpenOCD's own Tcl with no adapter
# or target configured: nothing reaches hardware. A made-up backup and a
# made-up bridge that differs from it in chosen places (internal sectors
# that need an erase and ones that do not, external sectors in the update
# slots and in the records, a frame counter log ahead of the backup's) go
# through check, erase0, ext, int and final, with a stop, a resume, and
# failures and their retries (a read-back error, ST_VERIFY, which
# read_memory returns as "0xe", as OpenOCD does). Refusals before any
# write: unique ID, option bytes, block protection, counter log, xPSR. The
# test checks the counts, the order (internal sector 0 erased first, its
# piece 0 written last), that the bridge ends equal to the backup, and
# that nothing restore.tcl must never do happened (a reset run, option
# bytes, any flash command but probe, list, erase_sector and write_bank,
# any memory write but the stub's mailbox). Also runs
# tools/swd-read/restore-prep.sh, which makes the work files. Skipped
# without openocd.
# Usage: test_restore_tcl.sh <scratch dir>
set -euo pipefail
T="$(realpath -m "$1")"
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
HERE="$ROOT/tests/host"
if ! command -v openocd >/dev/null; then
    echo "test_restore_tcl: no openocd: skipped"
    exit 0
fi
rm -rf "$T"
mkdir -p "$T/work" "$T/sim"
fails=0
checks=0
ok() { checks=$((checks + 1)); }
bad() { checks=$((checks + 1)); fails=$((fails + 1)); echo "FAIL test_restore_tcl: $*"; }
expect() { if eval "$1"; then ok; else bad "$1"; fi; }

# The backup (B) and the bridge (S), and their block tags.
python3 -I - "$T" "$ROOT/tools/swd-read" <<'EOF'
import hashlib, os, random, sys
t, tools = sys.argv[1], sys.argv[2]
sys.path.insert(0, tools)
import crc32
rnd = random.Random(20261220)
def r(n): return bytes(rnd.getrandbits(8) for _ in range(n))
FF = b"\xff" * 4096
# Internal sectors as 4 KB pieces: 4 4 4 4 16 32 32 32.
first = [0, 4, 8, 12, 16, 32, 64, 96]
count = [4, 4, 4, 4, 16, 32, 32, 32]
# Sectors 0-5 random, sector 6 half random and half blank, sector 7 blank.
bi = [r(4096) for _ in range(80)] + [FF] * 48
assert len(bi) == 128
si = list(bi)
for i in range(4): si[i] = r(4096)                   # s0 differs: erase
for i in range(8, 12): si[i] = FF                    # s2 blank: 4 to write
si[14] = FF; si[15] = FF                             # s3 half: 2 to write, no erase
si[20] = r(4096)                                     # s4 one piece: erase
si[100] = r(4096)                                    # s7 one piece: erase
def ctrlog(top):
    # Counter log entries (src/store.c): reserved_until LE, then its inverse.
    import struct
    d = b"".join(struct.pack("<II", v, v ^ 0xFFFFFFFF) for v in range(4096, top + 1, 4096))
    return d + b"\xff" * (4096 - len(d))
be = [r(4096) for _ in range(300)] + [FF] * 212
be[260] = ctrlog(5 * 4096); be[261] = FF             # the backup's counter log
se = list(be)
for i in range(0, 10): se[i] = r(4096)               # slots, differ
for i in range(10, 20): se[i] = FF                   # slots, blank on the bridge
for i in range(300, 305): se[i] = r(4096)            # records area (backup blank)
se[260] = ctrlog(9 * 4096)                           # the bridge's log is ahead
def tag(b): return hashlib.sha256(b).hexdigest()[:12]
os.makedirs(t + "/work", exist_ok=True)
open(t + "/work/internal.bin", "wb").write(b"".join(bi))
open(t + "/work/external.bin", "wb").write(b"".join(be))
open(t + "/sim/int.txt", "w").write("\n".join(tag(b) for b in si) + "\n")
open(t + "/sim/ext.txt", "w").write("\n".join(tag(b) for b in se) + "\n")
open(t + "/bext.txt", "w").write(" ".join(tag(b) for b in be))
crcs = {}
for b in bi + si + be + se + [FF]:
    crcs[tag(b)] = "0x%08x" % crc32.crc(b)
with open(t + "/sim/crcof.tcl", "w") as f:
    for k, v in crcs.items():
        f.write("set CRCOF(%s) %s\n" % (k, v))
    f.write("set CRCOF(garbage) 0x0badbeef\nset HB %s\n" % tag(FF))
    import struct
    for b in (be[260], se[260], FF):
        f.write("set WORDS(%s) {%s}\n" % (tag(b), " ".join("0x%08x" % x for x in struct.unpack("<1024I", b))))
EOF

expect '"$ROOT/tools/swd-read/restore-prep.sh" "$T/work" >"$T/prep.log" 2>&1'
expect '[[ $(sed -n 513p "$T/work/ext-crc.txt") == "all "* && $(sed -n 514p "$T/work/ext-crc.txt") == "blank 0xaf19d570" ]]'
expect '[[ $(cat "$T/work/ctr.txt") == 20480 ]]'

# Tags of every work file, for the simulation.
python3 -I - "$T" <<'EOF'
import hashlib, os, sys
t = sys.argv[1]
w = t + "/work"
with open(t + "/sim/files.tcl", "w") as f:
    for d in ("", "int", "ext"):
        for n in sorted(os.listdir(os.path.join(w, d))):
            p = os.path.join(w, d, n)
            if not n.endswith(".bin") or not os.path.isfile(p):
                continue
            data = open(p, "rb").read()
            tags = [hashlib.sha256(data[o:o + 4096]).hexdigest()[:12] for o in range(0, len(data), 4096)]
            f.write("set FILES(%s) {%s}\n" % (p, " ".join(tags)))
    f.write("set BEXT {%s}\n" % open(t + "/bext.txt").read().strip())
    all_ = [l.split()[1] for l in open(w + "/ext-crc.txt") if l.startswith("all ")][0]
    f.write("set XALL %s\n" % all_)
    f.write(open(t + "/sim/crcof.tcl").read())
EOF
cp "$T/sim/int.txt" "$T/sim/int0.txt"
cp "$T/sim/ext.txt" "$T/sim/ext0.txt"

OB='0x5510aaef 0x5510aaef 0x80007fff 0x80007fff'
BRIDGE_UID='0x11111111 0x22222222 0x33333333'
CTR=$(cat "$T/work/ctr.txt")
REWIND=0
# phase <name> [uid]: one OpenOCD session; output in $T/<name>.out.
phase() {
    local ph=$1 uid=${2-$BRIDGE_UID}
    timeout 120 openocd -c "gdb_port disabled; telnet_port disabled; tcl_port disabled" \
        -c "set SIM_DIR {$T/sim}" -f "$HERE/restore_sim.tcl" \
        -c "set R_PHASE $ph; set R_SPEED 480; set R_DIR {$T/work}; set R_STOP {$T/stop}" \
        -c "set R_ELF {$T/stub.elf}; set R_CODE {$T/work/code.bin}" \
        -c "set R_ENTRY 0x20000001; set R_MBOX 0x200007c0; set R_BUF 0x200007f0" \
        -c "set R_OB {$OB}; set R_UID {$uid}; set R_CTR {$CTR}; set R_REWIND $REWIND" \
        -f "$ROOT/tools/swd-read/restore.tcl" >"$T/$ph.out" 2>&1 || true
    grep '^RESTORE ' "$T/$ph.out" >"$T/$ph.r" || true
}
# OpenOCD runs -c and -f in the order given: the simulation first, then
# restore.tcl's variables, then restore.tcl.
has() { grep -qx -- "$2" "$T/$1.r"; }
no_violation() { ! grep -q VIOLATION "$T/sim/ops.txt"; }

# 1. check: read-only, counts (the bridge's counter log is ahead: allowed
#    here with R_REWIND, refused below).
REWIND=1
phase check
expect 'has check "RESTORE DONE"'
expect 'has check "RESTORE S0 differs"'
expect 'has check "RESTORE INT 0 4 4 1"'
expect 'has check "RESTORE INT 1 0 4 0"'
expect 'has check "RESTORE INT 2 4 4 0"'
expect 'has check "RESTORE INT 3 2 4 0"'
expect 'has check "RESTORE INT 4 1 16 1"'
expect 'has check "RESTORE INT 7 1 32 1"'
expect 'has check "RESTORE EXT 26 20 6"'
expect 'has check "RESTORE COUNTER rewind-allowed"'
expect 'has check "RESTORE JEDEC c2 28 15"'
expect '! grep -qE "erase|write|program" "$T/sim/ops.txt"'
expect 'cmp -s "$T/sim/int.txt" "$T/sim/int0.txt" && cmp -s "$T/sim/ext.txt" "$T/sim/ext0.txt"'
REWIND=0

# 2. Refused before anything is written: the counter log ahead, another
#    bridge, other option bytes, block protection on, xPSR not taking the
#    Thumb bit. A backup with a blank counter log is not compared.
phase check
expect 'grep -q "^RESTORE FAIL counter " "$T/check.r"'
expect '! grep -qE "^RESTORE (NOTE|FAIL).*(20480|40960|0x5000|0xa000|0x9000)" "$T/check.r"'
CTR= phase check
expect 'has check "RESTORE COUNTER not-checked" && has check "RESTORE DONE"'
phase check '0x11111111 0x22222222 0x33333334'
expect 'grep -q "^RESTORE FAIL uid " "$T/check.r"'
echo 'set SIM(sr) 0x0c' >"$T/sim/faults.tcl"
phase check
expect 'grep -q "^RESTORE FAIL protected the external flash.s block protection is on (status register 0x0c) and 26 sectors differ" "$T/check.r"'
echo 'set SIM(xpsr) 0x00000000' >"$T/sim/faults.tcl"
phase check
expect 'grep -q "^RESTORE FAIL transfer xPSR does not read back" "$T/check.r"'
echo 'set SIM(ob) {0x5510aaef 0x5510aaef 0x80007fff 0x80006fff}' >"$T/sim/faults.tcl"
phase erase0
expect 'grep -q "^RESTORE FAIL optbytes " "$T/erase0.r"'
rm "$T/sim/faults.tcl"
expect '! grep -qE "erase|write|program" "$T/sim/ops.txt"'

# 3. erase0: sector 0 first; the stub's INIT ran in this phase too.
phase erase0
expect 'has erase0 "RESTORE DONE"'
expect 'has erase0 "RESTORE JEDEC c2 28 15"'
expect '[[ $(grep -E "erase|write|program" "$T/sim/ops.txt") == "int erase 0" ]]'

# 4. ext, stopped after 7 writes, then resumed with a read-back error
#    (ST_VERIFY, 14, read back as "0xe") on one sector and a hang on
#    another: both retried, the hang after a reset init.
echo 'set SIM(stop_after) 7' >"$T/sim/faults.tcl"
phase ext
expect 'has ext "RESTORE STOPPED"'
expect '[[ $(grep -c "^ext write" "$T/sim/ops.txt") == 7 ]]'
rm -f "$T/stop"
printf 'set SIM(sector_fail,12) 1\nset SIM(hang,301) 1\n' >"$T/sim/faults.tcl"
resets=$(grep -c "^reset init$" "$T/sim/ops.txt")
phase ext
expect 'has ext "RESTORE DONE"'
expect 'grep -q "^RESTORE RETRY ext try 1: stub status 14 (read-back differs) at 0x00c000" "$T/ext.r"'
expect 'grep -q "^RESTORE RETRY stub command 4 at 0x12d000" "$T/ext.r"'
expect '(( $(grep -c "^reset init$" "$T/sim/ops.txt") == resets + 2 ))'   # the connect, the reload
# 26 sectors differ: 7 written before the stop, 19 now.
expect 'has ext "RESTORE WROTE ext 19 written, 493 already equal"'
expect '[[ $(sed -n 1,512p "$T/sim/ext.txt" | tr "\n" " " | sed "s/ $//") == "$(cat "$T/bext.txt")" ]]'
rm "$T/sim/faults.tcl"

# 5. int: a piece write fails and leaves garbage: the phase stops; run
#    again, it erases that sector and finishes; piece 0 last.
echo 'set SIM(wfail,9) 1' >"$T/sim/faults.tcl"
phase int
expect 'grep -q "^RESTORE FAIL flash internal piece 0x08009000 failed and is not blank" "$T/int.r"'
rm "$T/sim/faults.tcl"
phase int
expect 'has int "RESTORE DONE"'
expect 'grep -qx "int erase 2" "$T/sim/ops.txt"'
expect '[[ $(grep -E "^int (write|erase)" "$T/sim/ops.txt" | tail -n 1) == "int write 0" ]]'
expect '[[ $(grep -E "^int erase" "$T/sim/ops.txt" | tr "\n" " ") == "int erase 0 int erase 2 int erase 4 int erase 7 " ]]'
# Writes: s2 pieces 8 and 9 (failed), then after the erase s2 4, s3 2, s4
# all 16 (erased), s7 none (the backup has it blank), s0 4.
expect '[[ $(grep -c "^int write" "$T/sim/ops.txt") == 28 ]]'

# 6. final and a second check: everything equal, the counter log no
#    longer ahead.
phase final
expect 'has final "RESTORE DONE"'
phase check
expect 'has check "RESTORE EXT 0 0 0"'
expect 'has check "RESTORE S0 equal"'
expect 'has check "RESTORE COUNTER not-ahead"'
expect '[[ $(grep -c "^RESTORE INT [0-7] 0 " "$T/check.r") == 8 ]]'

# 7. erase0 also erases a sector 0 that equals the backup (restore.sh runs
#    it whenever anything differs); int writes it back.
: >"$T/sim/ops.txt"
phase erase0
expect 'has erase0 "RESTORE S0 equal" && has erase0 "RESTORE DONE"'
expect 'grep -qx "int erase 0" "$T/sim/ops.txt"'
phase int
expect 'has int "RESTORE WROTE int 0" && has int "RESTORE DONE"'
expect '[[ $(grep -c "^int write" "$T/sim/ops.txt") == 4 ]]'
phase final
expect 'has final "RESTORE DONE"'

# 8. final finds a garbled external sector; ext with block protection on.
echo 'set SIM(xgarble,77) 1' >"$T/sim/faults.tcl"
phase final
expect 'grep -q "^RESTORE FAIL final the external flash does not equal external.bin (sectors: 0x04d000)" "$T/final.r"'
printf 'set SIM(xgarble,77) 1\nset SIM(protected) 1\n' >"$T/sim/faults.tcl"
phase ext
expect 'grep -q "^RESTORE FAIL protected " "$T/ext.r"'
rm "$T/sim/faults.tcl"

# 9. Never, in any of these sessions; and every session loaded the stub.
expect no_violation
for f in "$T"/*.r; do
    expect '! grep -q "FAIL unexpected" "$f"'
done

echo "test_restore_tcl: $checks checks, $fails failed"
[[ $fails == 0 ]]
