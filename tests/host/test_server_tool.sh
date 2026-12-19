#!/usr/bin/env bash
# Host test of the server record provisioning tool (#93,
# tools/server/server.c) and of the CA checks of tools/server/provision.sh,
# with made-up values and certificates made here (not tanoclo's): slot
# choice, read-back as the firmware loads it, "nothing to write" when it is
# there, the erase order, and refused hosts, ports and CAs. provision.sh is
# run with stdin not a terminal and a fake openocd first in PATH, so nothing
# here reaches a bridge.
# Usage: test_server_tool.sh <tool> <scratch dir>
set -euo pipefail
TOOL="$1"
T="$2"
HERE="$(cd "$(dirname "$0")" && pwd)"
PROV="$HERE/../../tools/server/provision.sh"
rm -rf "$T"
mkdir -p "$T"
fails=0
checks=0
ok() { checks=$((checks + 1)); }
bad() { checks=$((checks + 1)); fails=$((fails + 1)); echo "FAIL test_server_tool: $*"; }
expect() { if eval "$1"; then ok; else bad "$1"; fi; }

blank() { head -c 4096 /dev/zero | LC_ALL=C tr '\0' '\377' >"$1"; }
noise() { head -c 4096 /dev/urandom >"$1"; }

# Certificates for the test only: a P-256 CA (as tanoclo's), a second one,
# an RSA one (which the firmware cannot use).
mkca() {
    openssl req -x509 -new -key "$1" -subj "/CN=$2" -days 30 -out "$3" \
        -addext "basicConstraints=critical,CA:TRUE" 2>/dev/null
}
openssl ecparam -name prime256v1 -genkey -noout -out "$T/ec.key" 2>/dev/null
openssl ecparam -name prime256v1 -genkey -noout -out "$T/ec2.key" 2>/dev/null
openssl genrsa -out "$T/rsa.key" 2048 2>/dev/null
mkca "$T/ec.key" "test CA one" "$T/ca.pem"
mkca "$T/ec2.key" "test CA two" "$T/ca2.pem"
mkca "$T/rsa.key" "test CA rsa" "$T/rsa.pem"
openssl x509 -in "$T/ca.pem" -outform DER -out "$T/ca.der"
openssl x509 -in "$T/ca2.pem" -outform DER -out "$T/ca2.der"

# --- The tool ------------------------------------------------------------------
# Blank sectors: the first record goes to slot A, seq 1.
blank "$T/a.img"
blank "$T/b.img"
out="$("$TOOL" show "$T/a.img" "$T/b.img")"
expect '[[ $out == "record none"$'"'"'\n'"'"'"erase" ]]'
out="$("$TOOL" make tanoclo.example.org 988 "$T/ca.der" "$T/a.img" "$T/b.img" "$T/new.img")"
expect '[[ $out == *"current record: none"* && $out == *"sector 0x10C000"* && $out == *"new record: seq 1: tanoclo.example.org:988"* ]]'
expect '[[ $(stat -c %s "$T/new.img") == 4096 ]]'
expect '[[ $(head -c 4 "$T/new.img") == SRV1 ]]'
# The rest of the sector after the 1624-byte record is blank.
expect '[[ $(tail -c +1625 "$T/new.img" | LC_ALL=C tr -d "\377" | wc -c) == 0 ]]'
# The CA's bytes are in the record as given (offset 12 + 8 + 64).
n="$(stat -c %s "$T/ca.der")"
expect 'cmp -s <(tail -c +85 "$T/new.img" | head -c "$n") "$T/ca.der"'
# As the firmware loads it.
expect '"$TOOL" check tanoclo.example.org 988 "$T/ca.der" "$T/new.img" "$T/b.img" >/dev/null'
expect '! "$TOOL" check tanoclo.example.org 989 "$T/ca.der" "$T/new.img" "$T/b.img" >/dev/null 2>&1'
expect '! "$TOOL" check tanoclo.example.net 988 "$T/ca.der" "$T/new.img" "$T/b.img" >/dev/null 2>&1'
expect '! "$TOOL" check tanoclo.example.org 988 "$T/ca2.der" "$T/new.img" "$T/b.img" >/dev/null 2>&1'
expect '! "$TOOL" check tanoclo.example.org 988 "$T/ca.der" "$T/a.img" "$T/b.img" >/dev/null 2>&1'
out="$("$TOOL" show "$T/new.img" "$T/b.img")"
expect '[[ $out == "record seq 1: tanoclo.example.org:988, CA $n bytes"* && $out == *"erase 0x10C000" ]]'

