#!/usr/bin/env bash
# Write the bridge's server record (#93) over SWD: the tanoclo server's
# host, port and CA, into the server record sectors of the external flash
# (0x10C000, 0x10D000), by the firmware's own record rules (src/store.c).
# One generic firmware image then connects to any tanoclo server
# (docs/design.md "Server record (#93)").
#
#   tools/server/provision.sh <workdir> --host <name or IPv4> [--port <n>] --ca <ca.pem|ca.der>
#   tools/server/provision.sh <workdir> --show
#   tools/server/provision.sh <workdir> --erase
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
#
# Not over the network: the record is set over SWD only, in this first
# version (docs/design.md "Server record (#93)": a server that could move
# the bridge to another server would be a way to take it over).
#
# <workdir> must lie outside any git repository (for example
# ~/ib01-backups/server-YYYY-MM-DD): it receives the sectors read from the
# bridge and the new sector. Nothing is secret here, but the repository
# takes no flash contents at all (CLAUDE.md).
#
# Steps: build the host tool; check tanoclo's SPI stub against its address
# file; turn the CA into DER and check it with openssl; read both sectors
# (each until two reads agree); build the new sector with the tool; ask
# before writing; write that one sector (the stub erases, programs and
# verifies every page); read both sectors again and check that the record
# loads as the firmware loads it, that the written sector reads back as
# built and that the other one did not change. Every exit after the first
# OpenOCD call ends with reset run (--show and refusals included).
#
# Bench rules (docs/test-bench.md): USB power, ST-Link 3V3 wire off; OpenOCD
# only (no NRST, no connect-under-reset); no option bytes. Writes only
# 0x10C000 or 0x10D000 (tools/identity/identity.tcl with ID_RECORD server
# refuses anything else).
set -euo pipefail
REPO="$(cd "$(dirname "$0")/../.." && pwd)"
STUB_DIR="${TANOCLO_PATCH:-$REPO/../tanoclo/patch_ib_firmware}"
TOOL="${SERVER_TOOL:-$REPO/build/host-tools/server-record}"
OCD=(openocd -f interface/stlink.cfg -f target/stm32f4x.cfg)
SLOT_A=0x10C000
SLOT_B=0x10D000

die() { echo "provision: $*" >&2; exit 1; }
usage="usage: $0 <workdir> (--host H [--port P] --ca FILE | --show | --erase)"

[[ $# -ge 2 ]] || die "$usage"
WORK="$1"
shift
MODE=write HOST="" PORT=988 CA=""
while [[ $# -gt 0 ]]; do
    case "$1" in
        --host) HOST="${2:-}"; shift 2 ;;
        --port) PORT="${2:-}"; shift 2 ;;
        --ca) CA="${2:-}"; shift 2 ;;
        --show) MODE=show; shift ;;
        --erase) MODE=erase; shift ;;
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
    make -C "$REPO/tools/server" --no-print-directory >/dev/null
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
        || die "the CA's key is not EC P-256: the firmware cannot verify with it (src/tado_mbedtls_config.h)"
    grep -A1 "X509v3 Basic Constraints" <<<"$text" | grep -q "CA:TRUE" \
        || echo "provision: note: the certificate is not marked CA:TRUE; the firmware takes it as the trust anchor anyway"
    echo "provision: CA $(openssl x509 -inform DER -in "$DER" -noout -subject), $(stat -c %s "$DER") bytes DER"
    echo "provision: CA $(openssl x509 -inform DER -in "$DER" -noout -fingerprint -sha256)"
    echo "provision: CA $(openssl x509 -inform DER -in "$DER" -noout -enddate)"
fi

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
# below it (#21).
[[ -n $(sym _end) && $(( $(sym _end) )) -le $(( 0x20010000 )) ]] || die "spi_stub.elf reaches into OpenOCD's work area at 0x20010000"

# Every OpenOCD call here leaves the CPU halted (identity.tcl does reset halt
# and halts after the stub). Once one has run, every way out (done, nothing to
# do, a refusal, a failed check, ^C) ends with reset run, so the bridge is not
# left stopped (#93). A failure of that reset itself is only reported.
HALTED=0
resume_bridge() {
    local rc=$?
    trap - EXIT
    if [[ $HALTED == 1 ]]; then
        echo "provision: resetting the bridge"
        "${OCD[@]}" -c "init; reset run; shutdown" || echo "provision: reset run failed: reset or power-cycle the bridge" >&2
    fi
    exit $rc
}
trap resume_bridge EXIT
ocd() { HALTED=1; "${OCD[@]}" -c "set ID_STUB_DIR {$STUB_DIR}; set ID_RECORD server" "$@" -f "$REPO/tools/identity/identity.tcl"; }

