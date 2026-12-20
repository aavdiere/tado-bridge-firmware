#!/usr/bin/env bash
# Back up an IB01 over SWD (install guide, step 2): internal flash (512 KiB),
# external flash (2 MiB), option bytes, OTP and unique ID. Reads everything
# twice, in two separate OpenOCD sessions, and keeps the result only if
# both runs agree byte for byte. Read-only; then resets the bridge so its
# own firmware runs again (not with --halt).
#
# Usage: tools/backup.sh [-o|--out DIR] [--halt]
#   DIR     where the backup goes; created if missing. Must be outside any
#           git repository: the backup holds the bridge's network key and
#           identity. Without -o a temporary folder (mktemp -d) is used.
#   --halt  leave the core halted at the end instead of resetting it, so
#           the firmware does not run between this backup and what comes
#           next (tools/restore.sh --save and its final check). Every boot
#           of our firmware moves its frame counter log on by a reservation
#           (docs/design.md, "Counter log"): a backup followed by a boot no
#           longer holds the counter state, and restoring it would rewind
#           the counter. The core stays halted until a reset or power cycle.
#
# Needs openocd and arm-none-eabi-gcc (it builds its own SRAM stub,
# tools/swd-read/stub.c). Power the bridge over USB, ST-Link 3V3 open.
# Writes: internal.bin external.bin option-bytes.bin otp.bin uid.bin
# SHA256SUMS backup.log. Env: OPENOCD_INTERFACE (default
# interface/stlink.cfg), BACKUP_SWD_KHZ (default 4000).
set -euo pipefail
umask 077

repo=$(cd "$(dirname "$0")/.." && pwd)
issues=https://github.com/aavdiere/tado-bridge-firmware/issues
files=(internal.bin external.bin option-bytes.bin otp.bin uid.bin)
iface=${OPENOCD_INTERFACE:-interface/stlink.cfg}
# SWD clock in kHz. 4000 is the ST-Link V2's fastest; on the bench bridge
# 20 internal and 2 external reads at 4000 kHz were all exact
# (docs/hardware.md, "Backup tool and SWD speed"). attempt() falls back to 1800.
speed=${BACKUP_SWD_KHZ:-4000}
[[ $speed =~ ^[0-9]+$ ]] || { echo "BACKUP_SWD_KHZ must be a number (kHz)" >&2; exit 2; }

usage() { sed -n '8,19s/^# \{0,1\}//p' "$0"; }

out=
end=reset
while [ $# -gt 0 ]; do
    case $1 in
        -o|--out)  [ $# -ge 2 ] || { usage >&2; exit 2; }; out=$2; shift 2 ;;
        --out=*)   out=${1#--out=}; shift ;;
        --halt)    end=halt; shift ;;
        -h|--help) usage; exit 0 ;;
        *)         usage >&2; exit 2 ;;
    esac
done

# --- failure report --------------------------------------------------------

step=prepare
log=
devid=
jedec=
bar_open=0

end_bar() { if [ "$bar_open" = 1 ]; then echo >&2; bar_open=0; fi; }

first_line() { "$@" 2>&1 | head -n 1 || true; }

# die <cause> [detail...]: print what went wrong and a report for an issue.
die() {
    end_bar
    local cause=$1; shift
    {
        echo
        echo "ERROR: backup failed at step '$step'."
        echo "  $cause"
        for d in "$@"; do echo "  $d"; done
        echo
        if [[ $step == run* && $end == halt ]]; then
            echo "Nothing was written to the bridge's flash. The core was left halted"
            echo "(--halt); a reset or power cycle starts its firmware."
        elif [[ $step == run* ]]; then
            echo "Nothing was written to the bridge's flash. If it does not come back"
            echo "up by itself, unplug its USB power and plug it in again."
        fi
        [ "$step" = prepare ] && exit 1   # a usage error, not a bug: no report
        [ -n "$log" ] && [ -f "$log" ] && echo "Full OpenOCD log: $log"
        echo
        echo "If this does not help, open an issue at $issues/new"
        echo "and paste the report below. It holds no backup data, keys or serials."
        echo
        report "$cause" "$@" | sed -e "s|$HOME|~|g"
    } >&2
    exit 1
}