# Already there: nothing to write.
out="$("$TOOL" make tanoclo.example.org 988 "$T/ca.der" "$T/new.img" "$T/b.img" "$T/again.img")"
expect '[[ $out == *"sector none"* && ! -e "$T/again.img" ]]'

# Another server: slot B, seq 2; slot A keeps the old record.
out="$("$TOOL" make 10.42.0.1 988 "$T/ca2.der" "$T/new.img" "$T/b.img" "$T/new2.img")"
expect '[[ $out == *"sector 0x10D000"* && $out == *"new record: seq 2: 10.42.0.1:988"* ]]'
expect '"$TOOL" check 10.42.0.1 988 "$T/ca2.der" "$T/new.img" "$T/new2.img" >/dev/null'
# The erase order: the older (A) first, the newest (B) last.
out="$("$TOOL" show "$T/new.img" "$T/new2.img")"
expect '[[ $out == *"erase 0x10C000 0x10D000" ]]'
# And a third: back to slot A, seq 3; then B is the older.
out="$("$TOOL" make tanoclo.example.org 8988 "$T/ca.der" "$T/new.img" "$T/new2.img" "$T/new3.img")"
expect '[[ $out == *"sector 0x10C000"* && $out == *"seq 3"* ]]'
out="$("$TOOL" show "$T/new3.img" "$T/new2.img")"
expect '[[ $out == *"erase 0x10D000 0x10C000" ]]'

# Other data in a sector: damaged, never "none"; the tool writes over it.
noise "$T/n.img"
out="$("$TOOL" show "$T/n.img" "$T/b.img")"
expect '[[ $out == "record damaged"* && $out == *"erase 0x10C000" ]]'
out="$("$TOOL" make tanoclo.example.org 988 "$T/ca.der" "$T/n.img" "$T/b.img" "$T/over.img")"
expect '[[ $out == *"damaged or not ours"* && $out == *"sector 0x10C000"* ]]'
expect '"$TOOL" check tanoclo.example.org 988 "$T/ca.der" "$T/over.img" "$T/b.img" >/dev/null'

# Refused inputs: nothing written.
refuse() {
    rm -f "$T/r.img"
    if "$TOOL" make "$1" "$2" "$3" "$T/a.img" "$T/b.img" "$T/r.img" >/dev/null 2>&1 || [[ -e "$T/r.img" ]]; then
        bad "make $1 $2 $3 was not refused"
    else
        ok
    fi
}
long64="$(printf 'a%.0s' $(seq 64))"
long63="$(printf 'a%.0s' $(seq 63))"
for h in "" "-a.org" "a-.org" "a..org" ".a" "a." "host:988" "fe80::1" "a_b" "a b" "$long64"; do
    refuse "$h" 988 "$T/ca.der"
done
for p in 0 65536 -1 "" 98x 0x3dc; do
    refuse tanoclo.example.org "$p" "$T/ca.der"
done
expect '"$TOOL" make "$long63" 65535 "$T/ca.der" "$T/a.img" "$T/b.img" "$T/r.img" >/dev/null'
# A CA that is not one DER certificate: PEM text, a truncated or padded
# DER, too large, too small.
refuse tanoclo.example.org 988 "$T/ca.pem"
head -c $((n - 1)) "$T/ca.der" >"$T/short.der"
refuse tanoclo.example.org 988 "$T/short.der"
{ cat "$T/ca.der"; printf '\0'; } >"$T/pad.der"
refuse tanoclo.example.org 988 "$T/pad.der"
head -c 2000 /dev/zero >"$T/big.der"
refuse tanoclo.example.org 988 "$T/big.der"
printf '\x30\x03\x02\x01\x00' >"$T/tiny.der"
refuse tanoclo.example.org 988 "$T/tiny.der"
refuse tanoclo.example.org 988 "$T/missing.der"
# Sector files of the wrong size.
head -c 4095 /dev/zero >"$T/s.img"
expect '! "$TOOL" make tanoclo.example.org 988 "$T/ca.der" "$T/s.img" "$T/b.img" "$T/r.img" >/dev/null 2>&1'
expect '! "$TOOL" show "$T/a.img" "$T/s.img" >/dev/null 2>&1'

