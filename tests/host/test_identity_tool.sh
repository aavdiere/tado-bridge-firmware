#!/usr/bin/env bash
# Host test of the identity provisioning tool (#21, tools/identity/identity.c)
# with made-up values (not a real bridge): extraction from a fake backup,
# slot choice on a stock image, read-back as the firmware loads it, refusal
# to replace a different identity, and "nothing to write" when it is there.
# Version 2 with the MAC (#39) and version 3 with the auth/token credential
# (#59): upgrades without --replace, what older firmware still finds, and
# refused or blank credentials. The MAC from the backup (configuration page
# + 0x3a): taken, blank, refused when not globally administered unicast, and
# an explicit MAC that agrees or disagrees with it. Made-up values only.
# Usage: test_identity_tool.sh <tool> <scratch dir>
set -euo pipefail
TOOL="$1"
T="$2"
rm -rf "$T"
mkdir -p "$T"
fails=0
checks=0
ok() { checks=$((checks + 1)); }
bad() { checks=$((checks + 1)); fails=$((fails + 1)); echo "FAIL test_identity_tool: $*"; }
expect() { if eval "$1"; then ok; else bad "$1"; fi; }
NL=$'\n'

blank() { head -c 4096 /dev/zero | LC_ALL=C tr '\0' '\377' >"$1"; }
noise() { head -c 4096 /dev/urandom >"$1"; }

# Fake internal-flash backup: 64 KB of 0xFF, the configuration page at
# 0x4000: marker at +6, serial u32 LE at +14 (1234567890 = 0x499602D2),
# EUI-64 at +50.
head -c 65536 /dev/zero | LC_ALL=C tr '\0' '\377' >"$T/backup.img"
printf '\x42\x49\x00\x00\x54\x46' | dd of="$T/backup.img" bs=1 seek=$((0x4006)) conv=notrunc status=none
printf '\xd2\x02\x96\x49' | dd of="$T/backup.img" bs=1 seek=$((0x400e)) conv=notrunc status=none
printf '\x00\x1b\xc5\x07\x00\x00\x00\x2a' | dd of="$T/backup.img" bs=1 seek=$((0x4032)) conv=notrunc status=none

# The MAC's place (+0x3a) and the credential's (+0x5a) are blank (0xFF) in
# this one: no MAC, no credential.
out="$("$TOOL" from-backup "$T/backup.img")"
expect '[[ ${out%%$NL*} == "backup: serial IB.. (12 characters), EUI-64 ..:..:..:..:..:..:..:2a, no MAC, no credential" && $out == *"${NL}note: no MAC at the configuration page + 0x3a (blank)"* && $out == *"${NL}note: no credential"* ]]'
# serial: the serial alone, for registering the bridge in tanoclo.
expect '[[ "$("$TOOL" serial "$T/backup.img")" == "IB1234567890" ]]'
expect '[[ "$("$(dirname "$0")/../../tools/identity/provision.sh" --show-serial "$T/backup.img")" == "IB1234567890" ]]'
out="$("$TOOL" --show from-backup "$T/backup.img")"
expect '[[ ${out%%$NL*} == "backup: serial IB1234567890, EUI-64 00 1b c5 07 00 00 00 2a, no MAC, no credential" ]]'
# Default output of every command carries no full serial or EUI-64.
out="$("$TOOL" from-backup "$T/backup.img" 2>&1)"
expect '[[ $out != *1234567890* && $out != *"00 1b c5"* ]]'

