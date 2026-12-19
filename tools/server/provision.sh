#!/usr/bin/env bash
# Write the bridge's server record over SWD: the tanoclo server's host, port
# and CA, into the server record sectors of the external flash (0x10C000,
# 0x10D000), by the firmware's own record rules (src/store.c). One generic
# firmware image then connects to any tanoclo server (docs/design.md
# "Server record (#93)").
#
#   tools/server/provision.sh <workdir> --host <name or IPv4> [--port <n>] [--yes]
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
#   Without --ca (the default; --ca-from-server says the same), the trust
#   anchor comes from the server itself (trust on first use; owner decision 2026-12-19,
#   docs/install.md steps 3 and 7). The script connects to host:port as the
#   bridge does (no SNI, src/tado_mbedtls_config.h), takes the last
#   certificate the server sends (a self-signed server certificate: that
#   one; leaf plus intermediate: the intermediate; mbedTLS trusts any
#   certificate of its trust list as an anchor, but a leaf only if it is
#   self-signed, vendor/mbedtls/library/x509_crt.c:2448-2470, 2185-2213,
#   tests/host/test_tls_trust.c), shows it and checks what the firmware
#   will check: the leaf's key P-256, the leaf names --host in its
#   subjectAltName as mbedTLS matches it (x509_crt.c:2951-3016), the chain
#   links the leaf to that certificate, and the server speaks TLS 1.2 with
#   the firmware's one cipher suite on P-256. Nothing touches the bridge
#   before the user answered y to that certificate.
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

usage="usage: $0 <workdir> (--host H [--port P] [--ca FILE] | --show | --erase) [--yes]"

[[ $# -ge 2 ]] || die "$usage"
WORK="$1"
shift
MODE=write HOST="" PORT=988 CA="" FETCH=0 YES=0
while [[ $# -gt 0 ]]; do
    case "$1" in
        --host) HOST="${2:-}"; shift 2 || die "$usage" ;;
        --port) PORT="${2:-}"; shift 2 || die "$usage" ;;
        --ca) CA="${2:-}"; shift 2 || die "$usage" ;;
        --ca-from-server) FETCH=1; shift ;;
        --show) MODE=show; shift ;;
        --erase) MODE=erase; shift ;;
        --yes) YES=1; shift ;;
        *) die "$usage" ;;
    esac
done
if [[ $MODE == write ]]; then
    [[ -n $HOST && ( -z $CA || $FETCH == 0 ) ]] || die "$usage"
    [[ -n $CA ]] || FETCH=1   # default: the certificate from the server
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

# keyinfo <der>: the key type, "EC P-256", "EC <curve>", "RSA <n> bit" or
# what openssl calls it.
keyinfo() {
    local t
    t="$(openssl x509 -inform DER -in "$1" -noout -text)"
    if grep -q "ASN1 OID: prime256v1\|NIST CURVE: P-256" <<<"$t"; then
        echo "EC P-256"
    elif grep -q "id-ecPublicKey" <<<"$t"; then
        echo "EC $(sed -n 's/^ *ASN1 OID: *//p' <<<"$t" | head -n 1)"
    elif grep -q "rsaEncryption" <<<"$t"; then
        echo "RSA $(sed -n 's/^ *Public-Key: *(\(.*\))/\1/p' <<<"$t" | head -n 1)"
    else
        sed -n 's/^ *Public Key Algorithm: *//p' <<<"$t" | head -n 1
    fi
}

# dn subject|issuer <der>: the name as openssl prints it.
dn() { openssl x509 -inform DER -in "$2" -noout "-$1" -nameopt oneline | sed "s/^$1= *//"; }

# self_signed <der>: issuer equals subject (what mbedTLS asks of a trusted
# end-entity certificate, x509_crt.c:2456-2459).
self_signed() { [[ "$(dn subject "$1")" == "$(dn issuer "$1")" ]]; }

# lower <text>
lower() { tr '[:upper:]' '[:lower:]' <<<"$1"; }

# name_matches <name> <host>: one DNS name (or CN) against the host, as
# mbedTLS compares them (x509_crt_check_cn(), x509_check_wildcard(),
# vendor/mbedtls/library/x509_crt.c:2895-2910, 270-297): equal ignoring
# case, or "*.rest" against a host whose part from its first dot is ".rest".
name_matches() {
    local n h
    n="$(lower "$1")" h="$(lower "$2")"
    [[ $n == "$h" ]] && return 0
    [[ $n == '*.'?* && $h == ?*.* && ".${h#*.}" == "${n#\*}" ]]
}