# --- provision.sh's checks before the bridge --------------------------------------
# stdin is not a terminal: an accepted CA gets as far as the question of an
# interactive terminal; a refused one stops earlier, with its reason.
# The work folder must lie outside any git repository (provision.sh refuses
# one, and $T is inside the work tree): a scratch folder from mktemp.
SCRATCH="$(mktemp -d)"
trap 'rm -rf "$SCRATCH"' EXIT
W="$SCRATCH/work"
mkdir -p "$T/bin"
printf '#!/bin/sh\ntouch "%s/openocd-ran"\nexit 1\n' "$T" >"$T/bin/openocd"
chmod +x "$T/bin/openocd"
prov() { PATH="$T/bin:$PATH" SERVER_TOOL="$TOOL" "$PROV" "$W" "$@" </dev/null 2>&1 || true; }
TTY="run this in an interactive terminal; it asks before writing"
out="$(prov --host tanoclo.example.org --ca "$T/ca.pem")"
expect '[[ $out == *"test CA one"* && $out == *"bytes DER"* && $out == *"$TTY"* ]]'
expect 'cmp -s "$W/ca.der" "$T/ca.der"'
out="$(prov --host tanoclo.example.org --ca "$T/ca.der")"
expect '[[ $out == *"test CA one"* && $out == *"$TTY"* ]]'
out="$(prov --host tanoclo.example.org --ca "$T/rsa.pem")"
expect '[[ $out == *"not EC P-256"* && $out != *"$TTY"* ]]'
out="$(prov --host tanoclo.example.org --ca "$T/ec.key")"
expect '[[ $out == *"private key"* && $out != *"$TTY"* ]]'
cat "$T/ca.pem" "$T/ca2.pem" >"$T/two.pem"
out="$(prov --host tanoclo.example.org --ca "$T/two.pem")"
expect '[[ $out == *"2 certificates"* && $out != *"$TTY"* ]]'
out="$(prov --host tanoclo.example.org --ca "$T/short.der")"
expect '[[ $out == *"does not parse"* && $out != *"$TTY"* ]]'
# A host the record tool refuses stops before the bridge too.
out="$(prov --host "$(printf 'h%.0s' {1..64})" --ca "$T/ca.pem")"
expect '[[ $out == *"refused the input"* && $out != *"$TTY"* ]]'
out="$(prov --erase)"
expect '[[ $out == *"$TTY"* ]]'
out="$(prov --host tanoclo.example.org)"
expect '[[ $out == *"usage"* ]]'
out="$(prov --host tanoclo.example.org --ca "$T/ca.pem" --bogus)"
expect '[[ $out == *"usage"* ]]'
expect '[[ ! -e "$T/openocd-ran" ]]'
# --show asks nothing, and with --yes a write goes on: both reach the fake
# openocd, which answers nothing, so the run stops with the connection
# error, the log path and nothing written (skipped without the Arm
# toolchain, which builds the stub).
if command -v arm-none-eabi-gcc >/dev/null; then
    out="$(prov --host tanoclo.example.org --ca "$T/ca.pem" --yes)"
    if [[ $out == *"another OpenOCD is running"* ]]; then
        echo "test_server_tool: an OpenOCD runs on this machine: --yes run not checked"
    else
        expect '[[ -e "$T/openocd-ran" && $out == *"could not connect"* && $out == *"bridge was not touched"* && $out == *"$W/openocd.log"* ]]'
        rm -f "$T/openocd-ran"
        out="$(prov --show)"
        expect '[[ -e "$T/openocd-ran" && $out == *"could not connect"* && $out != *"$TTY"* ]]'
        expect '[[ $out != *"#"[0-9]* ]]'
    fi
fi
# A work folder inside a git repository is refused.
out="$(PATH="$T/bin:$PATH" SERVER_TOOL="$TOOL" "$PROV" "$HERE/server-tool-work" --show </dev/null 2>&1 || true)"
expect '[[ $out == *"inside a git repository"* ]]'
rmdir "$HERE/server-tool-work" 2>/dev/null || true

echo "test_server_tool: $checks checks, $fails failed"
[[ $fails == 0 ]]
