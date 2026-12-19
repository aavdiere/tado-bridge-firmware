#!/usr/bin/env bash
# Host test of the server record provisioning tool (#93,
# tools/server/server.c) and of the CA checks of tools/server/provision.sh,
# with made-up values and certificates made here (not tanoclo's): slot
# choice, read-back as the firmware loads it, "nothing to write" when it is
# there, the erase order, and refused hosts, ports and CAs; and
# provision.sh --ca-from-server against a local openssl s_server. provision.sh is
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
trap 'rm -rf "$SCRATCH"' EXIT  # with the test server's too, below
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

# --- --ca-from-server against a local TLS server -----------------------------------
# openssl s_server on 127.0.0.1 plays tanoclo; the fake openocd above stays
# first in PATH. Certificates: the step-3 recipe of docs/install.md for
# 127.0.0.1 (as test_tls_trust.sh runs it), a CA chain, and broken ones.
recipe="$(awk '/^## 3\./ { s = 1 } /^## 4\./ { s = 0 }
    s && /^openssl req -x509/ { r = 1 }
    r { print; if ($0 !~ /\\$/) exit }' "$HERE/../../docs/install.md")"
expect '[[ $recipe == *tanoclo_cert.pem* ]]'
mkdir -p "$T/srv"
(cd "$T/srv" && HOST=127.0.0.1 && eval "$recipe") >/dev/null 2>&1
openssl x509 -in "$T/srv/tanoclo_cert.pem" -outform DER -out "$T/srv/self.der"
# ss <name> <SAN> [extension...]: a self-signed P-256 certificate.
ss() {
    local n=$1 san=$2 a=()
    shift 2
    for e in "$@"; do a+=(-addext "$e"); done
    openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:P-256 -nodes -days 30 -subj "/CN=test $n" \
        -addext "subjectAltName=$san" "${a[@]}" -keyout "$T/srv/$n.key" -out "$T/srv/$n.pem" 2>/dev/null
}
ss wrongsan IP:127.0.0.9
ss dnsname DNS:localhost
openssl req -x509 -newkey rsa:2048 -nodes -days 30 -subj "/CN=test rsa" -addext "subjectAltName=IP:127.0.0.1" \
    -keyout "$T/srv/rsa.key" -out "$T/srv/rsa.pem" 2>/dev/null
# A chain: CA (test CA one above), intermediate, leaf for 127.0.0.1.
openssl req -new -key "$T/ec2.key" -subj "/CN=test intermediate" -out "$T/srv/inter.csr" 2>/dev/null
printf 'basicConstraints=critical,CA:TRUE,pathlen:0\nkeyUsage=critical,keyCertSign\n' >"$T/srv/inter.ext"
openssl x509 -req -in "$T/srv/inter.csr" -CA "$T/ca.pem" -CAkey "$T/ec.key" -set_serial 2 -days 30 \
    -extfile "$T/srv/inter.ext" -out "$T/srv/inter.pem" 2>/dev/null
openssl ecparam -name prime256v1 -genkey -noout -out "$T/srv/leaf.key" 2>/dev/null
openssl req -new -key "$T/srv/leaf.key" -subj "/CN=test leaf" -out "$T/srv/leaf.csr" 2>/dev/null
printf 'basicConstraints=CA:FALSE\nextendedKeyUsage=serverAuth\nsubjectAltName=IP:127.0.0.1\n' >"$T/srv/leaf.ext"
openssl x509 -req -in "$T/srv/leaf.csr" -CA "$T/srv/inter.pem" -CAkey "$T/ec2.key" -set_serial 3 -days 30 \
    -extfile "$T/srv/leaf.ext" -out "$T/srv/leaf.pem" 2>/dev/null
openssl x509 -in "$T/srv/inter.pem" -outform DER -out "$T/srv/inter.der"