# ipv4 <host>: the address in canonical form if the host is one, as
# mbedTLS's own parser reads it (up to 3 digits an octet,
# x509_crt.c:2835-2869); nothing otherwise.
ipv4() {
    local IFS=. o out=() octets
    [[ $1 =~ ^[0-9]{1,3}\.[0-9]{1,3}\.[0-9]{1,3}\.[0-9]{1,3}$ ]] || return 0
    read -r -a octets <<<"$1"
    for o in "${octets[@]}"; do
        (( 10#$o <= 255 )) || return 0
        out+=("$((10#$o))")
    done
    echo "${out[*]}"
}

# host_matches <der> <host>: whether the bridge accepts the certificate for
# the host (x509_crt_verify_name(), x509_crt.c:2992-3016): with a
# subjectAltName only its DNS names and IP addresses count, without one
# the subject's CN. Prints what matched or what the certificate names.
host_matches() {
    local san cn e ip names=()
    ip="$(ipv4 "$2")"
    san="$(openssl x509 -inform DER -in "$1" -noout -ext subjectAltName 2>/dev/null | tail -n +2 \
        | sed 's/^ *//')"
    if [[ -n $san ]]; then
        while IFS= read -r e; do
            case $e in
                DNS:*) names+=("$e"); name_matches "${e#DNS:}" "$2" && { echo "$e"; return 0; } ;;
                "IP Address:"*) names+=("${e/IP Address:/IP:}")
                    [[ -n $ip && ${e#IP Address:} == "$ip" ]] && { echo "IP:$ip"; return 0; } ;;
            esac
        done < <(sed 's/, /\n/g' <<<"$san")
        echo "subjectAltName ${names[*]:-without DNS names or IP addresses}"
        return 1
    fi
    cn="$(openssl x509 -inform DER -in "$1" -noout -subject -nameopt sep_multiline,sname,utf8 \
        | sed -n 's/^ *CN=//p')"
    while IFS= read -r e; do
        [[ -n $e ]] && name_matches "$e" "$2" && { echo "CN $e (no subjectAltName)"; return 0; }
    done <<<"$cn"
    echo "no subjectAltName, CN ${cn:-none}"
    return 1
}

# fetch: the server's certificates as the bridge gets them, into
# $WORK/server/; ca.der = the last one. Network only.
FETCH_TIMEOUT=${PROVISION_FETCH_TIMEOUT:-10}
fetch() {
    local d="$WORK/server" out rc n i
    rm -rf "$d"
    mkdir -p "$d"
    say "Fetching the certificate of $HOST:$PORT..."
    rc=0
    timeout "$FETCH_TIMEOUT" openssl s_client -connect "$HOST:$PORT" -noservername -showcerts \
        </dev/null >"$d/s_client.log" 2>&1 || rc=$?
    if ! grep -q -- "-----BEGIN CERTIFICATE-----" "$d/s_client.log"; then
        if [[ $rc == 124 ]]; then
            die "no answer from $HOST:$PORT within $FETCH_TIMEOUT s" \
                "Is tanoclo running there, and is this the server machine's address (step 3)?"
        elif grep -q "^CONNECTED(" "$d/s_client.log"; then
            die "$HOST:$PORT answers, but not with TLS and a certificate" \
                "Is that tanoclo's TLS port (988)? openssl's output: $d/s_client.log"
        else
            out="$(grep -m 1 ":error:" "$d/s_client.log" | sed 's/^[0-9A-Fa-f]*:error:[0-9A-Fa-f]*://')"
            die "cannot connect to $HOST:$PORT" "${out:-see $d/s_client.log}" \
                "Is tanoclo running there, and is this the server machine's address (step 3)?"
        fi
    fi
    # One PEM file per certificate, in the order the server sends them.
    awk -v d="$d" '/-----BEGIN CERTIFICATE-----/ { n++; f = sprintf("%s/cert%d.pem", d, n) }
        f { print > f } /-----END CERTIFICATE-----/ { close(f); f = "" }' "$d/s_client.log"
    n="$(find "$d" -name 'cert*.pem' | wc -l)"
    for ((i = 1; i <= n; i++)); do
        openssl x509 -in "$d/cert$i.pem" -outform DER -out "$d/cert$i.der" 2>/dev/null \
            || die "certificate $i of $HOST:$PORT does not parse"
        cat "$d/cert$i.pem" >>"$d/chain.pem"
    done
    say "$HOST:$PORT sends $n certificate$([[ $n == 1 ]] || echo s):"
    for ((i = 1; i <= n; i++)); do
        say "  $i. $(dn subject "$d/cert$i.der")$(self_signed "$d/cert$i.der" && echo ", self-signed"), $(keyinfo "$d/cert$i.der")"
    done
    LEAF="$d/cert1.der"
    cp "$d/cert$n.der" "$DER"
    FETCHED=$n
}

# The CA as one DER certificate, checked before anything touches the bridge.
DER="$WORK/ca.der"
if [[ $MODE == write && $FETCH == 1 ]]; then
    # Host and port as s_client takes them; the record tool checks both in
    # full below.
    [[ $HOST =~ ^[A-Za-z0-9.-]{1,63}$ ]] \
        || die "--host must be a host name or IPv4 address of at most 63 characters"
    [[ $PORT =~ ^[0-9]{1,5}$ ]] && (( 10#$PORT >= 1 && 10#$PORT <= 65535 )) \
        || die "--port must be a number from 1 to 65535"
    rm -f "$DER"
    fetch
    if ((FETCHED == 1)); then
        say "To trust: this certificate, the only one the server sends."
    else
        say "To trust: certificate $FETCHED, the last one the server sends (above the server's own)."
    fi
    say "  subject:  $(dn subject "$DER")"
    say "  issuer:   $(dn issuer "$DER")$(self_signed "$DER" && echo " (self-signed)")"
    say "  SHA-256:  $(openssl x509 -inform DER -in "$DER" -noout -fingerprint -sha256 | sed 's/^.*=//')"
    say "  valid to: $(openssl x509 -inform DER -in "$DER" -noout -enddate | sed 's/^notAfter=//')"
    say "  key:      $(keyinfo "$DER"), $(stat -c %s "$DER") bytes DER"
    # The checks the bridge makes in its handshake (src/tls.c, mbedTLS).
    [[ "$(keyinfo "$LEAF")" == "EC P-256" ]] \
        || die "the server's key is $(keyinfo "$LEAF"), not EC P-256: the bridge cannot use it" \
            "Make the server certificate as docs/install.md step 3 does."
    [[ "$(keyinfo "$DER")" == "EC P-256" ]] \
        || die "the key of the certificate to trust is $(keyinfo "$DER"), not EC P-256: the firmware cannot verify with it"
    if ((FETCHED == 1)) && ! self_signed "$DER"; then
        die "$HOST:$PORT sends only its own certificate, issued by $(dn issuer "$DER")" \
            "The bridge trusts such a certificate only through its CA: use --ca with that CA's certificate."
    fi
    m=0
    match="$(host_matches "$LEAF" "$HOST")" || m=1
    if [[ $m == 1 ]]; then
        die "the server's certificate does not name $HOST: the bridge would refuse it" \
            "It has: $match" "Use the address the certificate names, or make it again as step 3 does."
    fi
    say "  names $HOST: yes ($match$( ((FETCHED > 1)) && echo ", in the server's own certificate"))"
    # The chain the server sends must lead from its certificate to the one
    # to trust (dates aside: the bridge checks none, src/tado_mbedtls_config.h).
    openssl verify -no_check_time -partial_chain -trusted "$WORK/server/cert$FETCHED.pem" \
        -untrusted "$WORK/server/chain.pem" "$WORK/server/cert1.pem" >"$WORK/server/verify.log" 2>&1 \
        || die "the server's certificates do not form a chain up to the last one" \
            "openssl's output: $WORK/server/verify.log"
    # The firmware's only cipher suite and curve (src/tado_mbedtls_config.h).
    timeout "$FETCH_TIMEOUT" openssl s_client -connect "$HOST:$PORT" -noservername -tls1_2 \
        -cipher ECDHE-ECDSA-AES128-GCM-SHA256 -groups P-256 </dev/null >"$WORK/server/tls12.log" 2>&1 || true
    grep -q "Cipher is ECDHE-ECDSA-AES128-GCM-SHA256" "$WORK/server/tls12.log" \
        || die "$HOST:$PORT does not offer TLS 1.2 with ECDHE-ECDSA-AES128-GCM-SHA256 on P-256, the bridge's only choice" \
            "openssl's output: $WORK/server/tls12.log"
    say "  TLS 1.2, ECDHE-ECDSA-AES128-GCM-SHA256, P-256: yes"
    if ((FETCHED == 1)); then
        say "To make sure it is your server's, compare the SHA-256 with what the server machine shows:"
        say "  openssl x509 -in tanoclo_cert.pem -noout -fingerprint -sha256   (in tanoclo's ws-server/certs)"
    fi
fi
if [[ $MODE == write && $FETCH == 0 ]]; then
    [[ -f $CA ]] || die "$CA not found"
    if grep -q "PRIVATE KEY" "$CA" 2>/dev/null; then
        die "$CA holds a private key: give the CA certificate only"
    fi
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
fi
if [[ $MODE == write ]]; then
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

# Trust on first use: the user's answer to the certificate comes before any
# SWD session; it is also the question before the write.
if [[ $MODE == write && $FETCH == 1 ]]; then
    ask "Trust this certificate and write it with $HOST:$PORT to the bridge?"
fi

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
if [[ $FETCH == 0 ]]; then
    ask "Write this server record to the bridge now?"
fi

swd_session "Writing sector $ADDR and reading both sectors back" write server "$WORK/after" "$ADDR" "$OUT"

"$TOOL" check "$HOST" "$PORT" "$DER" "$WORK/after/slot_a.bin" "$WORK/after/slot_b.bin" >"$WORK/check.log" 2>&1 \
    || { sed 's/^/  /' "$WORK/check.log" >&2; die "the server record does not load back (see above)"; }
# The sector not written must be as it was.
if [[ $ADDR == "$SLOT_A" ]]; then other=slot_b.bin; mine=slot_a.bin; else other=slot_a.bin; mine=slot_b.bin; fi
cmp -s "$WORK/before/$other" "$WORK/after/$other" || die "the other server record sector changed"
cmp -s "$OUT" "$WORK/after/$mine" || die "the written sector does not read back as built"
say "Server record OK. The bridge restarted and uses it."