# Stock image: slot A holds stock data, slot B blank. The first record goes
# to slot A, the invalid one.
noise "$T/a.img"
blank "$T/b.img"
out="$("$TOOL" make --backup "$T/backup.img" "$T/a.img" "$T/b.img" "$T/new.img")"
expect '[[ $out == *"sector 0x100000"* && $out == *"record seq 1"* ]]'
expect '[[ $(stat -c %s "$T/new.img") == 4096 ]]'
expect '[[ $(head -c 4 "$T/new.img") == IDN1 ]]'
# The rest of the sector after the 40-byte record is blank.
expect '[[ $(tail -c +41 "$T/new.img" | LC_ALL=C tr -d "\377" | wc -c) == 0 ]]'
# As the firmware loads it, by both ways of naming the identity.
expect '"$TOOL" check --backup "$T/backup.img" "$T/new.img" "$T/b.img" >/dev/null'
expect '"$TOOL" check --serial IB1234567890 --eui64 "00:1b:c5:07:00:00:00:2a" "$T/new.img" "$T/b.img" >/dev/null'
expect '! "$TOOL" check --serial IB1234567891 --eui64 "00 1b c5 07 00 00 00 2a" "$T/new.img" "$T/b.img" >/dev/null 2>&1'
# The stock data itself is no identity.
expect '! "$TOOL" check --backup "$T/backup.img" "$T/a.img" "$T/b.img" >/dev/null 2>&1'

# Already there: nothing to write.
out="$("$TOOL" make --backup "$T/backup.img" "$T/new.img" "$T/b.img" "$T/again.img")"
expect '[[ $out == *"sector none"* && ! -e "$T/again.img" ]]'
# A different identity is refused without --replace, and goes to slot B
# with seq 2 with it.
expect '! "$TOOL" make --serial IB0000000001 --eui64 001bc5070000002b "$T/new.img" "$T/b.img" "$T/x.img" >/dev/null 2>&1'
out="$("$TOOL" make --replace --serial IB0000000001 --eui64 001bc5070000002b "$T/new.img" "$T/b.img" "$T/x.img")"
expect '[[ $out == *"sector 0x101000"* && $out == *"record seq 2"* ]]'
expect '"$TOOL" check --serial IB0000000001 --eui64 001bc5070000002b "$T/new.img" "$T/x.img" >/dev/null'

# Refused inputs.
expect '! "$TOOL" make --serial ib1 --eui64 001bc5070000002b "$T/a.img" "$T/b.img" "$T/y.img" >/dev/null 2>&1'
expect '! "$TOOL" make --serial IB1 --eui64 001bc6070000002b "$T/a.img" "$T/b.img" "$T/y.img" >/dev/null 2>&1'
expect '! "$TOOL" make --serial IB1 --eui64 001bc507000000 "$T/a.img" "$T/b.img" "$T/y.img" >/dev/null 2>&1'
head -c 4095 "$T/b.img" >"$T/short.img"
expect '! "$TOOL" make --backup "$T/backup.img" "$T/a.img" "$T/short.img" "$T/y.img" >/dev/null 2>&1'
expect '[[ ! -e "$T/y.img" ]]'
# A backup without the marker, and one with two markers that disagree.
blank "$T/nomark.img"
expect '! "$TOOL" from-backup "$T/nomark.img" >/dev/null 2>&1'
expect '! "$TOOL" serial "$T/nomark.img" >/dev/null 2>&1'
cp "$T/backup.img" "$T/two.img"
printf '\x42\x49\x00\x00\x54\x46\xff\xff\x01' | dd of="$T/two.img" bs=1 seek=$((0x8006)) conv=notrunc status=none
expect '! "$TOOL" from-backup "$T/two.img" >/dev/null 2>&1'

