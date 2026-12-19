#!/usr/bin/env bash
# Write the bridge's identity record over SWD: serial, EUI-64, the original
# Ethernet MAC and the auth/token credential from the backup of the internal
# flash, into the identity sectors of the external flash (0x100000,
# 0x101000), by the firmware's own record rules (src/store.c).
#
#   tools/identity/provision.sh <workdir> --backup <internal.bin> [--yes]
#   tools/identity/provision.sh <workdir> --serial IB0123456789 --eui64 "00 1b c5 .." [--cred-file <file>] [--mac-file <file>] [--yes]
#   --replace: replace a different valid identity (refused without it; the
#   identity is meant never to change). Adding a MAC or a credential to a
#   record of the same serial and EUI-64 needs no --replace; changing or
#   removing one does.
#   --yes: write without asking. Without it the script asks, so it must run
#   in an interactive terminal.
#   The MAC: with --backup it comes from the backup (configuration page +
#   0x3a), if that holds a unicast, globally administered MAC; otherwise
#   the record has none (placeholder MAC in the firmware) and a "note:"
#   line says so. --mac-file (one line, 6 bytes in hex) after --backup only
#   fills in a MAC the backup lacks: one that differs from the backup's is
#   refused. With --serial, --mac-file gives the MAC; without it there is
#   none. --mac <hex> works too, but puts the MAC in the shell history.
#   The credential comes from the backup with --backup, or from --cred-file
#   (one line, 16 bytes in hex) with --serial. Neither this script nor the
#   tool prints the credential or the MAC: the tool's --show is refused here.
#
# <workdir> must lie outside any git repository (for example
# ~/ib01-backups/identity-YYYY-MM-DD): it receives the sectors read from the
# bridge (they may hold stock data), the new sector and the logs. Nothing of
# it may enter git (CLAUDE.md).
#
# Steps: build the host tool and check the input with it; build our SRAM
# stub (tools/swd-read/record.sh); read both identity sectors (each until
# two reads agree); build the new sector with the tool (its messages go to
# <workdir>/make.log, masked); ask; write that one sector (the stub erases,
# programs and verifies it, then both sectors are read again); check that
# the record loads as the firmware loads it, that the written sector reads
# back as built and that the other one did not change. Every SWD session
# ends with a reset, so the bridge runs its own firmware again, also after
# an error or Ctrl-C.
#
# Bench rules (docs/test-bench.md): USB power, ST-Link 3V3 wire off; OpenOCD
# only (no NRST, no connect-under-reset); no option bytes. Writes only
# 0x100000 or 0x101000 (tools/swd-read/record.tcl and the stub refuse
# anything else).
set -euo pipefail
umask 077
REPO="$(cd "$(dirname "$0")/../.." && pwd)"
PROG=provision
TOOL="$REPO/build/host-tools/identity"
# shellcheck source=../swd-read/record.sh
. "$REPO/tools/swd-read/record.sh"

usage="usage: $0 <workdir> [--replace] [--yes] (--backup <internal.bin> | --serial S --eui64 HEX [--cred-file FILE]) [--mac-file FILE]
       $0 --show-serial <internal.bin>"
# --show-serial: print the bridge's serial from the backup, to register the
# bridge in tanoclo (docs/install.md step 7). Nothing else, no SWD.
if [[ ${1:-} == --show-serial ]]; then
    [[ $# -eq 2 && -f $2 ]] || die "$usage"
    build_log="$(mktemp)"
    make -C "$REPO/tools/identity" --no-print-directory >"$build_log" 2>&1 \
        || { cat "$build_log" >&2; rm -f "$build_log"; die "building the identity tool failed"; }
    rm -f "$build_log"
    exec "$TOOL" serial "$2"
fi
[[ $# -ge 3 ]] || die "$usage"
WORK="$1"
shift
REPLACE=()
YES=0
ID=()
for a in "$@"; do
    case $a in
        --show)    die "--show is not passed on: the tool's full output would show the MAC and the credential" ;;
        --replace) REPLACE=(--replace) ;;
        --yes)     YES=1 ;;
        *)         ID+=("$a") ;;
    esac