free_port() { python3 -c 'import socket; s=socket.socket(); s.bind(("127.0.0.1", 0)); print(s.getsockname()[1])'; }
SPID=
stop_server() { [[ -n $SPID ]] && { kill "$SPID" 2>/dev/null; wait "$SPID" 2>/dev/null || true; }; SPID=; }
trap 'stop_server; rm -rf "$SCRATCH"' EXIT
# wait_port: until 127.0.0.1:$P accepts (at most 5 s).
wait_port() {
    local i
    for ((i = 0; i < 50; i++)); do
        (exec 3<>"/dev/tcp/127.0.0.1/$P") 2>/dev/null && return 0
        sleep 0.1
    done
    echo "test_server_tool: the test server on port $P did not start"
    return 1
}
# serve <cert> <key> [s_server option...]: a TLS server on a free port $P.
serve() {
    stop_server
    P="$(free_port)"
    openssl s_server -accept "127.0.0.1:$P" -cert "$1" -key "$2" "${@:3}" -www </dev/null >"$T/srv/s_server.log" 2>&1 &
    SPID=$!
    wait_port
}
# listen <mode>: a plain TCP server on $P that answers HTTP (text) or
# never answers (silent).
listen() {
    stop_server
    P="$(free_port)"
    python3 -c '
import socket, sys, time
s = socket.socket(); s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
s.bind(("127.0.0.1", int(sys.argv[1]))); s.listen(5)
while True:
    c, _ = s.accept()
    if sys.argv[2] == "text":
        c.recv(4096); c.sendall(b"HTTP/1.0 400 Bad Request\r\n\r\n"); c.close()
    else:
        time.sleep(30)
' "$P" "$1" &
    SPID=$!
    wait_port
}
fetch() { prov --host "${HOSTNAME_:-127.0.0.1}" --port "$P" --ca-from-server "$@"; }

rm -f "$T/openocd-ran"
# The recipe's certificate: shown, checked, kept as the anchor; stops at
# the question of an interactive terminal, before any SWD.
serve "$T/srv/tanoclo_cert.pem" "$T/srv/tanoclo_key.pem"
fp="$(openssl x509 -in "$T/srv/tanoclo_cert.pem" -noout -fingerprint -sha256 | sed 's/^.*=//')"
out="$(fetch)"
expect '[[ $out == *"sends 1 certificate:"* && $out == *"CN = tanoclo 127.0.0.1"* && $out == *"(self-signed)"* ]]'
expect '[[ $out == *"SHA-256:  $fp"* && $out == *"valid to:"*"20"* && $out == *"key:      EC P-256"* ]]'
expect '[[ $out == *"names 127.0.0.1: yes (IP:127.0.0.1)"* && $out == *"TLS 1.2, ECDHE-ECDSA-AES128-GCM-SHA256, P-256: yes"* ]]'
expect '[[ $out == *"$TTY"* && $out != *"#"[0-9]* ]]'
expect 'cmp -s "$W/ca.der" "$T/srv/self.der"'
expect '[[ ! -e "$T/openocd-ran" ]]'
# The record tool takes it: the dry run passed (its log names the record).
expect 'grep -q "new record: seq 1: 127.0.0.1:$P" "$W/make.log"'
# In a terminal, "n" stops before any SWD session.
if command -v script >/dev/null; then
    out="$(printf 'n\n' | PATH="$T/bin:$PATH" SERVER_TOOL="$TOOL" script -qec \
        "$PROV $W --host 127.0.0.1 --port $P --ca-from-server" /dev/null 2>&1 || true)"
    expect '[[ $out == *"Trust this certificate and write it with 127.0.0.1:$P to the bridge? [y/N]"* ]]'
    expect '[[ $out == *"Not written."* && ! -e "$T/openocd-ran" ]]'
else
    echo "test_server_tool: no script(1): the terminal question not checked"
fi
# With --yes it goes on to the bridge: the fake openocd, no question.
if command -v arm-none-eabi-gcc >/dev/null; then
    out="$(fetch --yes)"
    if [[ $out != *"another OpenOCD is running"* ]]; then
        expect '[[ $out == *"names 127.0.0.1: yes"* && $out == *"could not connect"* && $out == *"bridge was not touched"* ]]'
        expect '[[ -e "$T/openocd-ran" && $out != *"[y/N]"* ]]'
        rm -f "$T/openocd-ran"
    fi
fi

