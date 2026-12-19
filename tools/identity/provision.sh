#!/usr/bin/env bash
# Write the bridge's identity record (#21) over SWD: serial, EUI-64, the
# original Ethernet MAC (#39) and the auth/token credential (#59) from the
# P0 backup of the internal flash, into the identity sectors of the external
# flash, by the firmware's own record rules (src/store.c).
#
#   tools/identity/provision.sh <workdir> --backup <internal.bin>
#   tools/identity/provision.sh <workdir> --serial IB0123456789 --eui64 "00 1b c5 .." [--cred-file <file>] [--mac-file <file>]
#   --replace right after <workdir>: replace a different valid identity
#   (refused without it; the identity is meant never to change). Adding a
#   MAC or a credential to a record of the same serial and EUI-64 needs no
#   --replace; changing or removing one does.
#   The MAC: with --backup it comes from the backup (configuration page +
#   0x3a), if that holds a unicast, globally administered MAC; otherwise
#   the record has none (placeholder MAC in the firmware) and a "note:"
#   line says so. --mac-file (one line, 6 bytes in hex) after --backup only
#   fills in a MAC the backup lacks: one that differs from the backup's is
#   refused. With --serial, --mac-file gives the MAC; without it there is
#   none. --mac <hex> works too, but puts the MAC in the shell history.
#   The credential (TLV 0x0007 of the stock login, #59) comes from the
#   backup with --backup, or from --cred-file (one line, 16 bytes in hex)
#   with --serial; with it the record is version 3, and the firmware logs in
#   as the stock bridge does (auth/token only). Adding it to a record of the
#   same serial and EUI-64 needs no --replace. Neither this script nor
#   identity.tcl ever prints the credential (or the MAC): the tool's --show
#   is refused here.
#
# <workdir> must lie outside any git repository (for example
# ~/ib01-backups/identity-YYYY-MM-DD): it receives the sectors read from the
# bridge (slot A may hold stock data) and the new sector. Nothing of it may
# enter git (CLAUDE.md).
#
# Steps: build the host tool; check tanoclo's SPI stub against its address
# file; read both identity sectors (each until two reads agree); build the
# new sector with the tool (its messages go to <workdir>/make.log, masked;
# the full values need the tool's --show); ask before writing; write that one sector (the
# stub erases, programs and verifies every page); read both sectors again
# and check that the record loads as the firmware loads it; reset the
# bridge so it boots with the new record.
#
# Bench rules (docs/test-bench.md): USB power, ST-Link 3V3 wire off; OpenOCD
# only (no NRST, no connect-under-reset); no option bytes. Writes only
# 0x100000 or 0x101000 (tools/identity/identity.tcl refuses anything else).
set -euo pipefail
REPO="$(cd "$(dirname "$0")/../.." && pwd)"
STUB_DIR="${TANOCLO_PATCH:-$REPO/../tanoclo/patch_ib_firmware}"
TOOL="$REPO/build/host-tools/identity"
OCD=(openocd -f interface/stlink.cfg -f target/stm32f4x.cfg)

die() { echo "provision: $*" >&2; exit 1; }

