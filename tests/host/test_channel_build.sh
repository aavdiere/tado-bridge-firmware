#!/usr/bin/env bash
# Host test of the network-channel build option (stage P7.1, src/txgate.h,
# cmake/CMakeLists.txt, Makefile): channel 26, the protected channel of the
# owner's stock network, builds only with the second opt-in
# RADIO_ALLOW_CH26=1, at all three layers (the C headers, the Makefile and
# CMake), so that no one-word slip builds a channel-26 transmitter. Also:
# the opt-in without channel 26, a neighbour of channel 26, a value off the
# plan and a source compiled without the definitions do not build; the
# default channel 16 and channel 26 with the opt-in do. A channel-26
# transmit gate also needs a pairing target (src/txgate.h rule 6).
# Nothing here builds an image: the compiler runs -fsyntax-only, make runs
# -n on `clean`, and CMake stops before project() for a refused value.
# Usage: test_channel_build.sh <scratch dir>
set -euo pipefail
T="$1"
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
CC="${CC:-gcc}"
rm -rf "$T"
mkdir -p "$T"
fails=0
checks=0
ok() { checks=$((checks + 1)); }
bad() { checks=$((checks + 1)); fails=$((fails + 1)); echo "FAIL test_channel_build: $*"; }

# cc <expect: pass|fail> <grep pattern or ""> <file> <defines...>
cc() {
    local want="$1" pat="$2" file="$3"
    shift 3
    local rc=0
    "$CC" -std=c11 -fsyntax-only -Wall -Wextra -Werror -Wundef -I"$ROOT/src" \
        -I"$ROOT/tests/host" -I"$ROOT/vendor/mbedtls/include" \
        -DMBEDTLS_CONFIG_FILE='"mbedtls_host_config.h"' -DRADIO_TX_ALLOWED=1 \
        "$@" "$ROOT/src/$file" >"$T/cc.txt" 2>&1 || rc=$?
    if [[ $want == pass && $rc == 0 ]] || [[ $want == fail && $rc != 0 ]]; then
        if [[ -n $pat ]] && ! grep -q -- "$pat" "$T/cc.txt"; then
            bad "cc $file $*: no '$pat' in: $(head -c 400 "$T/cc.txt")"
        else
            ok
        fi
    else
        bad "cc $file $*: expected $want, rc $rc: $(head -c 400 "$T/cc.txt")"
    fi
}

# The gate itself, and the store (also compiled into the bootloader).
for f in txgate.c store.c; do
    cc pass "" "$f" -DRADIO_NET_CHANNEL=16 -DRADIO_ALLOW_CH26=0
    cc pass "" "$f" -DRADIO_NET_CHANNEL=26 -DRADIO_ALLOW_CH26=1 -I"$ROOT/tests/host/provision/peer"
    cc fail "protected channel" "$f" -DRADIO_NET_CHANNEL=26 -DRADIO_ALLOW_CH26=0
    cc fail "RADIO_NET_CHANNEL comes from the build" "$f" -DRADIO_ALLOW_CH26=0
    cc fail "RADIO_ALLOW_CH26 comes from the build" "$f" -DRADIO_NET_CHANNEL=16
    cc fail "for a channel-26 build only" "$f" -DRADIO_NET_CHANNEL=16 -DRADIO_ALLOW_CH26=1
    cc fail "must be 0 or 1" "$f" -DRADIO_NET_CHANNEL=26 -DRADIO_ALLOW_CH26=2
    cc fail "0-49" "$f" -DRADIO_NET_CHANNEL=50 -DRADIO_ALLOW_CH26=0
done
# A channel-26 gate sends unicast to the build's pairing target only
# (src/txgate.h rule 6): without one (a provision.h without
# PROVISION_PAIR_EUI64) it does not build. Channel 16 needs no provision.h.
cc fail "named spare device only" txgate.c -DRADIO_NET_CHANNEL=26 -DRADIO_ALLOW_CH26=1 \
    -I"$ROOT/tests/host/provision/none"
