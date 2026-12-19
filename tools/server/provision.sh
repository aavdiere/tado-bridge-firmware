#!/usr/bin/env bash
# Write the bridge's server record over SWD: the tanoclo server's host, port
# and CA, into the server record sectors of the external flash (0x10C000,
# 0x10D000), by the firmware's own record rules (src/store.c). One generic
# firmware image then connects to any tanoclo server (docs/design.md
# "Server record (#93)").
#
#   tools/server/provision.sh <workdir> --host <name or IPv4> [--port <n>] --ca <ca.pem|ca.der> [--yes]
#   tools/server/provision.sh <workdir> --show
#   tools/server/provision.sh <workdir> --erase [--yes]
#
#   --host: the name or address the bridge resolves and connects to; the
#   server certificate must carry it in its subjectAltName (DNS or IP), as
#   the firmware checks (src/tls.c). At most 63 characters.
#   --port: tanoclo's WebSocket TLS port, default 988
#   (tanoclo/ws-server/lib/config.js:47).
#   --ca: the certificate that signed tanoclo's server certificate (or a
#   root above it), PEM or DER, one certificate, with a P-256 key (the
#   firmware's mbedTLS verifies ECDSA on P-256 only,
#   src/tado_mbedtls_config.h). Never a private key: refused.
#   --show: read both sectors and print what the firmware would find.
#   --erase: erase both sectors (the older first, the newest last); the
#   firmware then uses the values built into it, if any (a bench build).
#   --yes: write or erase without asking. Without it the script asks, so it
#   must run in an interactive terminal.
#
# Not over the network: the record is set over SWD only, in this first
# version (docs/design.md "Server record (#93)": a server that could move
# the bridge to another server would be a way to take it over).
#
# <workdir> must lie outside any git repository (for example
# ~/ib01-backups/server-YYYY-MM-DD): it receives the sectors read from the
# bridge, the new sector and the logs. Nothing is secret here, but the
# repository takes no flash contents at all (CLAUDE.md).
#
# Steps: build the host tool; turn the CA into DER and check it with
# openssl; build our SRAM stub (tools/swd-read/record.sh); read both sectors
# (each until two reads agree); build the new sector with the tool; ask;
# write that one sector (the stub erases, programs and verifies it, then
# both sectors are read again); check that the record loads as the firmware
# loads it, that the written sector reads back as built and that the other
# one did not change. Every SWD session ends with a reset, so the bridge
# runs its own firmware again, also after an error or Ctrl-C.
#
# Bench rules (docs/test-bench.md): USB power, ST-Link 3V3 wire off; OpenOCD
# only (no NRST, no connect-under-reset); no option bytes. Writes only
# 0x10C000 or 0x10D000 (tools/swd-read/record.tcl and the stub refuse
# anything else).
set -euo pipefail
umask 077
REPO="$(cd "$(dirname "$0")/../.." && pwd)"
PROG=provision
TOOL="${SERVER_TOOL:-$REPO/build/host-tools/server-record}"
SLOT_A=0x10C000
SLOT_B=0x10D000
# shellcheck source=../swd-read/record.sh
. "$REPO/tools/swd-read/record.sh"

usage="usage: $0 <workdir> (--host H [--port P] --ca FILE | --show | --erase) [--yes]"

[[ $# -ge 2 ]] || die "$usage"
WORK="$1"
shift
MODE=write HOST="" PORT=988 CA="" YES=0
while [[ $# -gt 0 ]]; do
    case "$1" in
        --host) HOST="${2:-}"; shift 2 || die "$usage" ;;
        --port) PORT="${2:-}"; shift 2 || die "$usage" ;;
        --ca) CA="${2:-}"; shift 2 || die "$usage" ;;
        --show) MODE=show; shift ;;
        --erase) MODE=erase; shift ;;
        --yes) YES=1; shift ;;
        *) die "$usage" ;;
    esac
done
if [[ $MODE == write ]]; then
    [[ -n $HOST && -n $CA ]] || die "$usage"
fi

mkdir -p "$WORK"
WORK="$(cd "$WORK" && pwd)"
if git -C "$WORK" rev-parse --is-inside-work-tree >/dev/null 2>&1; then
    die "$WORK is inside a git repository: use a folder outside git, e.g. ~/ib01-backups/"
fi

if [[ -z ${SERVER_TOOL:-} ]]; then
    make -C "$REPO/tools/server" --no-print-directory >"$WORK/build.log" 2>&1 \
        || die "the server record tool did not build; see $WORK/build.log"
fi