echo "provision: reading the server record sectors"
rm -rf "$WORK/before" "$WORK/after"
mkdir -p "$WORK/before" "$WORK/after"
ocd -c "set ID_MODE read; set ID_DIR {$WORK/before}"
"$TOOL" show "$WORK/before/slot_a.bin" "$WORK/before/slot_b.bin" | sed 's/^/provision: now: /'

if [[ $MODE == show ]]; then
    exit 0
fi

# Write one sector and check it: the stub erases, programs and verifies
# every page; then both sectors are read again.
write_sector() {
    local addr="$1" file="$2"
    [[ $addr == "$SLOT_A" || $addr == "$SLOT_B" ]] || die "unexpected sector '$addr'"
    ocd -c "set ID_MODE write; set ID_ADDR $addr; set ID_FILE {$file}"
}

if [[ $MODE == erase ]]; then
    order="$("$TOOL" show "$WORK/before/slot_a.bin" "$WORK/before/slot_b.bin" | awk '$1 == "erase" { $1 = ""; print }')"
    if [[ -z ${order// /} ]]; then
        echo "provision: both sectors are blank already: nothing to erase"
        exit 0
    fi
    read -r -p "provision: erase$order now (the firmware then uses the build values, if any)? [y/N] " yes
    [[ $yes == y || $yes == Y ]] || die "not erased"
    head -c 4096 /dev/zero | LC_ALL=C tr '\0' '\377' >"$WORK/blank.bin"
    for addr in $order; do
        write_sector "$addr" "$WORK/blank.bin"
    done
    echo "provision: reading back"
    ocd -c "set ID_MODE read; set ID_DIR {$WORK/after}"
    cmp -s "$WORK/blank.bin" "$WORK/after/slot_a.bin" && cmp -s "$WORK/blank.bin" "$WORK/after/slot_b.bin" \
        || die "the sectors do not read back blank"
    shown="$("$TOOL" show "$WORK/after/slot_a.bin" "$WORK/after/slot_b.bin")"
    [[ $shown == "record none"* ]] || die "read-back is not 'record none'"
    echo "provision: erased"
    exit 0
fi

OUT="$WORK/sector.bin"
rm -f "$OUT"
LOG="$WORK/make.log"
"$TOOL" make "$HOST" "$PORT" "$DER" "$WORK/before/slot_a.bin" "$WORK/before/slot_b.bin" "$OUT" >"$LOG" \
    || { cat "$LOG" >&2; die "server record tool refused (see above)"; }
sed 's/^/provision: /' "$LOG"
ADDR="$(awk '$1 == "sector" { print $2 }' "$LOG")"
if [[ $ADDR == none ]]; then
    echo "provision: the bridge already holds this server record: nothing written"
    exit 0
fi
[[ $ADDR == "$SLOT_A" || $ADDR == "$SLOT_B" ]] || die "unexpected sector '$ADDR'"
read -r -p "provision: write this server record to sector $ADDR now? [y/N] " yes
[[ $yes == y || $yes == Y ]] || die "not written"

write_sector "$ADDR" "$OUT"

echo "provision: reading back"
ocd -c "set ID_MODE read; set ID_DIR {$WORK/after}"
"$TOOL" check "$HOST" "$PORT" "$DER" "$WORK/after/slot_a.bin" "$WORK/after/slot_b.bin" >"$WORK/check.log" \
    || { cat "$WORK/check.log" >&2; die "read-back check failed"; }
sed 's/^/provision: /' "$WORK/check.log"
# The sector not written must be as it was.
if [[ $ADDR == "$SLOT_A" ]]; then other=slot_b.bin; mine=slot_a.bin; else other=slot_a.bin; mine=slot_b.bin; fi
cmp -s "$WORK/before/$other" "$WORK/after/$other" || die "the other slot changed"
cmp -s "$OUT" "$WORK/after/$mine" || die "the written sector does not read back as built"

echo "provision: done"