done
[[ ${#ID[@]} -ge 2 ]] || die "$usage"

mkdir -p "$WORK"
WORK="$(cd "$WORK" && pwd)"
if git -C "$WORK" rev-parse --is-inside-work-tree >/dev/null 2>&1; then
    die "$WORK is inside a git repository: use a folder outside git, e.g. ~/ib01-backups/"
fi

make -C "$REPO/tools/identity" --no-print-directory >"$WORK/build.log" 2>&1 \
    || die "the identity tool did not build; see $WORK/build.log"

# The input, checked before the bridge is touched: the record built over
# two blank sectors.
blank="$WORK/blank.bin"
head -c 4096 /dev/zero | LC_ALL=C tr '\0' '\377' >"$blank"
if ! "$TOOL" make "${ID[@]}" "$blank" "$blank" "$WORK/dry.bin" >"$WORK/make.log" 2>&1; then
    grep -v '^note: .*firmware that reads only' "$WORK/make.log" | sed 's/^/  /' >&2
    die "the identity tool refused the input (see above)"
fi
rm -f "$WORK/dry.bin"

if [[ $YES == 0 && ! -t 0 ]]; then
    die "run this in an interactive terminal; it asks before writing (or add --yes)"
fi

swd_prepare "$WORK"
rm -rf "$WORK/before" "$WORK/after"
swd_session "Reading the identity sectors from the bridge" read identity "$WORK/before"

OUT="$WORK/sector.bin"
rm -f "$OUT"
# The tool's messages go to the log (masked identity; the MAC only as
# "set"). The terminal gets what is on the bridge, what will be written,
# and the notes that matter for it.
LOG="$WORK/make.log"
if ! "$TOOL" make "${REPLACE[@]}" "${ID[@]}" "$WORK/before/slot_a.bin" "$WORK/before/slot_b.bin" "$OUT" >"$LOG" 2>&1; then
    sed 's/^/  /' "$LOG" >&2
    die "the identity tool refused (see above)"
fi
ADDR="$(awk '$1 == "sector" { print $2 }' "$LOG")"
now="$(sed -n 's/^bridge now: record seq [0-9]*, version [0-9]*: *//p' "$LOG")"
say "On the bridge now: ${now:-no identity record}"
if [[ $ADDR == none ]]; then
    say "The bridge already holds this identity: nothing to write."
    exit 0
fi
[[ $ADDR == 0x100000 || $ADDR == 0x101000 ]] || die "unexpected sector '$ADDR'"
say "To write, sector $ADDR: $(sed -n 's/^new record: *//p' "$LOG")"
sed -n 's/^\(adding .*\) (version [0-9]* to [0-9]*)$/  \1/p' "$LOG" >&2
grep '^note: ' "$LOG" | grep -v 'firmware that reads only' | sed 's/^/  /' >&2 || true
if grep -q '^new record:.*no credential' "$LOG" && ! grep -q '^note: no credential' "$LOG"; then
    say "  note: no credential in this record: the bridge logs in with auth/key + auth/token, not as the stock bridge does"
fi
if [[ $YES == 0 ]]; then
    read -r -p "Write this identity to the bridge now? [y/N] " yes || { yes=; echo >&2; }
    if [[ $yes != y && $yes != Y ]]; then
        say "Not written. The bridge runs its own firmware."
        exit 1
    fi
fi

swd_session "Writing sector $ADDR and reading both sectors back" write identity "$WORK/after" "$ADDR" "$OUT"

"$TOOL" check "${ID[@]}" "$WORK/after/slot_a.bin" "$WORK/after/slot_b.bin" >"$WORK/check.log" 2>&1 \
    || { sed 's/^/  /' "$WORK/check.log" >&2; die "the identity record does not load back (see above)"; }
# The sector not written must be as it was.
if [[ $ADDR == 0x100000 ]]; then other=slot_b.bin; mine=slot_a.bin; else other=slot_a.bin; mine=slot_b.bin; fi
cmp -s "$WORK/before/$other" "$WORK/after/$other" || die "the other identity sector changed"
cmp -s "$OUT" "$WORK/after/$mine" || die "the written sector does not read back as built"
say "Identity record OK. The bridge restarted and uses it."
