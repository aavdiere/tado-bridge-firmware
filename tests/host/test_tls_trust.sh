#!/usr/bin/env bash
# Makes the certificates for test_tls_trust (test_tls_trust.c) and runs it:
# the firmware's TLS against a self-signed server certificate as its only
# trust anchor, as docs/install.md step 3 makes it and step 7 writes it.
# The recipe is taken from docs/install.md itself (the `openssl req -x509`
# command of step 3), so the guide and this test cannot drift apart. The
# other certificates are variants of it, made here for the test only.
# Usage: test_tls_trust.sh <test_tls_trust program> <scratch dir>
set -euo pipefail
PROG="$1"
T="$2"
HERE="$(cd "$(dirname "$0")" && pwd)"
GUIDE="$HERE/../../docs/install.md"
rm -rf "$T"
mkdir -p "$T"
umask 077

# The recipe: from the first line of step 3 that starts with
# `openssl req -x509` to the first line that does not end in a backslash.
recipe="$(awk '/^## 3\./ { s = 1 } /^## 4\./ { s = 0 }
    s && /^openssl req -x509/ { r = 1 }
    r { print; if ($0 !~ /\\$/) exit }' "$GUIDE")"
if [[ -z $recipe || $recipe != *tanoclo_cert.pem* || $recipe != *tanoclo_key.pem* ]]; then
    echo "FAIL test_tls_trust: no openssl recipe in step 3 of docs/install.md"
    exit 1
fi

# recipe <name> <address>: run the guide's command for that address, keep
# its certificate as <name>.pem/.der and its key as <name>.key.
run_recipe() {
    local d="$T/recipe-$1"
    mkdir -p "$d"
    (cd "$d" && HOST="$2" && eval "$recipe") >"$d/log" 2>&1 \
        || { echo "FAIL test_tls_trust: the recipe failed:"; cat "$d/log"; exit 1; }
    cp "$d/tanoclo_cert.pem" "$T/$1.pem"
    cp "$d/tanoclo_key.pem" "$T/$1.key"
    openssl x509 -in "$T/$1.pem" -outform DER -out "$T/$1.der"
}
run_recipe self 192.168.1.10
run_recipe other 192.168.1.10
run_recipe wrongip 192.168.1.11

# selfsigned <name> <extension>...: a self-signed P-256 certificate with
# SAN IP 192.168.1.10 and the given extensions.
selfsigned() {
    local n="$1" args=()
    shift
    for e in "$@"; do args+=(-addext "$e"); done
    openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:P-256 -nodes -sha256 -days 30 \
        -subj "/CN=test $n" -addext "subjectAltName=IP:192.168.1.10" "${args[@]}" \
        -keyout "$T/$n.key" -out "$T/$n.pem" 2>/dev/null
    openssl x509 -in "$T/$n.pem" -outform DER -out "$T/$n.der"
}
selfsigned catrue "basicConstraints=critical,CA:TRUE"
selfsigned kucertsign "basicConstraints=critical,CA:TRUE" "keyUsage=critical,keyCertSign"
selfsigned ekuclient "basicConstraints=critical,CA:FALSE" "keyUsage=critical,digitalSignature" \
    "extendedKeyUsage=clientAuth"

# issue <name> <CA name> <extensions>: a P-256 certificate signed by <CA name>.
issue() {
    openssl ecparam -name prime256v1 -genkey -noout -out "$T/$1.key" 2>/dev/null
    openssl req -new -key "$T/$1.key" -subj "/CN=test $1" -out "$T/$1.csr" 2>/dev/null
    printf '%b\n' "$3" >"$T/$1.ext"
    openssl x509 -req -in "$T/$1.csr" -CA "$T/$2.pem" -CAkey "$T/$2.key" -set_serial "0x$RANDOM$RANDOM" \
        -days 30 -sha256 -extfile "$T/$1.ext" -out "$T/$1.pem" 2>/dev/null
    openssl x509 -in "$T/$1.pem" -outform DER -out "$T/$1.der"
}
LEAF='basicConstraints=CA:FALSE\nkeyUsage=digitalSignature\nextendedKeyUsage=serverAuth\nsubjectAltName=IP:192.168.1.10'
# Signed with the recipe certificate's key (which is not a CA).
issue issued self "$LEAF"
# A CA chain: root, intermediate, leaf; the server sends leaf + intermediate.
selfsigned root "basicConstraints=critical,CA:TRUE" "keyUsage=critical,keyCertSign"
issue inter root 'basicConstraints=critical,CA:TRUE,pathlen:0\nkeyUsage=critical,keyCertSign'
issue leaf inter "$LEAF"
cat "$T/leaf.pem" "$T/inter.pem" >"$T/chain.pem"
cp "$T/leaf.key" "$T/chain.key"

"$PROG" "$T"