# Version 2 with the Ethernet MAC (#39). Made-up, locally administered MACs
# (not a real bridge's), from a file as the owner keeps it.
printf '06:00:5e:39:00:2a\n' >"$T/mac.txt"
printf '06:00:5e:39:00:2b\n' >"$T/mac2.txt"
# The bench unit's state: v1 seq 1 in slot A, slot B blank.
expect '"$TOOL" check --backup "$T/backup.img" "$T/new.img" "$T/b.img" >/dev/null'
# Adding the MAC to the same serial and EUI-64 needs no --replace; it goes
# to slot B with seq 2, and slot A keeps the v1 record for a firmware from
# before #39.
out="$("$TOOL" make --backup "$T/backup.img" --mac-file "$T/mac.txt" "$T/new.img" "$T/b.img" "$T/v2b.img")"
expect '[[ $out == *"adding the MAC"* && $out == *"sector 0x101000"* && $out == *"record seq 2, version 2"* ]]'
expect '[[ $out == *"reads only version 1 finds the version 1 record seq 1"* ]]'
expect '[[ $out == *"MAC set"* ]]'
# The MAC is not in the default output, only with --show.
expect '[[ $out != *"5e:39"* && $out != *"5e 39"* && $out != *"5e39"* ]]'
out="$("$TOOL" --show check --backup "$T/backup.img" --mac-file "$T/mac.txt" "$T/new.img" "$T/v2b.img")"
expect '[[ $out == *"MAC 06:00:5e:39:00:2a"* && $out == *"identity record OK"* && $out == *"version 2"* ]]'
# The record loads with this MAC only: not without one, not with another.
expect '! "$TOOL" check --backup "$T/backup.img" "$T/new.img" "$T/v2b.img" >/dev/null 2>&1'
expect '! "$TOOL" check --backup "$T/backup.img" --mac-file "$T/mac2.txt" "$T/new.img" "$T/v2b.img" >/dev/null 2>&1'
expect '"$TOOL" check --serial IB1234567890 --eui64 001bc5070000002a --mac 06-00-5e-39-00-2a "$T/new.img" "$T/v2b.img" >/dev/null'
# The v2 record is the newest: written slot B holds it after the v1 record,
# the rest of the sector after the 46-byte record is blank.
expect '[[ $(tail -c +47 "$T/v2b.img" | LC_ALL=C tr -d "\377" | wc -c) == 0 ]]'
# Already there: nothing to write.
out="$("$TOOL" make --backup "$T/backup.img" --mac-file "$T/mac.txt" "$T/new.img" "$T/v2b.img" "$T/again.img")"
expect '[[ $out == *"sector none"* && ! -e "$T/again.img" ]]'
# Another MAC, or none, is a replacement.
expect '! "$TOOL" make --backup "$T/backup.img" --mac-file "$T/mac2.txt" "$T/new.img" "$T/v2b.img" "$T/v2a.img" >/dev/null 2>&1'
expect '! "$TOOL" make --backup "$T/backup.img" "$T/new.img" "$T/v2b.img" "$T/v2a.img" >/dev/null 2>&1'
expect '[[ ! -e "$T/v2a.img" ]]'
out="$("$TOOL" make --replace --backup "$T/backup.img" --mac-file "$T/mac2.txt" "$T/new.img" "$T/v2b.img" "$T/v2a.img")"
expect '[[ $out == *"sector 0x100000"* && $out == *"record seq 3, version 2"* && $out == *"no version 1 record left"* ]]'
expect '"$TOOL" check --backup "$T/backup.img" --mac-file "$T/mac2.txt" "$T/v2a.img" "$T/v2b.img" >/dev/null'
# Refused MACs: group address, all zero, too short, two lines, not hex.
for bad in '07:00:5e:39:00:2a' '00:00:00:00:00:00' 'ff:ff:ff:ff:ff:ff' '06:00:5e:39:00' $'06:00:5e:39:00:2a\n06:00:5e:39:00:2b' '06:00:5e:39:00:zz'; do
    printf '%s\n' "$bad" >"$T/badmac.txt"
    expect '! "$TOOL" make --backup "$T/backup.img" --mac-file "$T/badmac.txt" "$T/a.img" "$T/b.img" "$T/y.img" >/dev/null 2>&1'
done
expect '! "$TOOL" make --backup "$T/backup.img" --mac-file "$T/none.txt" "$T/a.img" "$T/b.img" "$T/y.img" >/dev/null 2>&1'
expect '[[ ! -e "$T/y.img" ]]'
# A refused MAC file's contents are not echoed.
printf '07:00:5e:39:00:2a\n' >"$T/badmac.txt"
out="$("$TOOL" make --backup "$T/backup.img" --mac-file "$T/badmac.txt" "$T/a.img" "$T/b.img" "$T/y.img" 2>&1 || true)"
expect '[[ $out != *"5e:39"* ]]'