[[ $# -ge 3 ]] || die "usage: $0 <workdir> [--replace] (--backup <internal.bin> | --serial S --eui64 HEX [--cred-file FILE]) [--mac-file FILE]"
WORK="$1"
shift
REPLACE=()
if [[ ${1:-} == --replace ]]; then
    REPLACE=(--replace)
    shift
fi
ID=("$@")
for a in "${ID[@]}"; do
    [[ $a != --show ]] || die "--show is not passed on: the tool's full output would show the MAC and the credential"
done

mkdir -p "$WORK"
WORK="$(cd "$WORK" && pwd)"
if git -C "$WORK" rev-parse --is-inside-work-tree >/dev/null 2>&1; then
    die "$WORK is inside a git repository: use a folder outside git, e.g. ~/ib01-backups/"
fi

make -C "$REPO/tools/identity" --no-print-directory >/dev/null

# The stub's symbols must be where its address file says (the TCL script
# pokes those addresses).
[[ -f $STUB_DIR/spi_stub.elf && -f $STUB_DIR/spi_stub_addrs.tcl ]] || die "no SPI stub in $STUB_DIR (set TANOCLO_PATCH)"
sym() { arm-none-eabi-nm "$STUB_DIR/spi_stub.elf" | awk -v s="$1" '$3 == s { print "0x" $1 }'; }
tclv() { awk -v s="$1" '$1 == "set" && $2 == s { print $3 }' "$STUB_DIR/spi_stub_addrs.tcl"; }
for pair in STUB_ENTRY:stub_entry BUF_ADDR:g_buf G_LEN:g_flash_len G_ADDR:g_flash_addr G_OP:g_op G_OUT:g_out; do
    v="${pair%%:*}" s="${pair##*:}"
    [[ -n $(sym "$s") && $(( $(sym "$s") )) -eq $(( $(tclv "$v") )) ]] || die "spi_stub.elf: $s is not at $v in spi_stub_addrs.tcl"
done
# identity.tcl moves OpenOCD's work area to 0x20010000; the stub must end
# below it, or verify_image's CRC routine overwrites the stub (#21).
[[ -n $(sym _end) && $(( $(sym _end) )) -le $(( 0x20010000 )) ]] || die "spi_stub.elf reaches into OpenOCD's work area at 0x20010000"

ocd() { "${OCD[@]}" -c "set ID_STUB_DIR {$STUB_DIR}" "$@" -f "$REPO/tools/identity/identity.tcl"; }

echo "provision: reading the identity sectors"
mkdir -p "$WORK/before" "$WORK/after"
ocd -c "set ID_MODE read; set ID_DIR {$WORK/before}"

OUT="$WORK/sector.bin"
rm -f "$OUT"
# The tool's messages (masked identity; the MAC only as "set") go to the
# log; the terminal gets the sector line, the masked new-record line, its
# seq and version, and the tool's notes only.
LOG="$WORK/make.log"
"$TOOL" make "${REPLACE[@]}" "${ID[@]}" "$WORK/before/slot_a.bin" "$WORK/before/slot_b.bin" "$OUT" >"$LOG" || { cat "$LOG" >&2; die "identity tool refused (see above)"; }
MSG="$(cat "$LOG")"
grep '^sector ' "$LOG"
ADDR="$(awk '$1 == "sector" { print $2 }' <<<"$MSG")"
if [[ $ADDR == none ]]; then
    echo "provision: the bridge already holds this identity: nothing written"
    exit 0
fi
[[ $ADDR == 0x100000 || $ADDR == 0x101000 ]] || die "unexpected sector '$ADDR'"
[[ $ADDR == 0x100000 ]] && echo "provision: note: slot A (0x100000) holds the stock data in a stock image; it is replaced (the backup keeps it)"

echo "provision: $(grep '^new record:' "$LOG")"
# Version 1 to 2 (#39) or to 3 (#59), and what a firmware from before #39
# or #59 still finds (for example the previous image after a rollback, #24).
grep '^adding \|^record seq\|^note:' "$LOG" | sed 's/^/provision: /' || true
grep -q '^new record:.*credential set' "$LOG" || echo "provision: note: no credential in this record: the firmware logs in with auth/key + auth/token, not as stock"
read -r -p "provision: write this identity to sector $ADDR now? [y/N] " yes
[[ $yes == y || $yes == Y ]] || die "not written"

ocd -c "set ID_MODE write; set ID_ADDR $ADDR; set ID_FILE {$OUT}"

echo "provision: reading back"
ocd -c "set ID_MODE read; set ID_DIR {$WORK/after}"
"$TOOL" check "${ID[@]}" "$WORK/after/slot_a.bin" "$WORK/after/slot_b.bin" >"$WORK/check.log" || { cat "$WORK/check.log" >&2; die "read-back check failed"; }
grep '^identity record OK' "$WORK/check.log"
# The sector not written must be as it was.
if [[ $ADDR == 0x100000 ]]; then other=slot_b.bin; mine=slot_a.bin; else other=slot_a.bin; mine=slot_b.bin; fi
cmp -s "$WORK/before/$other" "$WORK/after/$other" || die "the other slot changed"
cmp -s "$OUT" "$WORK/after/$mine" || die "the written sector does not read back as built"

echo "provision: done; resetting the bridge"
"${OCD[@]}" -c "init; reset run; shutdown"
