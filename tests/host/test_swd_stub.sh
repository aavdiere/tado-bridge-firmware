#!/usr/bin/env bash
# Host test of the SRAM stub tools/swd-read/stub.c (no hardware): its three
# builds compile as tools/backup.sh, tools/swd-read/record.sh and
# tools/restore.sh compile them; the read-only build has no write path
# (tools/backup.sh refuses an ELF with sector_write, sector_put or
# flash_crc), the record writer has only its own and the full-chip writer
# only its own; the two writer builds cannot be combined; all end below
# OpenOCD's work area at 0x20018000 (stub.ld), with the mailbox size each
# Tcl script reads. Then the opcode, address and CRC rules of every build
# (tools/swd-read/stub_policy.h) on the host, test_swd_policy.c built three
# times; the stub's CRC against tools/swd-read/crc32.py, the host side of
# restore.sh; and the shell scripts parse (bash -n). The stub builds are
# skipped without the Arm toolchain.
# Usage: test_swd_stub.sh <scratch dir>
set -euo pipefail
T="$1"
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
HOSTCC="${CC:-cc}"
rm -rf "$T"
mkdir -p "$T"
fails=0
checks=0
ok() { checks=$((checks + 1)); }
bad() { checks=$((checks + 1)); fails=$((fails + 1)); echo "FAIL test_swd_stub: $*"; }
expect() { if eval "$1"; then ok; else bad "$1"; fi; }

# --- the stub builds ---------------------------------------------------------

if command -v arm-none-eabi-gcc >/dev/null && command -v arm-none-eabi-nm >/dev/null; then
    stubcc() { # out extra-flags...
        local out=$1
        shift
        arm-none-eabi-gcc -mcpu=cortex-m4 -mthumb -Os -ffreestanding -nostdlib -nostartfiles \
            -Wall -Wextra -Werror "$@" -T "$ROOT/tools/swd-read/stub.ld" -o "$out" \
            "$ROOT/tools/swd-read/stub.c" 2>"$out.log"
    }
    sym() { arm-none-eabi-nm "$1" | awk -v s="$2" '$3 == s { print "0x" $1 }'; }
    symsize() { arm-none-eabi-nm -S "$1" | awk -v s="$2" '$4 == s { print "0x" $2 }'; }

    expect 'stubcc "$T/read.elf"'
    expect 'stubcc "$T/write.elf" -DSTUB_SECTOR_WRITE -I "$ROOT/src"'
    expect 'stubcc "$T/full.elf" -DSTUB_FULL_WRITE'
    expect '! stubcc "$T/both.elf" -DSTUB_SECTOR_WRITE -DSTUB_FULL_WRITE -I "$ROOT/src"'
    expect 'grep -q "two different stub builds" "$T/both.elf.log"'
    expect '[[ -z $(sym "$T/read.elf" sector_write) && -z $(sym "$T/read.elf" sector_put) && -z $(sym "$T/read.elf" flash_crc) ]]'
    expect '[[ -n $(sym "$T/write.elf" sector_write) && -z $(sym "$T/write.elf" sector_put) && -z $(sym "$T/write.elf" flash_crc) ]]'
    expect '[[ -z $(sym "$T/full.elf" sector_write) && -n $(sym "$T/full.elf" sector_put) && -n $(sym "$T/full.elf" flash_crc) ]]'
    for e in read write full; do
        for s in stub_entry stub_idle mbox buf _end; do
            expect '[[ -n $(sym "$T/$e.elf" $s) ]]'
        done
        expect '(( $(sym "$T/$e.elf" _end) <= 0x20018000 ))'
    done
    # backup.tcl reads 7 words, record.tcl 10, restore.tcl 12.
    expect '(( $(symsize "$T/read.elf" mbox) == 40 && $(symsize "$T/write.elf" mbox) == 40 ))'
    expect '(( $(symsize "$T/full.elf" mbox) == 48 ))'
else
    echo "test_swd_stub: no arm-none-eabi-gcc: stub builds skipped"
fi

# --- the rules, on the host ----------------------------------------------------

pol() { # out defines...
    local out=$1
    shift
    "$HOSTCC" -std=c11 -O1 -g -Wall -Wextra -Werror -Wundef -Wshadow -Wconversion \
        -Wno-sign-conversion -fsanitize=address,undefined -fno-sanitize-recover=all \
        -I "$ROOT/tools/swd-read" -I "$ROOT/src" -I "$ROOT/tests/host" "$@" \
        -o "$out" "$ROOT/tests/host/test_swd_policy.c" 2>"$out.log"
}
expect 'pol "$T/pol-read"'
expect 'pol "$T/pol-record" -DSTUB_SECTOR_WRITE'
expect 'pol "$T/pol-full" -DSTUB_FULL_WRITE'
for b in read record full; do
    if [[ -x $T/pol-$b ]]; then
        if "$T/pol-$b" >"$T/pol-$b.out" 2>&1; then ok; else bad "test_swd_policy ($b): $(grep FAIL "$T/pol-$b.out" | head -n 5)"; fi
        cat "$T/pol-$b.out"
    fi
done

# The stub's CRC (stub_policy.h) and the host's (crc32.py) agree, per 4 KB
# block and over the whole file, also for a last block that is short.
head -c $((3 * 4096 + 100)) /dev/urandom >"$T/crc.bin"
head -c 4096 /dev/zero | tr '\0' '\377' >>"$T/crc.bin"
if [[ -x $T/pol-full ]]; then
    "$T/pol-full" crc "$T/crc.bin" >"$T/crc.c"
    python3 -I "$ROOT/tools/swd-read/crc32.py" "$T/crc.bin" | grep -v '^blank ' >"$T/crc.py"
    expect 'cmp -s "$T/crc.c" "$T/crc.py"'
    expect '[[ $(wc -l <"$T/crc.c") == 6 ]]'
fi
printf 123456789 >"$T/check.bin"
expect '[[ $(python3 -I "$ROOT/tools/swd-read/crc32.py" "$T/check.bin" | head -n 1) == 0x0376e6e7 ]]'
expect '[[ $(python3 -I "$ROOT/tools/swd-read/crc32.py" "$T/check.bin" | tail -n 1) == "blank 0xaf19d570" ]]'

# --- the scripts parse ---------------------------------------------------------

for s in tools/backup.sh tools/restore.sh tools/swd-read/record.sh tools/swd-read/restore-prep.sh; do
    expect 'bash -n "$ROOT/$s"'
done
if command -v shellcheck >/dev/null; then
    for s in tools/backup.sh tools/restore.sh tools/swd-read/restore-prep.sh; do
        expect 'shellcheck -S warning "$ROOT/$s"'
    done
fi

echo "test_swd_stub: $checks checks, $fails failed"
[[ $fails == 0 ]]