# --- Version 3: the auth/token credential (#59) ------------------------------
# Made-up credentials (not a real bridge's): a backup with one at the
# configuration page + 0x5a, and files as --cred-file reads them.
cp "$T/backup.img" "$T/backup3.img"
printf '\xc1\xc2\xc3\xc4\xc5\xc6\xc7\xc8\xc9\xca\xcb\xcc\xcd\xce\xcf\xd0' | dd of="$T/backup3.img" bs=1 seek=$((0x405a)) conv=notrunc status=none
printf 'c1c2c3c4c5c6c7c8c9cacbcccdcecfd0\n' >"$T/cred.txt"
printf 'c1 c2 c3 c4 c5 c6 c7 c8 c9 ca cb cc cd ce cf d1\n' >"$T/cred2.txt"
out="$("$TOOL" from-backup "$T/backup3.img")"
expect '[[ ${out%%$NL*} == "backup: serial IB.. (12 characters), EUI-64 ..:..:..:..:..:..:..:2a, no MAC, credential set" && $out != *"note: no credential"* ]]'
out="$("$TOOL" --show from-backup "$T/backup3.img")"
expect '[[ ${out%%$NL*} == *"credential c1 c2 c3 c4 c5 c6 c7 c8 c9 ca cb cc cd ce cf d0" ]]'
# An all-zero field is no credential either.
cp "$T/backup.img" "$T/backup0.img"
head -c 16 /dev/zero | dd of="$T/backup0.img" bs=1 seek=$((0x405a)) conv=notrunc status=none
out="$("$TOOL" from-backup "$T/backup0.img")"
expect '[[ $out == *"no credential"* && $out != *"credential set"* ]]'
# Two markers whose credentials disagree are refused.
cp "$T/backup3.img" "$T/two3.img"
dd if="$T/backup3.img" of="$T/two3.img" bs=1 skip=$((0x4000)) seek=$((0x8000)) count=128 conv=notrunc status=none
expect '"$TOOL" from-backup "$T/two3.img" >/dev/null'
printf '\x00' | dd of="$T/two3.img" bs=1 seek=$((0x805a)) conv=notrunc status=none
expect '! "$TOOL" from-backup "$T/two3.img" >/dev/null 2>&1'