cc pass "" txgate.c -DRADIO_NET_CHANNEL=16 -DRADIO_ALLOW_CH26=0 -I"$ROOT/tests/host/provision/none"
# A neighbour of channel 26 passes the header but not the gate's own check.
cc fail "at least 5 channels" txgate.c -DRADIO_NET_CHANNEL=25 -DRADIO_ALLOW_CH26=0
cc fail "at least 5 channels" txgate.c -DRADIO_NET_CHANNEL=22 -DRADIO_ALLOW_CH26=0
cc pass "" txgate.c -DRADIO_NET_CHANNEL=21 -DRADIO_ALLOW_CH26=0

# Polite spectrum access (RADIO_PSA, src/psa.h, #80): never in a channel-26
# build; a source that includes it needs the definition.
cc pass "" airtime.c -DRADIO_NET_CHANNEL=16 -DRADIO_ALLOW_CH26=0 -DRADIO_PSA=0
cc pass "" airtime.c -DRADIO_NET_CHANNEL=16 -DRADIO_ALLOW_CH26=0 -DRADIO_PSA=1
cc pass "" airtime.c -DRADIO_NET_CHANNEL=26 -DRADIO_ALLOW_CH26=1 -DRADIO_PSA=0 -I"$ROOT/tests/host/provision/peer"
cc fail "not for a channel-26 build" airtime.c -DRADIO_NET_CHANNEL=26 -DRADIO_ALLOW_CH26=1 -DRADIO_PSA=1 \
    -I"$ROOT/tests/host/provision/peer"
cc fail "RADIO_PSA comes from the build" airtime.c -DRADIO_NET_CHANNEL=16 -DRADIO_ALLOW_CH26=0
cc fail "RADIO_PSA must be 0 or 1" airtime.c -DRADIO_NET_CHANNEL=16 -DRADIO_ALLOW_CH26=0 -DRADIO_PSA=2

# Frame Pending coalescing (RADIO_FP_COALESCE, src/csl.h, #76): never in a
# channel-26 build; a source that includes the coordinator needs it.
cc pass "" csl.c -DRADIO_NET_CHANNEL=16 -DRADIO_ALLOW_CH26=0 -DRADIO_PSA=1 -DRADIO_FP_COALESCE=0
cc pass "" csl.c -DRADIO_NET_CHANNEL=16 -DRADIO_ALLOW_CH26=0 -DRADIO_PSA=1 -DRADIO_FP_COALESCE=1
cc pass "" csl.c -DRADIO_NET_CHANNEL=16 -DRADIO_ALLOW_CH26=0 -DRADIO_PSA=0 -DRADIO_FP_COALESCE=1
cc pass "" csl.c -DRADIO_NET_CHANNEL=26 -DRADIO_ALLOW_CH26=1 -DRADIO_PSA=0 -DRADIO_FP_COALESCE=0 \
    -I"$ROOT/tests/host/provision/peer"
cc fail "not for a channel-26 build" csl.c -DRADIO_NET_CHANNEL=26 -DRADIO_ALLOW_CH26=1 -DRADIO_PSA=0 \
    -DRADIO_FP_COALESCE=1 -I"$ROOT/tests/host/provision/peer"
cc fail "RADIO_FP_COALESCE comes from the build" csl.c -DRADIO_NET_CHANNEL=16 -DRADIO_ALLOW_CH26=0 -DRADIO_PSA=1
cc fail "RADIO_FP_COALESCE must be 0 or 1" csl.c -DRADIO_NET_CHANNEL=16 -DRADIO_ALLOW_CH26=0 -DRADIO_PSA=1 \
    -DRADIO_FP_COALESCE=2