# The part to paste into an issue. No data is ever logged (backup.tcl).
report() {
    local cause=$1; shift
    echo '```'
    echo "tools/backup.sh failed"
    echo "step:      $step"
    echo "cause:     $cause"
    for d in "$@"; do echo "detail:    $d"; done
    echo "revision:  $(git -C "$repo" describe --always --dirty 2>/dev/null || echo unknown)"
    echo "os:        $(uname -srm) ($( (. /etc/os-release 2>/dev/null && echo "${PRETTY_NAME:-}") || true))"
    echo "openocd:   $(first_line openocd --version)"
    echo "gcc:       $(first_line arm-none-eabi-gcc --version)"
    echo "interface: $iface, SWD $speed kHz"
    echo "mcu:       ${devid:-not read}"
    echo "jedec:     ${jedec:-not read}"
    if [ -n "$log" ] && [ -f "$log" ]; then
        echo "openocd log, last 20 lines:"
        tail -n 20 "$log" | grep -iv 'serial' || true
    fi
    echo '```'
}

# --- output folder ---------------------------------------------------------

tmp_out=0
if [ -z "$out" ]; then
    out=$(mktemp -d "${TMPDIR:-/tmp}/ib01-backup.XXXXXX") || die "mktemp -d failed"
    tmp_out=1
else
    abs=$(realpath -m -- "$out")
    d=$abs
    while :; do
        if [ -e "$d/.git" ]; then
            die "$out is inside the git repository $d." \
                "The backup holds the bridge's network key: keep it outside any git repository, e.g. -o ~/ib01-backups/stock-$(date +%F)"
        fi
        [ "$d" = / ] && break
        d=$(dirname "$d")
    done
    mkdir -p -- "$abs" || die "cannot create $out"
    out=$abs
    for f in "${files[@]}" SHA256SUMS backup.log run1 run2; do
        [ -e "$out/$f" ] && die "$out already holds $f; refusing to overwrite a backup." \
            "Pick another folder with -o."
    done
fi
log=$out/backup.log
: >"$log"

# --- prerequisites and stub ------------------------------------------------

step=prerequisites
for t in openocd arm-none-eabi-gcc arm-none-eabi-nm cmp sha256sum timeout pgrep realpath; do
    command -v "$t" >/dev/null || die "$t not found." \
        "Install OpenOCD and the Arm GNU toolchain (install guide, steps 1 and 3)."
done
if pgrep -x openocd >/dev/null; then
    die "another OpenOCD is running; it holds the ST-Link." "Stop it and run again."
fi

step="build stub"
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
elf=$work/stub.elf
if ! arm-none-eabi-gcc -mcpu=cortex-m4 -mthumb -Os -ffreestanding -nostdlib -nostartfiles \
        -Wall -Wextra -Werror \
        -T "$repo/tools/swd-read/stub.ld" -o "$elf" "$repo/tools/swd-read/stub.c" >>"$log" 2>&1; then
    die "the SRAM stub did not build (arm-none-eabi-gcc)." "Compiler output is in $log."
fi
sym() { arm-none-eabi-nm "$elf" | awk -v s="$1" '$3 == s { print "0x" $1 }'; }
for s in stub_entry stub_idle mbox buf _end; do
    [ -n "$(sym $s)" ] || die "stub symbol $s missing"
done
# The read-only build: no write path (stub.c builds one only with
# -DSTUB_SECTOR_WRITE or -DSTUB_FULL_WRITE, never set here).
for s in sector_write sector_put flash_crc; do
    [ -z "$(sym $s)" ] || die "the stub was built with its write path ($s)"
done
# The stub must end below OpenOCD's work area (backup.tcl, stub.ld).
(( $(sym _end) <= 0x20018000 )) || die "stub reaches into OpenOCD's work area"

# --- one run ---------------------------------------------------------------

human() { awk -v b="$1" 'BEGIN { if (b >= 1048576) printf "%.1f MiB", b/1048576; else if (b >= 1024) printf "%d KiB", b/1024; else printf "%d B", b }'; }

label() {
    case $1 in
        system)   echo "system areas" ;;
        internal) echo "internal flash" ;;
        external) echo "external flash" ;;
        *)        echo "$1" ;;
    esac
}

cur=
bar() { # region done total
    local w=30 n=$(( $2 * 30 / $3 )) pct=$(( $2 * 100 / $3 )) fill
    if [ "$1" != "$cur" ]; then end_bar; cur=$1; fi
    if [ -t 2 ]; then
        fill=$(printf '%*s' "$n" '' | tr ' ' '#')
        printf '\r  %-15s [%-*s] %3d%%  %s / %s ' "$(label "$1")" "$w" "$fill" "$pct" \
            "$(human "$2")" "$(human "$3")" >&2
        bar_open=1
    elif [ "$2" -eq "$3" ]; then
        printf '  %-15s done, %s\n' "$(label "$1")" "$(human "$3")" >&2
    fi
}