# The CA as one DER certificate, checked before anything touches the bridge.
if [[ $MODE == write ]]; then
    [[ -f $CA ]] || die "$CA not found"
    if grep -q "PRIVATE KEY" "$CA" 2>/dev/null; then
        die "$CA holds a private key: give the CA certificate only"
    fi
    DER="$WORK/ca.der"
    if grep -q -- "-----BEGIN CERTIFICATE-----" "$CA"; then
        n="$(grep -c -- "-----BEGIN CERTIFICATE-----" "$CA")"
        [[ $n == 1 ]] || die "$CA holds $n certificates: give the one CA certificate"
        openssl x509 -in "$CA" -outform DER -out "$DER" 2>/dev/null || die "$CA does not parse as a certificate"
    else
        openssl x509 -inform DER -in "$CA" -outform DER -out "$DER" 2>/dev/null || die "$CA does not parse as a DER certificate"
    fi
    text="$(openssl x509 -inform DER -in "$DER" -noout -text)"
    grep -q "ASN1 OID: prime256v1\|NIST CURVE: P-256" <<<"$text" \
        || die "the CA's key is not EC P-256: the firmware cannot verify with it"
    say "CA: $(openssl x509 -inform DER -in "$DER" -noout -subject), $(stat -c %s "$DER") bytes DER"
    say "CA: $(openssl x509 -inform DER -in "$DER" -noout -fingerprint -sha256)"
    say "CA: $(openssl x509 -inform DER -in "$DER" -noout -enddate)"
    grep -A1 "X509v3 Basic Constraints" <<<"$text" | grep -q "CA:TRUE" \
        || say "  note: the certificate is not marked CA:TRUE; the firmware takes it as the trust anchor anyway"
    # The record itself, built over two blank sectors: host, port and CA
    # size are refused here, before the bridge.
    blank="$WORK/blank.bin"
    head -c 4096 /dev/zero | LC_ALL=C tr '\0' '\377' >"$blank"
    "$TOOL" make "$HOST" "$PORT" "$DER" "$blank" "$blank" "$WORK/dry.bin" >"$WORK/make.log" 2>&1 \
        || { sed 's/^/  /' "$WORK/make.log" >&2; die "the server record tool refused the input (see above)"; }
    rm -f "$WORK/dry.bin"
fi

if [[ $MODE != show && $YES == 0 && ! -t 0 ]]; then
    die "run this in an interactive terminal; it asks before writing (or add --yes)"
fi

# ask <question>: yes or stop.
ask() {
    [[ $YES == 1 ]] && return 0
    local yes
    read -r -p "$1 [y/N] " yes || { yes=; echo >&2; }
    if [[ $yes != y && $yes != Y ]]; then
        say "Not written. The bridge runs its own firmware."
        exit 1
    fi
}

swd_prepare "$WORK"
rm -rf "$WORK/before" "$WORK/after"
swd_session "Reading the server record sectors from the bridge" read server "$WORK/before"
"$TOOL" show "$WORK/before/slot_a.bin" "$WORK/before/slot_b.bin" >"$WORK/show.log" 2>&1 \
    || { sed 's/^/  /' "$WORK/show.log" >&2; die "the server record tool could not read the sectors"; }
say "On the bridge now: $(sed -n 's/^record //p' "$WORK/show.log")"

if [[ $MODE == show ]]; then
    exit 0
fi

if [[ $MODE == erase ]]; then
    order="$(awk '$1 == "erase" { $1 = ""; print }' "$WORK/show.log")"
    if [[ -z ${order// /} ]]; then
        say "Both sectors are blank already: nothing to erase."
        exit 0
    fi
    ask "Erase the server record ($order ) now? The firmware then uses its built-in server, if any."
    blank="$WORK/blank.bin"
    head -c 4096 /dev/zero | LC_ALL=C tr '\0' '\377' >"$blank"
    # One sector per session, the older first and the newest last.
    for addr in $order; do
        [[ $addr == "$SLOT_A" || $addr == "$SLOT_B" ]] || die "unexpected sector '$addr'"
        swd_session "Erasing sector $addr and reading both sectors back" write server "$WORK/after" "$addr" "$blank"
    done
    cmp -s "$blank" "$WORK/after/slot_a.bin" && cmp -s "$blank" "$WORK/after/slot_b.bin" \
        || die "the sectors do not read back blank"
    shown="$("$TOOL" show "$WORK/after/slot_a.bin" "$WORK/after/slot_b.bin")"
    [[ $shown == "record none"* ]] || die "the read-back is not 'record none'"
    say "Server record erased. The bridge restarted without it."
    exit 0
fi

OUT="$WORK/sector.bin"
rm -f "$OUT"
LOG="$WORK/make.log"
"$TOOL" make "$HOST" "$PORT" "$DER" "$WORK/before/slot_a.bin" "$WORK/before/slot_b.bin" "$OUT" >"$LOG" 2>&1 \
    || { sed 's/^/  /' "$LOG" >&2; die "the server record tool refused (see above)"; }
ADDR="$(awk '$1 == "sector" { print $2 }' "$LOG")"
if [[ $ADDR == none ]]; then
    say "The bridge already holds this server record: nothing to write."
    exit 0
fi
[[ $ADDR == "$SLOT_A" || $ADDR == "$SLOT_B" ]] || die "unexpected sector '$ADDR'"
say "To write, sector $ADDR: $(sed -n 's/^new record: *//p' "$LOG")"
ask "Write this server record to the bridge now?"

swd_session "Writing sector $ADDR and reading both sectors back" write server "$WORK/after" "$ADDR" "$OUT"

"$TOOL" check "$HOST" "$PORT" "$DER" "$WORK/after/slot_a.bin" "$WORK/after/slot_b.bin" >"$WORK/check.log" 2>&1 \
    || { sed 's/^/  /' "$WORK/check.log" >&2; die "the server record does not load back (see above)"; }
# The sector not written must be as it was.
if [[ $ADDR == "$SLOT_A" ]]; then other=slot_b.bin; mine=slot_a.bin; else other=slot_a.bin; mine=slot_b.bin; fi
cmp -s "$WORK/before/$other" "$WORK/after/$other" || die "the other server record sector changed"
cmp -s "$OUT" "$WORK/after/$mine" || die "the written sector does not read back as built"
say "Server record OK. The bridge restarted and uses it."
