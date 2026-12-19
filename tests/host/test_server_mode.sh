#!/usr/bin/env bash
# Host test of the server-mode build option (P8.1 stage 1, #45;
# cmake/CMakeLists.txt SERVER_MODE, Makefile, src/server_mode.h): only
# tanoclo and tado are modes; a tado build needs SERVER_CA_PEM to be exactly
# one certificate, tado's root CA (pinned), and refuses a tanoclo host or
# port. tado's root is not in git, so the passing tado configure is checked
# only when TADO_ROOT_CA_PEM names it (e.g. the owner's backup); everything
# else uses stand-in files made here.
# Nothing here builds an image: the compiler runs -fsyntax-only, make runs
# -n on `clean`, and CMake stops before project() for a refused value.
# Usage: test_server_mode.sh <scratch dir>
set -euo pipefail
T="$1"
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
CC="${CC:-gcc}"
rm -rf "$T"
mkdir -p "$T"
T="$(cd "$T" && pwd)" # CMake gets the stand-in files by absolute path
fails=0
checks=0
ok() { checks=$((checks + 1)); }
bad() { checks=$((checks + 1)); fails=$((fails + 1)); echo "FAIL test_server_mode: $*"; }

# The C header: the definition must come from the build, 0 or 1.
cc() {
    local want="$1" pat="$2"
    shift 2
    local rc=0
    echo '#include "server_mode.h"' | "$CC" -std=c11 -fsyntax-only -Wall -Wextra -Werror -Wundef \
        -I"$ROOT/src" "$@" -x c - >"$T/cc.txt" 2>&1 || rc=$?
    if [[ $want == pass && $rc == 0 ]] || [[ $want == fail && $rc != 0 ]]; then
        if [[ -n $pat ]] && ! grep -q -- "$pat" "$T/cc.txt"; then
            bad "cc $*: no '$pat' in: $(head -c 400 "$T/cc.txt")"
        else
            ok
        fi
    else
        bad "cc $*: expected $want, rc $rc: $(head -c 400 "$T/cc.txt")"
    fi
}
cc pass "" -DSERVER_MODE_TADO=0
cc pass "" -DSERVER_MODE_TADO=1
cc fail "comes from the build"
cc fail "must be 0 (tanoclo) or 1 (tado)" -DSERVER_MODE_TADO=2

# The Makefile: refused at parse time, before anything runs.
mk() {
    local want="$1" pat="$2"
    shift 2
    local rc=0
    make -n --no-print-directory -C "$ROOT" clean BUILD_DIR="$T/build" "$@" >"$T/mk.txt" 2>&1 || rc=$?
    if [[ $want == pass && $rc == 0 ]] || [[ $want == fail && $rc != 0 ]]; then
        if [[ -n $pat ]] && ! grep -q -- "$pat" "$T/mk.txt"; then
            bad "make $*: no '$pat' in: $(head -c 400 "$T/mk.txt")"
        else
            ok
        fi
    else
        bad "make $*: expected $want, rc $rc: $(head -c 400 "$T/mk.txt")"
    fi
}
mk pass ""
mk pass "" SERVER_MODE=tanoclo
mk pass "" SERVER_MODE=tado
mk fail "SERVER_MODE must be tanoclo or tado" SERVER_MODE=cloud
mk fail "SERVER_MODE must be tanoclo or tado" SERVER_MODE=TADO

# Stand-in certificate files (not certificates: CMake only reads the text).
pem() { # <file> <base64 body lines...>
    local f="$1"
    shift
    { echo "-----BEGIN CERTIFICATE-----"; printf '%s\n' "$@"; echo "-----END CERTIFICATE-----"; } >"$f"
}
pem "$T/other.pem" "TUlJQm5vdHRhZG8=" "c3RhbmQtaW4="
cat "$T/other.pem" "$T/other.pem" >"$T/two.pem"
{ cat "$T/other.pem"; echo "-----BEGIN EC PRIVATE KEY-----"; echo "-----END EC PRIVATE KEY-----"; } >"$T/key.pem"