# Likely cause when OpenOCD stopped before or at the connection.
connect_cause() {
    if grep -qiE 'open failed|LIBUSB_ERROR_ACCESS|unable to open|no device found' "$log"; then
        echo "no ST-Link found, or no permission to open it. Check that the ST-Link is plugged in; on Linux install OpenOCD's udev rules (60-openocd.rules) and replug it."
    elif grep -qiE "can't find|couldn't find|no such file" "$log"; then
        echo "OpenOCD could not find a config script ($iface or target/stm32f4x.cfg)."
    elif grep -qiE 'target voltage may be too low|voltage.*0\.0' "$log"; then
        echo "the ST-Link sees no target voltage: power the bridge over USB."
    elif grep -qiE 'init mode failed|Error connecting DP|unable to connect|Could not initialize the debug port|examination failed' "$log"; then
        echo "the ST-Link works but the MCU does not answer: check the TC2050 is seated (from the Ethernet connector side), the SWDIO/SWCLK/GND wiring (step 1), and that the bridge is powered over USB."
    else
        echo "OpenOCD could not connect to the bridge (see the log lines below)."
    fi
}

fail_cause() { # code text
    case $1 in
        connect|reset) connect_cause ;;
        devid)         echo "this is not the expected MCU: $2. Is this an IB01 bridge?" ;;
        flashsize)     echo "unexpected MCU flash size: $2." ;;
        rdp)           echo "$2. The flash cannot be read; this bridge is not as shipped." ;;
        jedec)         echo "$2. Check that this is an IB01; if it is, the flash or its bus may be faulty." ;;
        flash-busy)    echo "$2: the external flash stays busy. Unplug the bridge's USB, wait 10 s, plug it in and run again." ;;
        stub-timeout)  echo "$2: the SRAM stub hung. Power-cycle the bridge and run again." ;;
        stub-crash)    echo "$2: the SRAM stub faulted." ;;
        stub)          echo "$2." ;;
        transfer)      echo "$2: the SWD connection is unreliable. Re-seat the TC2050, keep the cable short, and run again." ;;
        *)             echo "unexpected OpenOCD error: $2" ;;
    esac
}

# One OpenOCD session. Sets failcode, failtext, rc; returns 1 on failure.
run() { # n end
    local n=$1 dir=$out/run$1 line ok=0 r d t
    failcode='' failtext='' rc=''
    rm -rf "$dir"
    mkdir -p "$dir"
    echo "Run $n of 2 (SWD $speed kHz)" >&2
    echo "=== run $n $(date -Is) swd $speed kHz" >>"$log"
    step="run $n: start openocd"
    cur=
    while IFS= read -r line; do
        printf '%s\n' "$line" >>"$log"
        case $line in
            "BACKUP PROGRESS "*)
                read -r _ _ r d t <<<"$line"; bar "$r" "$d" "$t" ;;
            "BACKUP STEP "*)   step="run $n: ${line#BACKUP STEP }" ;;
            "BACKUP DEVID "*)  devid=${line#BACKUP DEVID } ;;
            "BACKUP JEDEC "*)  jedec=${line#BACKUP JEDEC } ;;
            "BACKUP FAIL "*)
                read -r _ _ failcode failtext <<<"$line" ;;
            "BACKUP DONE")     ok=1 ;;
            "BACKUP-EXIT "*)   rc=${line#BACKUP-EXIT } ;;
        esac
    # The subshell inherits set -e: report OpenOCD's exit status from an if.
    # Its PID goes to a file for on_interrupt.
    done < <(openocd -f "$iface" -f target/stm32f4x.cfg \
                -c "set B_DIR {$dir}; set B_ELF {$elf}; set B_END $2; set B_FAIL $end; set B_SPEED $speed" \
                -c "set B_ENTRY $(sym stub_entry); set B_IDLE $(sym stub_idle)" \
                -c "set B_MBOX $(sym mbox); set B_BUF $(sym buf); set B_BUFSZ 0x10000" \
                -f "$repo/tools/swd-read/backup.tcl" 2>&1 &
             echo $! >"$work/openocd.pid"
             if wait $!; then echo "BACKUP-EXIT 0"; else echo "BACKUP-EXIT $?"; fi)
    rm -f "$work/openocd.pid"
    end_bar
    rm -f "$dir/.chunk"
    [ -z "$failcode" ] && [ "$rc" = 0 ] && [ "$ok" = 1 ] || return 1
    local f
    for f in "${files[@]}"; do
        [ -s "$dir/$f" ] || die "run $n did not produce $f."
    done
}

