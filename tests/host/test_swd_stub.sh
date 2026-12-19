#!/usr/bin/env bash
# Host test of the SRAM stub tools/swd-read/stub.c (no hardware): both
# builds compile as tools/backup.sh and tools/swd-read/record.sh compile
# them, the read-only build has no write path (tools/backup.sh refuses an
# ELF with sector_write), the sector writer has it, and both end below
# OpenOCD's work area at 0x20018000 (stub.ld). Skipped without the Arm
# toolchain.
# Usage: test_swd_stub.sh <scratch dir>
set -euo pipefail
T="$1"
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
if ! command -v arm-none-eabi-gcc >/dev/null || ! command -v arm-none-eabi-nm >/dev/null; then
    echo "test_swd_stub: no arm-none-eabi-gcc: skipped"
    exit 0
fi
rm -rf "$T"
mkdir -p "$T"
fails=0
checks=0
ok() { checks=$((checks + 1)); }
bad() { checks=$((checks + 1)); fails=$((fails + 1)); echo "FAIL test_swd_stub: $*"; }
expect() { if eval "$1"; then ok; else bad "$1"; fi; }

cc() { # out extra-flags...
    local out=$1
    shift
    arm-none-eabi-gcc -mcpu=cortex-m4 -mthumb -Os -ffreestanding -nostdlib -nostartfiles \
        -Wall -Wextra -Werror "$@" -T "$ROOT/tools/swd-read/stub.ld" -o "$out" \
        "$ROOT/tools/swd-read/stub.c" 2>"$out.log"
}
sym() { arm-none-eabi-nm "$1" | awk -v s="$2" '$3 == s { print "0x" $1 }'; }

expect 'cc "$T/read.elf"'
expect 'cc "$T/write.elf" -DSTUB_SECTOR_WRITE -I "$ROOT/src"'
expect '[[ -z $(sym "$T/read.elf" sector_write) && -n $(sym "$T/write.elf" sector_write) ]]'
for e in read write; do
    for s in stub_entry stub_idle mbox buf _end; do
        expect '[[ -n $(sym "$T/$e.elf" $s) ]]'
    done
    expect '(( $(sym "$T/$e.elf" _end) <= 0x20018000 ))'
done

echo "test_swd_stub: $checks checks, $fails failed"
[[ $fails == 0 ]]