# The bench unit's state since #39: v1 seq 1 in slot A (new.img), v2 seq 2
# in slot B (v2b.img). Adding the credential needs no --replace; the v3
# record goes to slot A, so slot B keeps the v2 record for a firmware from
# before #59 (a rollback, #24).
out="$("$TOOL" make --backup "$T/backup3.img" --mac-file "$T/mac.txt" "$T/new.img" "$T/v2b.img" "$T/v3a.img")"
expect '[[ $out == *"adding the credential"*"(version 2 to 3)"* && $out == *"sector 0x100000"* && $out == *"record seq 3, version 3"* ]]'
expect '[[ $out == *"reads only versions 1 and 2 finds the version 2 record seq 2"* && $out == *"no version 1 record left"* ]]'
expect '[[ $out == *"MAC set, credential set"* ]]'
# The rest of the sector after the 62-byte record is blank.
expect '[[ $(tail -c +63 "$T/v3a.img" | LC_ALL=C tr -d "\377" | wc -c) == 0 ]]'
# Neither the credential nor the MAC in the default output.
expect '[[ $out != *c1c2* && $out != *"c1 c2"* && $out != *"5e:39"* ]]'
# It loads with this credential only; the same identity by --serial and
# --cred-file too.
expect '"$TOOL" check --backup "$T/backup3.img" --mac-file "$T/mac.txt" "$T/v3a.img" "$T/v2b.img" >/dev/null'
expect '"$TOOL" check --serial IB1234567890 --eui64 001bc5070000002a --cred-file "$T/cred.txt" --mac-file "$T/mac.txt" "$T/v3a.img" "$T/v2b.img" >/dev/null'
expect '! "$TOOL" check --serial IB1234567890 --eui64 001bc5070000002a --cred-file "$T/cred2.txt" --mac-file "$T/mac.txt" "$T/v3a.img" "$T/v2b.img" >/dev/null 2>&1'
expect '! "$TOOL" check --backup "$T/backup.img" --mac-file "$T/mac.txt" "$T/v3a.img" "$T/v2b.img" >/dev/null 2>&1'
out="$("$TOOL" --show check --backup "$T/backup3.img" --mac-file "$T/mac.txt" "$T/v3a.img" "$T/v2b.img")"
expect '[[ $out == *"version 3"* && $out == *"credential c1 c2"* && $out == *"identity record OK"* ]]'
# Already there: nothing to write.
out="$("$TOOL" make --backup "$T/backup3.img" --mac-file "$T/mac.txt" "$T/v3a.img" "$T/v2b.img" "$T/again.img")"
expect '[[ $out == *"sector none"* && ! -e "$T/again.img" ]]'
# Another credential, or none (back to v2), is a replacement.
expect '! "$TOOL" make --serial IB1234567890 --eui64 001bc5070000002a --cred-file "$T/cred2.txt" --mac-file "$T/mac.txt" "$T/v3a.img" "$T/v2b.img" "$T/v3b.img" >/dev/null 2>&1'
expect '! "$TOOL" make --backup "$T/backup.img" --mac-file "$T/mac.txt" "$T/v3a.img" "$T/v2b.img" "$T/v3b.img" >/dev/null 2>&1'
expect '[[ ! -e "$T/v3b.img" ]]'
# With --replace: slot B, seq 4; now no v1 or v2 record is left.
out="$("$TOOL" make --replace --serial IB1234567890 --eui64 001bc5070000002a --cred-file "$T/cred2.txt" --mac-file "$T/mac.txt" "$T/v3a.img" "$T/v2b.img" "$T/v3b.img")"
expect '[[ $out == *"sector 0x101000"* && $out == *"record seq 4, version 3"* && $out == *"reads only versions 1 and 2 finds no identity"* ]]'
expect '"$TOOL" check --serial IB1234567890 --eui64 001bc5070000002a --cred-file "$T/cred2.txt" --mac-file "$T/mac.txt" "$T/v3a.img" "$T/v3b.img" >/dev/null'
# Back to v2 with --replace: slot A, seq 5.
out="$("$TOOL" make --replace --backup "$T/backup.img" --mac-file "$T/mac.txt" "$T/v3a.img" "$T/v3b.img" "$T/v2a.img")"
expect '[[ $out == *"sector 0x100000"* && $out == *"record seq 5, version 2"* ]]'

# Version 1 straight to 3 (MAC and credential at once): slot B, seq 2; a
# firmware from before #59 (and #39) finds the version 1 record.
out="$("$TOOL" make --backup "$T/backup3.img" --mac-file "$T/mac.txt" "$T/new.img" "$T/b.img" "$T/v13.img")"
expect '[[ $out == *"adding the MAC and the credential"*"(version 1 to 3)"* && $out == *"sector 0x101000"* && $out == *"record seq 2, version 3"* ]]'
expect '[[ $out == *"reads only versions 1 and 2 finds the version 1 record seq 1"* ]]'
# Version 3 without a MAC, from scratch (stock slot A): slot A, seq 1.
out="$("$TOOL" make --serial IB1234567890 --eui64 001bc5070000002a --cred-file "$T/cred.txt" "$T/a.img" "$T/b.img" "$T/v3n.img")"
expect '[[ $out == *"sector 0x100000"* && $out == *"record seq 1, version 3"* && $out == *"no MAC, credential set"* ]]'
expect '"$TOOL" check --backup "$T/backup3.img" "$T/v3n.img" "$T/b.img" >/dev/null'
expect '! "$TOOL" check --backup "$T/backup3.img" --mac-file "$T/mac.txt" "$T/v3n.img" "$T/b.img" >/dev/null 2>&1'