# CMake: a refused value stops the configure before project(), so no
# toolchain is needed and nothing is built. config/local.cmake, if present,
# is read as in a real build; SERVER_CA_PEM given here wins over it.
cm() {
    local pat="$1"
    shift
    local rc=0
    rm -rf "$T/cmake"
    cmake -S "$ROOT/cmake" -B "$T/cmake" "$@" >"$T/cm.txt" 2>&1 || rc=$?
    # CMake wraps a long message (a long path in it) over indented lines:
    # match with the whitespace runs folded into single spaces.
    if [[ $rc != 0 ]] && tr -s ' \n' '  ' <"$T/cm.txt" | grep -- "$pat" >/dev/null; then
        ok
    else
        bad "cmake $*: expected a refusal with '$pat', rc $rc: $(head -c 600 "$T/cm.txt")"
    fi
}
cm "must be tanoclo or tado" -DSERVER_MODE=cloud
cm "must be tanoclo or tado" -DSERVER_MODE=
cm "is not tado's root CA" -DSERVER_MODE=tado -DSERVER_CA_PEM="$T/other.pem"
cm "exactly one" -DSERVER_MODE=tado -DSERVER_CA_PEM="$T/two.pem"
cm "never a key" -DSERVER_MODE=tado -DSERVER_CA_PEM="$T/key.pem"
cm "not found" -DSERVER_MODE=tado -DSERVER_CA_PEM="$T/missing.pem"
cm "fixes the server to ingress.tado.com:443" \
    -DSERVER_MODE=tado -DNET_SERVER_HOST=10.42.0.2
cm "fixes the server to ingress.tado.com:443" \
    -DSERVER_MODE=tado -DNET_SERVER_PORT=8443
# Without SERVER_CA_PEM the refusal depends on config/local.cmake: none
# names no anchor; the bench's names the bench CA, which is not tado's root.
if [[ ! -e $ROOT/config/local.cmake ]]; then
    cm "SERVER_MODE=tado needs SERVER_CA_PEM" -DSERVER_MODE=tado
else
    cm "SERVER_MODE=tado" -DSERVER_MODE=tado
fi
# The pin is over the Base64 body, so line breaks and text around the
# block do not matter: tado's root itself, rewrapped, if it is at hand.
if [[ -n ${TADO_ROOT_CA_PEM:-} && -r $TADO_ROOT_CA_PEM ]]; then
    { echo "tado RootCA, rewrapped"; echo "-----BEGIN CERTIFICATE-----"
      grep -v -- ----- "$TADO_ROOT_CA_PEM" | tr -d ' \t\r\n' | fold -w 76; echo
      echo "-----END CERTIFICATE-----"; } >"$T/root.pem"
    rm -rf "$T/cmake"
    rc=0
    cmake -S "$ROOT/cmake" -B "$T/cmake" -DSERVER_MODE=tado -DSERVER_CA_PEM="$T/root.pem" \
        >"$T/cm.txt" 2>&1 || rc=$?
    cdb="$T/cmake/compile_commands.json"
    if [[ $rc == 0 ]] && grep -q "trust anchor is tado's root CA (pinned)" "$T/cm.txt" \
        && grep -q 'ingress.tado.com' "$cdb" && grep -q 'NET_SERVER_PORT=443 ' "$cdb" \
        && grep -q 'SERVER_MODE_TADO=1 ' "$cdb"; then
        ok
    else
        bad "cmake tado with tado's root: rc $rc: $(tail -c 600 "$T/cm.txt")"
    fi
else
    echo "test_server_mode: TADO_ROOT_CA_PEM not set, the passing tado configure is skipped"
fi
rm -rf "$T/cmake"

echo "test_server_mode: $checks checks, $fails failed"
[[ $fails == 0 ]]
