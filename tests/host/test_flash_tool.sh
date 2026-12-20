#!/usr/bin/env bash
# Host test of tools/flash.sh with a fake openocd (no adapter, no hardware):
# the OpenOCD commands it builds for ELFs and for raw .bin images (the
# bootloader at 0x08000000, the application at 0x08010000, told apart by
# their vector tables and the application's descriptor, not their names),
# relative paths from another folder, and its refusals of files that are
# not IB01 images, before OpenOCD starts.
# Usage: test_flash_tool.sh <scratch dir>
set -euo pipefail
T="$(realpath -m "$1")"
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
rm -rf "$T"
mkdir -p "$T/bin" "$T/img"
checks=0 fails=0
ok() { checks=$((checks + 1)); }
bad() { checks=$((checks + 1)); fails=$((fails + 1)); echo "FAIL test_flash_tool: $*"; }

# The fake records its arguments one per line.
cat >"$T/bin/openocd" <<EOF
#!/bin/sh
for a in "\$@"; do printf '%s\n' "\$a"; done >"$T/openocd-args"
EOF
chmod +x "$T/bin/openocd"
export PATH="$T/bin:$PATH"

# A raw image: vector table (sp, pc), optional BTD1 at 0x200, padded to n bytes.
le32() { printf "\\\\x%02x\\\\x%02x\\\\x%02x\\\\x%02x" $(($1 & 255)) $(($1 >> 8 & 255)) $(($1 >> 16 & 255)) $(($1 >> 24 & 255)); }
mkbin() { # file sp pc size desc(0/1)
    local f=$1
    head -c "$4" /dev/zero >"$f"
    printf "$(le32 "$2")$(le32 "$3")" | dd of="$f" conv=notrunc status=none
    if [ "$5" = 1 ]; then printf 'BTD1' | dd of="$f" bs=1 seek=512 conv=notrunc status=none; fi
}
mkbin "$T/img/boot.bin" 0x20020000 0x0800163d 6688 0
mkbin "$T/img/app.bin" 0x20020000 0x08039c55 228976 1
mkbin "$T/img/nodesc.bin" 0x20020000 0x08039c55 228976 0
mkbin "$T/img/badsp.bin" 0x08000000 0x0800163d 6688 0
mkbin "$T/img/even.bin" 0x20020000 0x0800163c 6688 0
mkbin "$T/img/far.bin" 0x20020000 0x08090001 6688 0
mkbin "$T/img/bigboot.bin" 0x20020000 0x0800163d $((64 * 1024 + 4)) 0
mkbin "$T/img/bigapp.bin" 0x20020000 0x08039c55 $((448 * 1024 + 4)) 1
head -c 7 /dev/zero >"$T/img/tiny.bin"
# Swapped names: the contents decide.
cp "$T/img/boot.bin" "$T/img/tado-bridge.bin"
cp "$T/img/app.bin" "$T/img/tado-bridge-boot.bin"
printf '\x7fELF' >"$T/img/fake.elf"
head -c 60 /dev/zero >>"$T/img/fake.elf"

# accepted <name> <expected args, | separated> <flash.sh args...>
accepted() {
    local name=$1 want=$2 got rc=0
    shift 2
    rm -f "$T/openocd-args"
    "$ROOT/tools/flash.sh" "$@" >"$T/out" 2>&1 || rc=$?
    if [[ $rc != 0 || ! -e $T/openocd-args ]]; then
        bad "$name: refused: $(head -c 300 "$T/out")"
        return
    fi
    got=$(paste -sd'|' "$T/openocd-args")
    if [[ $got == "$want" ]]; then ok; else bad "$name: got '$got', want '$want'"; fi
}

# refused <name> <expected text> <flash.sh args...>: exit non-zero, text shown, no OpenOCD.
refused() {
    local name=$1 want=$2 rc=0
    shift 2
    rm -f "$T/openocd-args"
    "$ROOT/tools/flash.sh" "$@" >"$T/out" 2>&1 || rc=$?
    if [[ $rc == 0 ]]; then
        bad "$name: accepted"
    elif [[ -e $T/openocd-args ]]; then
        bad "$name: OpenOCD was started"
    elif ! grep -qF -- "$want" "$T/out"; then
        bad "$name: no '$want' in: $(head -c 300 "$T/out")"
    else
        ok
    fi
}

cfg="-f|interface/stlink.cfg|-f|target/stm32f4x.cfg"
I=$T/img
accepted "release pair" "$cfg|-c|program {$I/boot.bin} 0x08000000 verify|-c|program {$I/app.bin} 0x08010000 verify reset exit" \
    "$I/boot.bin" "$I/app.bin"
accepted "app alone" "$cfg|-c|program {$I/app.bin} 0x08010000 verify reset exit" "$I/app.bin"
accepted "names swapped" "$cfg|-c|program {$I/tado-bridge-boot.bin} 0x08010000 verify|-c|program {$I/tado-bridge.bin} 0x08000000 verify reset exit" \
    "$I/tado-bridge-boot.bin" "$I/tado-bridge.bin"
accepted "elf" "$cfg|-c|program {$I/fake.elf} verify reset exit" "$I/fake.elf"
accepted "elf and bin" "$cfg|-c|program {$I/fake.elf} verify|-c|program {$I/app.bin} 0x08010000 verify reset exit" \
    "$I/fake.elf" "$I/app.bin"
rc=0
(cd "$T" && "$ROOT/tools/flash.sh" img/app.bin >"$T/out" 2>&1) || rc=$?
if [[ $rc == 0 ]] && grep -qxF "program {$I/app.bin} 0x08010000 verify reset exit" "$T/openocd-args"; then ok; else
    bad "relative path from another folder: $(cat "$T/out")"; fi

refused "missing" "not found" "$I/none.bin"
refused "no descriptor" "without its image descriptor" "$I/nodesc.bin"
refused "stack not in SRAM" "no IB01 vector table" "$I/badsp.bin"
refused "reset vector not Thumb" "no IB01 vector table" "$I/even.bin"
refused "reset vector elsewhere" "in neither the bootloader nor the application" "$I/far.bin"
refused "bootloader too big" "does not fit sectors 0-3" "$I/bigboot.bin"
refused "application too big" "does not fit sectors 4-7" "$I/bigapp.bin"
refused "too short" "is not an image" "$I/tiny.bin"
refused "bad second of two" "no IB01 vector table" "$I/app.bin" "$I/badsp.bin"
mkdir -p "$T/we{ird"
cp "$I/app.bin" "$T/we{ird/app.bin"
refused "brace in path" "braces in the path" "$T/we{ird/app.bin"

echo "test_flash_tool: $checks checks, $fails failed"
[ "$fails" = 0 ]