# Refused credential files: blank (all 00, all ff), short, long, two lines,
# not hex; and a missing file. --cred-file goes with --serial only.
for bad in '00000000000000000000000000000000' 'ffffffffffffffffffffffffffffffff' 'c1c2c3c4c5c6c7c8c9cacbcccdcecf' 'c1c2c3c4c5c6c7c8c9cacbcccdcecfd0d1' $'c1c2c3c4c5c6c7c8\nc9cacbcccdcecfd0' 'c1c2c3c4c5c6c7c8c9cacbcccdcecfzz'; do
    printf '%s\n' "$bad" >"$T/badcred.txt"
    expect '! "$TOOL" make --serial IB1234567890 --eui64 001bc5070000002a --cred-file "$T/badcred.txt" "$T/a.img" "$T/b.img" "$T/y.img" >/dev/null 2>&1'
done
expect '! "$TOOL" make --serial IB1234567890 --eui64 001bc5070000002a --cred-file "$T/none.txt" "$T/a.img" "$T/b.img" "$T/y.img" >/dev/null 2>&1'
expect '! "$TOOL" make --backup "$T/backup3.img" --cred-file "$T/cred.txt" "$T/a.img" "$T/b.img" "$T/y.img" >/dev/null 2>&1'
expect '[[ ! -e "$T/y.img" ]]'
# A refused credential file's contents are not echoed.
printf 'c1c2c3c4c5c6c7c8c9cacbcccdcecf\n' >"$T/badcred.txt"
out="$("$TOOL" make --serial IB1234567890 --eui64 001bc5070000002a --cred-file "$T/badcred.txt" "$T/a.img" "$T/b.img" "$T/y.img" 2>&1 || true)"
expect '[[ $out != *c1c2* && $out == *"16 bytes in hex"* ]]'

