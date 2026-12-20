#!/usr/bin/env bash
# Flash images to the IB01 over ST-Link with OpenOCD: each one is
# programmed (erasing only the sectors it covers) and verified, then the
# board is reset. No NRST on the test points: no st-flash, no
# connect-under-reset; OpenOCD resets through SYSRESETREQ
# (target/stm32f4x.cfg). Does not touch option bytes or the external
# flash: the identity, network, server record and frame counter stay.
#
# Usage: tools/flash.sh [image ...]
# Default, since P7 (#24): the bootloader (0x08000000, sectors 0-3) and the
# application (0x08010000, sectors 4-7) together, so the two always match.
# The application alone (tools/flash.sh build/tado-bridge.elf) is fine once
# a P7 bootloader is in sector 0; on a board still holding a pre-P7 image
# (linked at 0x08000000) it would leave that image's start in sectors 0-3
# with its code in sectors 4-5 overwritten, which does not boot (SWD still
# works: flash both). See docs/build.md "Bootloader and application (#24)".
#
# An image is an ELF (it carries its own address) or a raw .bin, such as
# the release files tado-bridge-boot.bin and tado-bridge.bin. A .bin gets
# its address from its contents, not its name: its vector table's initial
# stack pointer must be in SRAM and its reset vector in the bootloader's
# sectors 0-3 (written at 0x08000000, at most 64 KiB) or in the
# application's sectors 4-7, where the application also carries its
# descriptor (magic BTD1 at offset 0x200; written at 0x08010000, at most
# 448 KiB). Anything else is refused before OpenOCD starts.
set -euo pipefail

BOOT_BASE=0x08000000 BOOT_MAX=$((64 * 1024))
APP_BASE=0x08010000 APP_MAX=$((448 * 1024))
DESC_OFF=512 DESC_MAGIC=0x31445442 # "BTD1" little-endian (src/fwimg.h)

die() { echo "flash.sh: $*" >&2; exit 1; }

# The little-endian u32 at byte offset $2 of file $1, as a number.
word() { od -An -v -tu4 --endian=little -j "$2" -N 4 "$1" | tr -d ' '; }

# The flash address of a raw image, or a refusal.
bin_base() {
    local f=$1 size sp pc
    size=$(stat -c %s "$f")
    [ "$size" -ge 8 ] && [ $((size % 4)) -eq 0 ] || die "$f: $size bytes is not an image"
    sp=$(word "$f" 0)
    pc=$(word "$f" 4)
    if [ "$sp" -lt $((0x20000000)) ] || [ "$sp" -gt $((0x20020000)) ] || [ $((pc & 1)) -ne 1 ]; then
        die "$f: no IB01 vector table at its start (stack pointer $(printf 0x%08x "$sp"), reset $(printf 0x%08x "$pc"))"
    fi
    if [ "$pc" -ge $((BOOT_BASE)) ] && [ "$pc" -lt $((APP_BASE)) ]; then
        [ "$size" -le "$BOOT_MAX" ] || die "$f: a bootloader of $size bytes does not fit sectors 0-3 ($BOOT_MAX)"
        echo "$BOOT_BASE"
    elif [ "$pc" -ge $((APP_BASE)) ] && [ "$pc" -lt $((APP_BASE + APP_MAX)) ]; then
        [ "$size" -le "$APP_MAX" ] || die "$f: an application of $size bytes does not fit sectors 4-7 ($APP_MAX)"
        [ "$size" -ge $((DESC_OFF + 4)) ] && [ "$(word "$f" $DESC_OFF)" -eq $((DESC_MAGIC)) ] ||
            die "$f: an application without its image descriptor (BTD1 at 0x200)"
        echo "$APP_BASE"
    else
        die "$f: reset vector $(printf 0x%08x "$pc") is in neither the bootloader nor the application"
    fi
}

repo=$(cd "$(dirname "$0")/.." && pwd)
if [ $# -eq 0 ]; then
    set -- "$repo/build/tado-bridge-boot.elf" "$repo/build/tado-bridge.elf"
fi
args=()
i=0
for img in "$@"; do
    i=$((i + 1))
    [ -f "$img" ] || die "$img not found"
    path=$(realpath "$img")
    case $path in *[{}]*) die "$img: braces in the path are not supported" ;; esac
    if [ "$(head -c 4 "$path" | od -An -tx1 | tr -d ' ')" = 7f454c46 ]; then
        cmd="program {$path} verify"
    else
        base=$(bin_base "$path")
        echo "flash.sh: $img at $base" >&2
        cmd="program {$path} $base verify"
    fi
    if [ "$i" -eq $# ]; then
        cmd="$cmd reset exit"
    fi
    args+=(-c "$cmd")
done
exec openocd -f interface/stlink.cfg -f target/stm32f4x.cfg "${args[@]}"
