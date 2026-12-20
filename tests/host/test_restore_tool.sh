#!/usr/bin/env bash
# Host test of tools/restore.sh's checks before it touches a bridge, with
# made-up backups and a fake `openocd` first on PATH that only records that
# it was started: a damaged or incomplete backup, wrong sizes, an entry
# missing from SHA256SUMS, bad option combinations and --save folders are
# all refused at step 'prepare', before any OpenOCD runs. A good backup
# gets past these checks (what follows depends on the machine: no ST-Link,
# or the fake OpenOCD giving no result; never real hardware).
# Usage: test_restore_tool.sh <scratch dir>
set -euo pipefail
T="$(realpath -m "$1")"
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
rm -rf "$T"
mkdir -p "$T/bin" "$T/tmp"
export TMPDIR="$T/tmp"
fails=0
checks=0
ok() { checks=$((checks + 1)); }
bad() { checks=$((checks + 1)); fails=$((fails + 1)); echo "FAIL test_restore_tool: $*"; }

cat >"$T/bin/openocd" <<EOF
#!/bin/sh
echo "\$*" >>"$T/openocd-called"
[ "\$1" = --version ] && echo "Open On-Chip Debugger (fake)"
exit 1
EOF
chmod +x "$T/bin/openocd"
export PATH="$T/bin:$PATH"

# A made-up backup in $1 (not a real bridge's).
mkbackup() {
    local d=$1
    mkdir -p "$d"
    head -c 524288 /dev/urandom >"$d/internal.bin"
    head -c 2097152 /dev/urandom >"$d/external.bin"
    printf '\xef\xaa\x10\x55\xef\xaa\x10\x55\xff\x7f\x00\x80\xff\x7f\x00\x80' >"$d/option-bytes.bin"
    head -c 12 /dev/urandom >"$d/uid.bin"
    head -c 528 /dev/zero | tr '\0' '\377' >"$d/otp.bin"
    (cd "$d" && sha256sum internal.bin external.bin option-bytes.bin otp.bin uid.bin >SHA256SUMS)
}

# refused <name> <expected text> <restore.sh args...>: exit 1 or 2 at step
# prepare (or the usage), the text in the output, no OpenOCD started.
refused() {
    local name=$1 want=$2 rc=0
    shift 2
    rm -f "$T/openocd-called"
    "$ROOT/tools/restore.sh" "$@" </dev/null >"$T/out" 2>&1 || rc=$?
    if [[ $rc == 0 ]]; then
        bad "$name: accepted"
    elif ! grep -qF -- "$want" "$T/out"; then
        bad "$name: no '$want' in: $(head -c 600 "$T/out")"
    elif [[ -e $T/openocd-called ]]; then
        bad "$name: OpenOCD was started"
    elif grep -q "^ERROR" "$T/out" && ! grep -q "at step 'prepare'" "$T/out"; then
        bad "$name: refused after step prepare"
    else
        ok
    fi
}

mkbackup "$T/good"
refused "no folder" "is not a folder" "$T/none"
refused "no argument" "Usage:"
refused "two folders" "Usage:" "$T/good" "$T/good"
refused "unknown option" "Usage:" --force "$T/good"

cp -r "$T/good" "$T/nouid"
rm "$T/nouid/uid.bin"
refused "uid.bin missing" "has no uid.bin" "$T/nouid"

cp -r "$T/good" "$T/damaged"
# One bit flipped (a fixed byte could already hold the value written).
b=$(od -An -tu1 -j4096 -N1 "$T/damaged/external.bin" | tr -d ' ')
printf "\\$(printf %03o $((b ^ 1)))" | dd of="$T/damaged/external.bin" bs=1 seek=4096 conv=notrunc status=none
refused "damaged" "does not match its SHA256SUMS" "$T/damaged"

cp -r "$T/good" "$T/short"
head -c 262144 /dev/urandom >"$T/short/internal.bin"
(cd "$T/short" && sha256sum internal.bin external.bin option-bytes.bin otp.bin uid.bin >SHA256SUMS)
refused "short internal" "internal.bin is 262144 bytes, expected 524288" "$T/short"

cp -r "$T/good" "$T/unlisted"
grep -v ' option-bytes.bin$' "$T/good/SHA256SUMS" >"$T/unlisted/SHA256SUMS"
refused "unlisted" "does not list option-bytes.bin once" "$T/unlisted"

cp -r "$T/good" "$T/otpunlisted"
grep -v ' otp.bin$' "$T/good/SHA256SUMS" >"$T/otpunlisted/SHA256SUMS"
refused "otp.bin not listed" "does not list otp.bin once" "$T/otpunlisted"

cp -r "$T/good" "$T/otpshort"
head -c 100 /dev/zero >"$T/otpshort/otp.bin"
(cd "$T/otpshort" && sha256sum internal.bin external.bin option-bytes.bin otp.bin uid.bin >SHA256SUMS)
refused "short otp.bin" "otp.bin is 100 bytes, expected 528" "$T/otpshort"

refused "save and check" "--save is for a restore" --check --save "$T/save" "$T/good"
refused "save into the backup" "another folder than the backup" --save "$T/good" "$T/good"
refused "save into a backup" "already holds a backup" --save "$T/damaged" "$T/good"
refused "save into git" "inside the git repository" --save "$ROOT/build/restore-save-test" "$T/good"

# A good backup passes the checks: whatever stops it then is not 'prepare'.
rm -f "$T/openocd-called"
rc=0
"$ROOT/tools/restore.sh" --check "$T/good" </dev/null >"$T/out" 2>&1 || rc=$?
if grep -q "at step 'prepare'" "$T/out"; then
    bad "good backup refused at prepare: $(head -c 600 "$T/out")"
else
    ok
fi
if ls "$T/good"/restore-*.log >/dev/null 2>&1; then ok; else bad "no log in the backup folder"; fi
# No work folder (copies of the backup) left behind, by any run.
if [[ -z $(ls -A "$T/tmp") ]]; then ok; else bad "left in TMPDIR: $(ls "$T/tmp")"; fi

echo "test_restore_tool: $checks checks, $fails failed"
[[ $fails == 0 ]]