# A run; if it cannot connect or the link drops data at 4000 kHz, the same
# run once more at 1800 kHz (stm32f4x.cfg's default), then give up.
attempt() { # n end
    run "$@" && return
    case $failcode in
        connect|reset|transfer|"")
            if [ "$speed" -gt 1800 ]; then
                echo "  run $1 failed at $speed kHz ($failcode${failcode:+: }${failtext:-openocd exit $rc}); trying 1800 kHz" >&2
                speed=1800
                run "$@" && return
            fi ;;
    esac
    if [ -n "$failcode" ]; then
        die "$(fail_cause "$failcode" "$failtext")" "SWD clock $speed kHz"
    fi
    die "$(connect_cause)" "openocd exit status ${rc:-unknown}, SWD clock $speed kHz"
}

# Ctrl-C: OpenOCD ignores SIGINT and SIGTERM while it runs a script, so
# kill it, then reset the bridge so its own firmware runs again (with
# --halt: halt the core instead, so the firmware still does not run).
on_interrupt() {
    trap - INT TERM
    end_bar
    if [ -s "$work/openocd.pid" ]; then
        kill -KILL "$(cat "$work/openocd.pid")" 2>/dev/null || true
        sleep 1
    fi
    if [ "$end" = halt ]; then
        echo "Interrupted. Nothing was written to the bridge's flash; halting its core (--halt)..." >&2
        if timeout 20 openocd -f "$iface" -f target/stm32f4x.cfg -c "init; halt; shutdown" >>"$log" 2>&1; then
            echo "The core is halted: the firmware does not run until a reset or power cycle." >&2
        else
            echo "Could not halt it: the firmware may be running." >&2
        fi
        exit 130
    fi
    echo "Interrupted. Nothing was written to the bridge's flash; resetting it..." >&2
    if timeout 20 openocd -f "$iface" -f target/stm32f4x.cfg -c "init; reset run; shutdown" >>"$log" 2>&1; then
        echo "The bridge runs its own firmware again." >&2
    else
        echo "Could not reset it: unplug the bridge's USB power and plug it in again." >&2
    fi
    exit 130
}
trap on_interrupt INT TERM
echo "Backing up the bridge into $out" >&2
t0=$(date +%s)
attempt 1 idle
attempt 2 "$end"

# --- compare ---------------------------------------------------------------

step=compare
bad=()
for f in "${files[@]}"; do
    if ! cmp -s "$out/run1/$f" "$out/run2/$f"; then
        # Offsets only, never contents.
        cnt=$(cmp -l "$out/run1/$f" "$out/run2/$f" 2>/dev/null | wc -l)
        offs=$(cmp -l "$out/run1/$f" "$out/run2/$f" 2>/dev/null | head -n 8 \
               | awk '{ printf "%s0x%06x", (NR > 1 ? " " : ""), $1 - 1 }')
        bad+=("$f: $cnt bytes differ, first at $offs")
    fi
done
if [ ${#bad[@]} -gt 0 ]; then
    die "read mismatch: run 1 and run 2 differ. Both runs are kept in $out/run1 and $out/run2." \
        "${bad[@]}" \
        "Usually a loose SWD contact: re-seat the TC2050 and run again into a new folder."
fi
for f in "${files[@]}"; do mv "$out/run1/$f" "$out/$f"; done
rm -rf "$out/run1" "$out/run2"
(cd "$out" && sha256sum "${files[@]}" >SHA256SUMS)
t1=$(date +%s)

cat >&2 <<EOF

Backup complete in $((t1 - t0)) s: both runs identical.
  MCU $devid, external flash JEDEC ID $jedec
  $out/internal.bin       internal flash, 512 KiB
  $out/external.bin       external flash, 2 MiB
  $out/option-bytes.bin   option bytes, 16 B
  $out/otp.bin            OTP area, 528 B
  $out/uid.bin            unique ID, 12 B
  $out/SHA256SUMS, $out/backup.log
$(if [ "$end" = halt ]; then
    echo "The core is halted (--halt): the firmware does not run until a reset or power cycle."
else
    echo "The bridge was reset and runs its own firmware again."
fi)
This backup holds the bridge's network key and identity: keep it private
and outside any git repository.
EOF
if [ "$tmp_out" = 1 ]; then
    cat >&2 <<EOF
NOTE: $out is a temporary folder. Move it somewhere durable, e.g.
  mkdir -p ~/ib01-backups && mv $out ~/ib01-backups/stock-$(date +%F)
EOF
fi