# The Makefile: refused at parse time, before anything runs.
mk() {
    local want="$1" pat="$2"
    shift 2
    local rc=0
    # Without the caller's make variables (`make test RADIO_PSA=1` passes
    # its own down, in MAKEFLAGS and the environment): each check names
    # what it builds.
    env -u MAKEFLAGS -u MFLAGS -u MAKELEVEL -u RADIO_PSA -u RADIO_NET_CHANNEL -u RADIO_ALLOW_CH26 -u RADIO_FP_COALESCE \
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
mk pass "" RADIO_NET_CHANNEL=26 RADIO_ALLOW_CH26=1
mk fail "protected channel" RADIO_NET_CHANNEL=26
mk fail "protected channel" RADIO_NET_CHANNEL=26 RADIO_ALLOW_CH26=0
mk fail "RADIO_NET_CHANNEL=26 only" RADIO_ALLOW_CH26=1
mk fail "must be 0 or 1" RADIO_NET_CHANNEL=26 RADIO_ALLOW_CH26=yes
mk pass "" RADIO_PSA=1
mk pass "" RADIO_PSA=0
mk fail "not for a channel-26 build" RADIO_NET_CHANNEL=26 RADIO_ALLOW_CH26=1 RADIO_PSA=1
mk fail "RADIO_PSA must be 0 or 1" RADIO_PSA=on
mk pass "" RADIO_FP_COALESCE=1
mk pass "" RADIO_FP_COALESCE=0
mk fail "RADIO_FP_COALESCE=1 is not for a channel-26 build" RADIO_NET_CHANNEL=26 RADIO_ALLOW_CH26=1 RADIO_FP_COALESCE=1
mk fail "RADIO_FP_COALESCE must be 0 or 1" RADIO_FP_COALESCE=on

# The default access mode (owner decision 2026-12-16, #87): polite spectrum
# access, except in a channel-26 build. The stamp in the build directory name
# (-psa<RADIO_PSA>-) shows what a build would use; read from make's database.
mkpsa() {
    local want="$1"
    shift
    local rc=0
    env -u MAKEFLAGS -u MFLAGS -u MAKELEVEL -u RADIO_PSA -u RADIO_NET_CHANNEL -u RADIO_ALLOW_CH26 -u RADIO_FP_COALESCE \
        make -pn --no-print-directory -C "$ROOT" clean BUILD_DIR="$T/build" "$@" >"$T/mk.txt" 2>&1 || rc=$?
    if [[ $rc == 0 ]] && grep -q -- "^DEVICE_STAMP := .*-psa$want-" "$T/mk.txt"; then
        ok
    else
        bad "make $*: expected stamp psa$want, rc $rc: $(grep -- '^DEVICE_STAMP' "$T/mk.txt" | head -c 400)"
    fi
}
mkpsa 1
mkpsa 1 RADIO_NET_CHANNEL=16
mkpsa 0 RADIO_PSA=0
mkpsa 1 RADIO_PSA=1
mkpsa 0 RADIO_NET_CHANNEL=26 RADIO_ALLOW_CH26=1
mkpsa 0 RADIO_NET_CHANNEL=26 RADIO_ALLOW_CH26=1 RADIO_PSA=0

# The default for Frame Pending follow-ups (owner decision 2026-12-19, #76):
# on, except in a channel-26 build; the stamp's -fp<RADIO_FP_COALESCE>-.
mkfp() {
    local want="$1"
    shift
    local rc=0
    env -u MAKEFLAGS -u MFLAGS -u MAKELEVEL -u RADIO_PSA -u RADIO_NET_CHANNEL -u RADIO_ALLOW_CH26 -u RADIO_FP_COALESCE \
        make -pn --no-print-directory -C "$ROOT" clean BUILD_DIR="$T/build" "$@" >"$T/mk.txt" 2>&1 || rc=$?
    if [[ $rc == 0 ]] && grep -q -- "^DEVICE_STAMP := .*-fp$want-" "$T/mk.txt"; then
        ok
    else
        bad "make $*: expected stamp fp$want, rc $rc: $(grep -- '^DEVICE_STAMP' "$T/mk.txt" | head -c 400)"
    fi
}
mkfp 1
mkfp 1 RADIO_NET_CHANNEL=16
mkfp 0 RADIO_FP_COALESCE=0
mkfp 1 RADIO_FP_COALESCE=1
mkfp 1 RADIO_PSA=0
mkfp 0 RADIO_NET_CHANNEL=26 RADIO_ALLOW_CH26=1
mkfp 0 RADIO_NET_CHANNEL=26 RADIO_ALLOW_CH26=1 RADIO_FP_COALESCE=0

# CMake: a refused value stops the configure before project(), so no
# toolchain is needed and nothing is built.
cm() {
    local pat="$1"
    shift
    local rc=0
    rm -rf "$T/cmake"
    cmake -S "$ROOT/cmake" -B "$T/cmake" "$@" >"$T/cm.txt" 2>&1 || rc=$?
    if [[ $rc != 0 ]] && grep -q -- "$pat" "$T/cm.txt"; then
        ok
    else
        bad "cmake $*: expected a refusal with '$pat', rc $rc: $(head -c 600 "$T/cm.txt")"
    fi
}
# cmpsa <pattern> <cmake args>: the configure's "Radio:" line names the access
# mode it chose (printed before anything later can stop the configure, so the
# result of the configure does not matter here).
cmpsa() {
    local pat="$1"
    shift
    rm -rf "$T/cmake"
    cmake -S "$ROOT/cmake" -B "$T/cmake" "$@" >"$T/cm.txt" 2>&1 || true
    if grep -q -- "$pat" "$T/cm.txt"; then
        ok
    else
        bad "cmake $*: no '$pat' in: $(head -c 600 "$T/cm.txt")"
    fi
}
cmpsa "POLITE SPECTRUM ACCESS (RADIO_PSA=ON)"
cmpsa "POLITE SPECTRUM ACCESS (RADIO_PSA=ON)" -DRADIO_NET_CHANNEL=16
cmpsa "(RADIO_PSA=OFF)" -DRADIO_PSA=OFF
cmpsa "(RADIO_PSA=OFF)" -DRADIO_NET_CHANNEL=26 -DRADIO_ALLOW_CH26=ON
cmpsa "(RADIO_PSA=OFF)" -DRADIO_NET_CHANNEL=26 -DRADIO_ALLOW_CH26=ON -DRADIO_PSA=OFF
# The same for Frame Pending follow-ups, its own "Radio:" line.
cmpsa "frame pending follow-ups on (RADIO_FP_COALESCE=ON)"
cmpsa "frame pending follow-ups on (RADIO_FP_COALESCE=ON)" -DRADIO_NET_CHANNEL=16
cmpsa "frame pending follow-ups on (RADIO_FP_COALESCE=ON)" -DRADIO_PSA=OFF
cmpsa "frame pending follow-ups off (RADIO_FP_COALESCE=OFF)" -DRADIO_FP_COALESCE=OFF
cmpsa "frame pending follow-ups off (RADIO_FP_COALESCE=OFF)" -DRADIO_NET_CHANNEL=26 -DRADIO_ALLOW_CH26=ON
cmpsa "frame pending follow-ups off (RADIO_FP_COALESCE=OFF)" -DRADIO_NET_CHANNEL=26 -DRADIO_ALLOW_CH26=ON \
    -DRADIO_FP_COALESCE=OFF
cm "protected channel" -DRADIO_NET_CHANNEL=26
cm "protected channel" -DRADIO_NET_CHANNEL=26 -DRADIO_ALLOW_CH26=OFF
cm "for RADIO_NET_CHANNEL=26 only" -DRADIO_ALLOW_CH26=ON
cm "within 5 channels" -DRADIO_NET_CHANNEL=25
cm "within 5 channels" -DRADIO_NET_CHANNEL=22
cm "0-49" -DRADIO_NET_CHANNEL=50
cm "0-49" -DRADIO_NET_CHANNEL=016
cm "0-49" -DRADIO_NET_CHANNEL=x
cm "must be ON or OFF" -DRADIO_NET_CHANNEL=26 -DRADIO_ALLOW_CH26=maybe
cm "not for a channel-26 build" -DRADIO_NET_CHANNEL=26 -DRADIO_ALLOW_CH26=ON -DRADIO_PSA=ON
cm "RADIO_PSA 'maybe' must be ON or OFF" -DRADIO_PSA=maybe
cm "RADIO_FP_COALESCE=ON is not for a channel-26 build" -DRADIO_NET_CHANNEL=26 -DRADIO_ALLOW_CH26=ON \
    -DRADIO_FP_COALESCE=ON
cm "RADIO_FP_COALESCE 'maybe' must be ON or OFF" -DRADIO_FP_COALESCE=maybe
# Channel 26 with its opt-in but no pairing target (rule 6). config/local.cmake,
# if present, may name one, so this check runs only without it.
if [[ ! -e $ROOT/config/local.cmake ]]; then
    cm "needs PAIR_TARGET_EUI64" -DRADIO_NET_CHANNEL=26 -DRADIO_ALLOW_CH26=ON
else
    echo "test_channel_build: config/local.cmake present, CMake check without a pairing target skipped"
fi
rm -rf "$T/cmake"

echo "test_channel_build: $checks checks, $fails failed"
[[ $fails == 0 ]]