# --- The Ethernet MAC from the backup (configuration page + 0x3a) -------------
# Made-up MACs (not a real bridge's). A globally administered unicast one is
# taken: the record is version 3 with MAC and credential from the backup
# alone, no --mac-file.
cp "$T/backup3.img" "$T/backupm.img"
printf '\x00\x50\xc2\x39\x00\x2a' | dd of="$T/backupm.img" bs=1 seek=$((0x403a)) conv=notrunc status=none
printf '00:50:c2:39:00:2a\n' >"$T/macg.txt"
printf '00:50:c2:39:00:2b\n' >"$T/macg2.txt"
out="$("$TOOL" from-backup "$T/backupm.img")"
expect '[[ $out == "backup: serial IB.. (12 characters), EUI-64 ..:..:..:..:..:..:..:2a, MAC set, credential set" ]]'
out="$("$TOOL" --show from-backup "$T/backupm.img")"
expect '[[ $out == *", MAC 00:50:c2:39:00:2a, credential c1 c2"* ]]'
out="$("$TOOL" make --backup "$T/backupm.img" "$T/a.img" "$T/b.img" "$T/m3.img")"
expect '[[ $out == *"sector 0x100000"* && $out == *"record seq 1, version 3"* && $out == *"MAC set, credential set"* && $out != *"note: no MAC"* ]]'
expect '[[ $out != *"c2:39"* && $out != *"c2 39"* && $out != *c239* ]]'
# It loads as the MAC the backup holds, named either way.
expect '"$TOOL" check --backup "$T/backupm.img" "$T/m3.img" "$T/b.img" >/dev/null'
expect '"$TOOL" check --serial IB1234567890 --eui64 001bc5070000002a --cred-file "$T/cred.txt" --mac-file "$T/macg.txt" "$T/m3.img" "$T/b.img" >/dev/null'
expect '! "$TOOL" check --backup "$T/backup3.img" "$T/m3.img" "$T/b.img" >/dev/null 2>&1'
# An explicit MAC that agrees with the backup's is accepted (nothing new to
# write); one that disagrees is refused, by make and check alike, without
# echoing either value.
out="$("$TOOL" make --backup "$T/backupm.img" --mac-file "$T/macg.txt" "$T/m3.img" "$T/b.img" "$T/again.img")"
expect '[[ $out == *"sector none"* && ! -e "$T/again.img" ]]'
expect '"$TOOL" check --backup "$T/backupm.img" --mac 00-50-c2-39-00-2a "$T/m3.img" "$T/b.img" >/dev/null'
out="$("$TOOL" make --backup "$T/backupm.img" --mac-file "$T/macg2.txt" "$T/a.img" "$T/b.img" "$T/y.img" 2>&1 || true)"
expect '[[ $out == *"differs from the one in the backup"* && $out != *"c2:39"* && ! -e "$T/y.img" ]]'
expect '! "$TOOL" make --replace --backup "$T/backupm.img" --mac-file "$T/mac.txt" "$T/m3.img" "$T/b.img" "$T/y.img" >/dev/null 2>&1'
expect '! "$TOOL" check --backup "$T/backupm.img" --mac-file "$T/macg2.txt" "$T/m3.img" "$T/b.img" >/dev/null 2>&1'
expect '[[ ! -e "$T/y.img" ]]'
# Another MAC for the same identity: by --serial and --eui64, with --replace.
out="$("$TOOL" make --replace --serial IB1234567890 --eui64 001bc5070000002a --cred-file "$T/cred.txt" --mac-file "$T/macg2.txt" "$T/m3.img" "$T/b.img" "$T/m3b.img")"
expect '[[ $out == *"sector 0x101000"* && $out == *"record seq 2, version 3"* ]]'
# A bridge holding a different, locally administered MAC (the bench unit's
# record from the owner's old file): the backup's MAC is a replacement.
expect '! "$TOOL" make --backup "$T/backupm.img" "$T/v3a.img" "$T/v2b.img" "$T/y.img" >/dev/null 2>&1'
out="$("$TOOL" make --replace --backup "$T/backupm.img" "$T/v3a.img" "$T/v2b.img" "$T/m3c.img")"
expect '[[ $out == *"sector 0x101000"* && $out == *"record seq 4, version 3"* ]]'
expect '"$TOOL" check --backup "$T/backupm.img" "$T/v3a.img" "$T/m3c.img" >/dev/null'
# Version 1 to 2 with the backup's MAC alone (no credential in this backup).
cp "$T/backup.img" "$T/backupm2.img"
dd if="$T/backupm.img" of="$T/backupm2.img" bs=1 skip=$((0x403a)) seek=$((0x403a)) count=6 conv=notrunc status=none
out="$("$TOOL" make --backup "$T/backupm2.img" "$T/new.img" "$T/b.img" "$T/m2.img")"
expect '[[ $out == *"adding the MAC"*"(version 1 to 2)"* && $out == *"record seq 2, version 2"* ]]'
# Not taken from the backup: blank (all 00 or all ff), locally administered,
# group. The record has no MAC, a note says why; an explicit MAC then fills
# it in as before.
for bad in '\x00\x00\x00\x00\x00\x00' '\xff\xff\xff\xff\xff\xff' '\x02\x50\xc2\x39\x00\x2a' '\x01\x50\xc2\x39\x00\x2a' '\x03\x50\xc2\x39\x00\x2a'; do
    cp "$T/backup3.img" "$T/backupx.img"
    printf "$bad" | dd of="$T/backupx.img" bs=1 seek=$((0x403a)) conv=notrunc status=none
    out="$("$TOOL" from-backup "$T/backupx.img")"
    expect '[[ ${out%%$NL*} == *"no MAC, credential set" && $out == *"${NL}note: "*"0x3a"* ]]'
    out="$("$TOOL" make --backup "$T/backupx.img" "$T/a.img" "$T/b.img" "$T/x3.img")"
    expect '[[ $out == *"record seq 1, version 3"* && $out == *"no MAC, credential set"* && $out == *"note: "*"0x3a"* ]]'
    expect '[[ $out != *"c2:39"* && $out != *"c2 39"* && $out != *c239* ]]'
    out="$("$TOOL" make --backup "$T/backupx.img" --mac-file "$T/mac.txt" "$T/a.img" "$T/b.img" "$T/x3m.img")"
    expect '[[ $out == *"MAC set, credential set"* && $out != *"note: "*"0x3a"* ]]'
    rm -f "$T/x3.img" "$T/x3m.img"