# Leaf and intermediate: the intermediate is the anchor.
serve "$T/srv/leaf.pem" "$T/srv/leaf.key" -cert_chain "$T/srv/inter.pem"
out="$(fetch)"
expect '[[ $out == *"sends 2 certificates:"* && $out == *"certificate 2, the last one"* && $out == *"test intermediate"* ]]'
expect '[[ $out == *"names 127.0.0.1: yes (IP:127.0.0.1, in the server'"'"'s own certificate)"* && $out == *"$TTY"* ]]'
expect 'cmp -s "$W/ca.der" "$T/srv/inter.der"'
expect '[[ $out != *"compare the SHA-256"* ]]'
# Only a CA-issued leaf: the bridge cannot trust it by itself.
serve "$T/srv/leaf.pem" "$T/srv/leaf.key"
out="$(fetch)"
expect '[[ $out == *"sends only its own certificate"* && $out == *"--ca"* && $out != *"$TTY"* ]]'
# A certificate for another address.
serve "$T/srv/wrongsan.pem" "$T/srv/wrongsan.key"
out="$(fetch)"
expect '[[ $out == *"does not name 127.0.0.1"* && $out == *"IP:127.0.0.9"* && $out != *"$TTY"* ]]'
# A DNS name.
serve "$T/srv/dnsname.pem" "$T/srv/dnsname.key"
out="$(HOSTNAME_=localhost fetch)"
expect '[[ $out == *"names localhost: yes (DNS:localhost)"* && $out == *"$TTY"* ]]'
out="$(HOSTNAME_=LOCALHOST fetch)"
expect '[[ $out == *"names LOCALHOST: yes (DNS:localhost)"* ]]'
# An RSA server.
serve "$T/srv/rsa.pem" "$T/srv/rsa.key"
out="$(fetch)"
expect '[[ $out == *"RSA"* && $out == *"not EC P-256"* && $out != *"$TTY"* ]]'
# TLS 1.3 only: not the bridge's TLS 1.2.
serve "$T/srv/tanoclo_cert.pem" "$T/srv/tanoclo_key.pem" -tls1_3
out="$(fetch)"
expect '[[ $out == *"does not offer TLS 1.2 with ECDHE-ECDSA-AES128-GCM-SHA256"* && $out != *"$TTY"* ]]'
# Not TLS; no answer; nothing listening.
listen text
out="$(fetch)"
expect '[[ $out == *"answers, but not with TLS"* && $out != *"$TTY"* ]]'
listen silent
out="$(PROVISION_FETCH_TIMEOUT=1 fetch)"
expect '[[ $out == *"no answer from 127.0.0.1:$P within 1 s"* && $out != *"$TTY"* ]]'
stop_server
out="$(fetch)"
expect '[[ $out == *"cannot connect to 127.0.0.1:$P"* && $out != *"$TTY"* ]]'
# Without --ca the certificate comes from the server: the default.
out="$(prov --host 127.0.0.1 --port "$P")"
expect '[[ $out == *"cannot connect to 127.0.0.1:$P"* && $out != *"$TTY"* ]]'
# Bad arguments.
out="$(prov --host 127.0.0.1 --ca-from-server --ca "$T/ca.pem")"
expect '[[ $out == *"usage"* ]]'
out="$(prov --ca-from-server)"
expect '[[ $out == *"usage"* ]]'
out="$(prov --host 127.0.0.1 --port 70000 --ca-from-server)"
expect '[[ $out == *"--port must be"* ]]'
out="$(prov --host "fe80::1" --ca-from-server)"
expect '[[ $out == *"--host must be"* ]]'
expect '[[ ! -e "$T/openocd-ran" ]]'

# A work folder inside a git repository is refused.
out="$(PATH="$T/bin:$PATH" SERVER_TOOL="$TOOL" "$PROV" "$HERE/server-tool-work" --show </dev/null 2>&1 || true)"
expect '[[ $out == *"inside a git repository"* ]]'
rmdir "$HERE/server-tool-work" 2>/dev/null || true

echo "test_server_tool: $checks checks, $fails failed"
[[ $fails == 0 ]]