done
out="$("$TOOL" from-backup "$T/backupx.img")"
expect '[[ $out == *"no unicast, globally administered MAC: not used"* ]]'
# Two markers whose MACs disagree are refused.
cp "$T/backupm.img" "$T/twom.img"
dd if="$T/backupm.img" of="$T/twom.img" bs=1 skip=$((0x4000)) seek=$((0x8000)) count=128 conv=notrunc status=none
expect '"$TOOL" from-backup "$T/twom.img" >/dev/null'
printf '\x2b' | dd of="$T/twom.img" bs=1 seek=$((0x803f)) conv=notrunc status=none
expect '! "$TOOL" from-backup "$T/twom.img" >/dev/null 2>&1'

# provision.sh refuses the tool's --show (the full MAC and credential would
# reach the terminal), before it builds, reads or writes anything. A fake
# openocd comes first in PATH in every provision.sh run here, so nothing
# ever reaches the ST-Link, and stdin is never a terminal.
mkdir -p "$T/bin"
printf '#!/bin/sh\ntouch "%s/openocd-ran"\nexit 1\n' "$T" >"$T/bin/openocd"
chmod +x "$T/bin/openocd"
PROVISION="$(cd "$(dirname "$0")/../../tools/identity" && pwd)/provision.sh"
prov() { PATH="$T/bin:$PATH" "$PROVISION" "$@" </dev/null 2>&1 || true; }
out="$(prov "$T/pw" --backup "$T/backup3.img" --show)"
expect '[[ $out == *"--show is not passed on"* && ! -e "$T/openocd-ran" && ! -e "$T/pw" ]]'
# The work folder must lie outside any git repository ($T is inside the
# work tree): a scratch folder from mktemp.
SCRATCH="$(mktemp -d)"
trap 'rm -rf "$SCRATCH"' EXIT
# Input the tool refuses: stopped before the bridge, with the tool's reason.
out="$(prov "$SCRATCH/w1" --serial ib123 --eui64 "00 1b c5 07 00 00 00 2a" --yes)"
expect '[[ $out == *"refused the input"* && ! -e "$T/openocd-ran" ]]'
# Not a terminal and no --yes: refused before the bridge, with the reason.
out="$(prov "$SCRATCH/w2" --backup "$T/backup3.img")"
expect '[[ $out == *"run this in an interactive terminal; it asks before writing"* && ! -e "$T/openocd-ran" ]]'
expect '[[ $out != *"#"[0-9]* ]]'
# With --yes it goes on to the bridge: the fake openocd answers nothing, so
# the run stops with the connection error, the log path, and nothing
# written (skipped without the Arm toolchain, which builds the stub).
if command -v arm-none-eabi-gcc >/dev/null; then
    out="$(prov "$SCRATCH/w3" --backup "$T/backup3.img" --yes)"
    if [[ $out == *"another OpenOCD is running"* ]]; then
        echo "test_identity_tool: an OpenOCD runs on this machine: --yes run not checked"
    else
        expect '[[ -e "$T/openocd-ran" && $out == *"could not connect"* && $out == *"bridge was not touched"* && $out == *"$SCRATCH/w3/openocd.log"* ]]'
        expect '[[ $out != *"#"[0-9]* ]]'
    fi
fi

rm -rf "$T"
echo "test_identity_tool: $checks checks, $fails failed"
[[ $fails == 0 ]]
