#!/usr/bin/env bash
# Restore an IB01 from a tools/backup.sh folder over SWD (install guide,
# step 10): writes internal.bin (512 KiB) and external.bin (2 MiB) back, so
# that the bridge holds exactly the backed-up state, then proves it with a
# fresh backup compared byte for byte.
#
# Usage: tools/restore.sh [options] BACKUP_DIR
#   BACKUP_DIR      a folder written by tools/backup.sh: internal.bin,
#                   external.bin, option-bytes.bin, uid.bin, SHA256SUMS
#                   (and otp.bin, checked and compared if present)
#   --save DIR      first back up the bridge as it is into DIR
#                   (tools/backup.sh -o DIR --halt)
#   --check         dry run: report what would be written, write nothing
#   --yes           do not ask before writing
#   --halt          leave the core halted at the end (no reset run)
#   --other-bridge  allow a backup made from another bridge (unique ID)
#   --allow-counter-rewind
#                   allow a backup whose frame counter log is behind the
#                   bridge's (see below)
#
# Before touching the bridge: SHA256SUMS must match, the sizes must be
# 512 KiB and 2 MiB. Then, over SWD: the bridge's unique ID must equal the
# backup's uid.bin (the backup holds that bridge's identity and network
# key; --other-bridge skips this) and its option bytes the backup's
# option-bytes.bin, checked again before and after every phase. Option
# bytes and OTP are never written. If the backup holds a frame counter log
# of our firmware (0x104000-0x105FFF not blank) and the bridge's log is
# ahead of it, the restore is refused (--allow-counter-rewind overrides):
# restoring it would rewind the frame counter under the same network key
# (docs/design.md, "Counter log"). Phases, each its own OpenOCD session
# (tools/swd-read/restore.tcl): check (read-only), then after a [y/N]
# question erase0 (internal sector 0, whenever anything differs: from then
# on nothing runs on a reset or power cycle), ext (external flash, sector by
# sector, through our SRAM stub tools/swd-read/stub.c built with
# -DSTUB_FULL_WRITE), int (internal sectors 1-7, then 0, vector table
# last) and final (CRC of both flashes against the backup). Then
# tools/backup.sh --halt reads everything twice more and the result is
# compared with the backup byte for byte; then `reset run` (not with
# --halt). Every phase is resumable: if the restore stops (Ctrl-C finishes
# the current 4 KB sector first) or fails, run the same command again,
# without --save, and it continues.
#
# Needs openocd, arm-none-eabi-gcc and python3 (install guide, step 0), one
# ST-Link and no other OpenOCD running. Power the bridge over USB, ST-Link
# 3V3 open. Log: BACKUP_DIR/restore-<time>.log (no flash contents, CRCs
# or serials). Env: OPENOCD_INTERFACE (default interface/stlink.cfg),
# RESTORE_SWD_KHZ (default 480; docs/hardware.md, "Handling").
set -euo pipefail
umask 077

repo=$(cd "$(dirname "$0")/.." && pwd)
issues=https://github.com/aavdiere/tado-bridge-firmware/issues
iface=${OPENOCD_INTERFACE:-interface/stlink.cfg}
speed=${RESTORE_SWD_KHZ:-480}
data=(internal.bin external.bin option-bytes.bin uid.bin)

usage() { sed -n '7,19s/^# \{0,1\}//p' "$0"; }

bdir='' save='' check=0 yes=0 halt=0 other=0 rewind=0
while [ $# -gt 0 ]; do
    case $1 in
        --save)         [ $# -ge 2 ] || { usage >&2; exit 2; }; save=$2; shift 2 ;;
        --save=*)       save=${1#--save=}; shift ;;
        --check)        check=1; shift ;;
        --yes|-y)       yes=1; shift ;;
        --halt)         halt=1; shift ;;
        --other-bridge) other=1; shift ;;
        --allow-counter-rewind) rewind=1; shift ;;
        -h|--help)      usage; exit 0 ;;
        -*)             usage >&2; exit 2 ;;
        *)              [ -z "$bdir" ] || { usage >&2; exit 2; }; bdir=$1; shift ;;
    esac
done
[ -n "$bdir" ] || { usage >&2; exit 2; }

# --- state and failure report ----------------------------------------------

step=prepare    # "prepare" until the bridge is first touched: no report
log=
work=
jedec=
wrote=0         # a phase that writes has started
complete=0      # the final phase passed: both flashes hold the backup
s0=unknown      # internal sector 0: equal, blank or differs (check, erase0, int)
proof=          # the read-back folder of the proof (holds the key)
mon_pid=        # the background monitor of the running OpenOCD session
interrupted=0   # Ctrl-C outside a session
bar_open=0
# Set by each phase's $work/result (monitor() writes it, run_phase sources it).
ok=0 stopped=0 c_int=0 c_ierase='' c_ext=0 c_xslots=0 c_xrec=0 c_s0='' c_ctr=''

say() { printf '%s\n' "$*" >&2; }
end_bar() { if [ "$bar_open" = 1 ]; then echo >&2; bar_open=0; fi; }
first_line() { "$@" 2>&1 | head -n 1 || true; }

# What the bridge holds now, for the end of any run that did not finish.
state_msg() {
    if [ "$wrote" = 0 ]; then
        echo "Nothing was written to the bridge."
        return
    fi
    if [ "$complete" = 1 ]; then
        echo "Both flashes hold the backup (the final CRC check passed)."
        return
    fi
    echo "The restore is not complete; the core is halted."
    if [ "$s0" = blank ]; then
        echo "Internal sector 0 is erased, so the bridge does not start until the restore"
        echo "is complete (a power cycle is harmless)."
    else
        echo "Keep the bridge powered: its firmware would start on a reset or power cycle."
    fi
    echo "To finish it, run the same command again, without --save:"
    echo "  tools/restore.sh $bdir"
    echo "It checks every sector again and writes only what still differs."
}

reset_run() {
    echo "=== reset run $(date -Is)" >>"$log"
    timeout 30 openocd -f "$iface" -f target/stm32f4x.cfg \
        -c "adapter speed $speed" -c "init; reset run; shutdown" >>"$log" 2>&1
}

# The bridge's own firmware again, if nothing was written and --halt was
# not given (a run that wrote leaves it halted until the restore is done).
leave_bridge() {
    # Nothing to undo before the first session: the steps up to "prepare
    # files" do not touch the bridge.
    case $step in prepare | prerequisites | "build stub" | "prepare files") return ;; esac
    if [ "$wrote" = 1 ] && [ "$complete" = 0 ]; then return; fi
    if [ "$halt" = 1 ]; then
        echo "The core is left halted (--halt)."
        return
    fi
    if reset_run; then
        echo "The bridge was reset and runs its own firmware again."
        if [ -n "$save" ]; then
            echo "Note: $save was taken with the core halted; now that the firmware runs"
            echo "again, its counter log moves past that backup. Make a new backup before"
            echo "restoring one (docs/design.md, \"Counter log\")."
        fi
    else
        echo "Could not reset it: unplug the bridge's USB power and plug it in again."
    fi
}

# die <cause> [detail...]
die() {
    end_bar
    local cause=$1 d
    shift
    {
        echo
        echo "ERROR: restore failed at step '$step'."
        echo "  $cause"
        for d in "$@"; do echo "  $d"; done
        [ "$step" = prepare ] && exit 1   # a usage or input error: no report
        echo
        state_msg
        leave_bridge
        [ -n "$log" ] && [ -f "$log" ] && echo "Full log: $log"
        echo
        echo "If this does not help, open an issue at $issues/new"
        echo "and paste the report below. It holds no backup data, keys or serials."
        echo
        report "$cause" "$@" | sed -e "s|$HOME|~|g"
    } >&2
    exit 1
}

report() {
    local cause=$1 d
    shift
    echo '```'
    echo "tools/restore.sh failed"
    echo "step:      $step"
    echo "cause:     $cause"
    for d in "$@"; do echo "detail:    $d"; done
    echo "state:     wrote $wrote, complete $complete, sector 0 $s0"
    echo "revision:  $(git -C "$repo" describe --always --dirty 2>/dev/null || echo unknown)"
    echo "os:        $(uname -srm) ($( (. /etc/os-release 2>/dev/null && echo "${PRETTY_NAME:-}") || true))"
    echo "openocd:   $(first_line openocd --version)"
    echo "gcc:       $(first_line arm-none-eabi-gcc --version)"
    echo "interface: $iface, SWD $speed kHz"
    echo "jedec:     ${jedec:-not read}"
    if [ -n "$log" ] && [ -f "$log" ]; then
        echo "log, last 20 lines:"
        tail -n 20 "$log" | grep -iv 'serial' || true
    fi
    echo '```'
}

on_exit() {
    local rc=$?
    [ -n "$work" ] && rm -rf "$work"
    [ -n "$proof" ] && rm -rf "$proof"
    exit "$rc"
}

# Ctrl-C. In a session: the first one asks restore.tcl to stop after the
# current sector (a stop file), the second kills OpenOCD. OpenOCD runs in
# its own session (setsid) and the monitor in the background, so the
# terminal's SIGINT reaches only this script and foreground children
# (tools/backup.sh handles its own).
on_interrupt() {
    if [ -n "$mon_pid" ]; then
        end_bar
        if [ ! -e "$work/stop" ]; then
            : >"$work/stop"
            say "Ctrl-C: stopping after the current sector (Ctrl-C again kills OpenOCD at once)."
        elif [ -s "$work/openocd.pid" ]; then
            kill -KILL "$(cat "$work/openocd.pid")" 2>/dev/null || true
            : >"$work/killed"
            say "Ctrl-C: OpenOCD killed."
        fi
        return
    fi
    interrupted=1
}

# --- input -------------------------------------------------------------------

[ -d "$bdir" ] || die "$bdir is not a folder."
bdir=$(realpath -- "$bdir")
for f in "${data[@]}" SHA256SUMS; do
    [ -f "$bdir/$f" ] || die "$bdir has no $f: not a backup written by tools/backup.sh."
done
# The OTP area: never written, but compared by the proof if the backup has it.
[ -f "$bdir/otp.bin" ] && data+=(otp.bin)
if [ -n "$save" ]; then
    [ "$check" = 0 ] || die "--save is for a restore, not for --check."
    save=$(realpath -m -- "$save")
    [ "$save" != "$bdir" ] || die "--save must be another folder than the backup to restore."
    if [ -e "$save/SHA256SUMS" ] || [ -e "$save/internal.bin" ]; then
        die "$save already holds a backup." \
            "To resume an interrupted restore, run the same command without --save."
    fi
    d=$save
    while :; do
        [ -e "$d/.git" ] && die "$save is inside the git repository $d." \
            "A backup holds the bridge's network key: keep it outside any git repository."
        [ "$d" = / ] && break
        d=$(dirname "$d")
    done
fi
[[ $speed =~ ^[0-9]+$ ]] || die "RESTORE_SWD_KHZ must be a number (kHz)"

# Private copies, checked against SHA256SUMS: what is written is what was
# checked.
work=$(mktemp -d "${TMPDIR:-/tmp}/ib01-restore.XXXXXX") || die "mktemp -d failed"
trap on_exit EXIT
grep -E '^[0-9a-f]{64} [ *](internal|external|option-bytes|uid|otp)\.bin$' "$bdir/SHA256SUMS" \
    | sed -E 's/^([0-9a-f]{64}) [ *]/\1  /' >"$work/SHA256SUMS" || true
for f in "${data[@]}"; do
    [ "$(grep -c "  $f\$" "$work/SHA256SUMS")" = 1 ] \
        || die "$bdir/SHA256SUMS does not list $f once."
    cp -- "$bdir/$f" "$work/$f"
done
(cd "$work" && sha256sum --quiet --strict -c SHA256SUMS) >/dev/null 2>&1 \
    || die "$bdir does not match its SHA256SUMS: the backup is damaged or was changed."
for fs in internal.bin:524288 external.bin:2097152 option-bytes.bin:16 uid.bin:12 otp.bin:528; do
    f=${fs%%:*}
    [ -f "$work/$f" ] || continue
    [ "$(stat -c %s "$work/$f")" = "${fs#*:}" ] || die "$f is $(stat -c %s "$work/$f") bytes, expected ${fs#*:}."
done
# Words as the MCU reads them (little-endian), for restore.tcl.
hexwords() { od -An -v -tx4 --endian=little "$1" | tr -s ' \n' '  ' | sed -E 's/^ //; s/ $//; s/([0-9a-f]{8})/0x\1/g'; }
ob=$(hexwords "$work/option-bytes.bin")
uid=
[ "$other" = 1 ] || uid=$(hexwords "$work/uid.bin")

if [ -w "$bdir" ]; then
    log=$bdir/restore-$(date +%Y%m%dT%H%M%S).log
else
    log=$work/restore.log
fi
: >"$log"
echo "=== tools/restore.sh $(date -Is) $bdir${save:+ --save $save}$([ "$check" = 1 ] && echo ' --check')" >>"$log"

# --- prerequisites and stub ----------------------------------------------------

step=prerequisites
for t in openocd arm-none-eabi-gcc arm-none-eabi-nm arm-none-eabi-objcopy python3 sha256sum \
        split dd od cmp setsid timeout pgrep realpath stat find; do
    command -v "$t" >/dev/null || die "$t not found." \
        "Install OpenOCD, the Arm GNU toolchain and python3 (install guide, step 0)."
done
if pgrep -x openocd >/dev/null; then
    die "another OpenOCD is running; it holds the ST-Link." "Stop it and run again."
fi
# Exactly one ST-Link (USB vendor 0483; V1, V2, V2-1, V3 product IDs), so
# OpenOCD cannot pick another board's.
if [ -d /sys/bus/usb/devices ]; then
    n=0
    for d in /sys/bus/usb/devices/*; do
        [ -r "$d/idVendor" ] && [ -r "$d/idProduct" ] || continue
        [ "$(cat "$d/idVendor")" = 0483 ] || continue
        case $(cat "$d/idProduct") in
            3744|3748|374b|374d|374e|374f|3752|3753|3754|3757) n=$((n + 1)) ;;
        esac
    done
    [ "$n" -ge 1 ] || die "no ST-Link found on USB." "Plug in the ST-Link (step 1)."
    [ "$n" -eq 1 ] || die "$n ST-Links are plugged in." "Unplug all but the one wired to the bridge."
fi

step="build stub"
elf=$work/stub.elf
if ! arm-none-eabi-gcc -mcpu=cortex-m4 -mthumb -Os -ffreestanding -nostdlib -nostartfiles \
        -Wall -Wextra -Werror -DSTUB_FULL_WRITE \
        -T "$repo/tools/swd-read/stub.ld" -o "$elf" "$repo/tools/swd-read/stub.c" >>"$log" 2>&1; then
    die "the SRAM stub did not build (arm-none-eabi-gcc)." "Compiler output is in $log."
fi
sym() { arm-none-eabi-nm "$elf" | awk -v s="$1" '$3 == s { print "0x" $1 }'; }
for s in stub_entry mbox buf sector_put flash_crc _end; do
    [ -n "$(sym $s)" ] || die "stub symbol $s missing"
done
[ -z "$(sym sector_write)" ] || die "the stub is the record writer, not the full-chip writer"
# The mailbox is 12 words (restore.tcl reads them) and ends the loaded
# image; the code before it is checked by CRC while the stub runs.
[ "$(arm-none-eabi-nm -S "$elf" | awk '$4 == "mbox" { print $2 }')" = 00000030 ] \
    || die "the stub's mailbox is not 12 words"
(( $(sym _end) <= 0x20018000 )) || die "the stub reaches into OpenOCD's work area"
arm-none-eabi-objcopy -O binary "$elf" "$work/image.bin"
(( $(stat -c %s "$work/image.bin") == $(sym mbox) - 0x20000000 + 0x30 )) \
    || die "the stub's mailbox is not at the end of its image"
head -c $(( $(sym mbox) - 0x20000000 )) "$work/image.bin" >"$work/code.bin"

step="prepare files"
"$repo/tools/swd-read/restore-prep.sh" "$work" >>"$log" 2>&1 \
    || die "could not prepare the work files." "See $log."
# The backup's counter log: "" if blank (stock: nothing to compare), else
# its highest valid entry; never printed.
ctr=$(cat "$work/ctr.txt")
[ "$ctr" != blank ] || ctr=

# --- one phase -------------------------------------------------------------------

bar() { # region done total
    local w=30 n=$(( $2 * 30 / $3 )) pct=$(( $2 * 100 / $3 )) fill label
    case $1 in
        int-check) label="check internal" ;;
        ext-check) label="check external" ;;
        ext)       label="external flash" ;;
        int)       label="internal flash" ;;
        final)     label="final check" ;;
        *)         label=$1 ;;
    esac
    if [ -t 2 ]; then
        fill=$(printf '%*s' "$n" '' | tr ' ' '#')
        printf '\r  %-15s [%-*s] %3d%%  %d / %d ' "$label" "$w" "$fill" "$pct" "$2" "$3" >&2
        bar_open=1
    elif [ "$2" -eq "$3" ]; then
        printf '  %-15s done\n' "$label" >&2
    fi
}

# In the background (SIGINT ignored there): run OpenOCD for one phase,
# show its progress, and write the result to $work/result as shell
# assignments.
monitor() { # phase
    local ph=$1 slog=$work/session.log seen=0 total line pid rc cur=''
    local r_fail='' r_text='' r_done=0 r_stop=0 r_int=0 r_ierase='' r_ext=0 r_xslots=0 r_xrec=0 r_s0='' r_jedec='' r_wrote='' r_ctr=''
    : >"$slog"
    setsid openocd -f "$iface" -f target/stm32f4x.cfg \
        -c "set R_PHASE $ph; set R_SPEED $speed; set R_DIR {$work}; set R_STOP {$work/stop}" \
        -c "set R_ELF {$elf}; set R_CODE {$work/code.bin}" \
        -c "set R_ENTRY $(sym stub_entry); set R_MBOX $(sym mbox); set R_BUF $(sym buf)" \
        -c "set R_OB {$ob}; set R_UID {$uid}; set R_CTR {$ctr}; set R_REWIND $rewind" \
        -f "$repo/tools/swd-read/restore.tcl" >"$slog" 2>&1 </dev/null &
    pid=$!
    echo "$pid" >"$work/openocd.pid"
    while :; do
        local alive=0
        kill -0 "$pid" 2>/dev/null && alive=1
        total=$(wc -l <"$slog")
        if [ "$total" -gt "$seen" ]; then
            while IFS= read -r line; do
                case $line in
                    "RESTORE PROGRESS "*)
                        read -r _ _ r d t <<<"$line"
                        [ "$r" = "$cur" ] || end_bar
                        cur=$r
                        bar "$r" "$d" "$t" ;;
                    "RESTORE RETRY "*) end_bar; say "  retry: ${line#RESTORE RETRY }" ;;
                esac
            done < <(sed -n "$((seen + 1)),${total}p" "$slog")
            seen=$total
        fi
        [ "$alive" = 1 ] || break
        sleep 0.3
    done
    rc=0
    wait "$pid" || rc=$?
    end_bar
    while IFS= read -r line; do
        case $line in
            "RESTORE FAIL "*)    read -r _ _ r_fail r_text <<<"$line" ;;
            "RESTORE DONE")      r_done=1 ;;
            "RESTORE STOPPED")   r_stop=1 ;;
            "RESTORE INT "*)     read -r _ _ n d _ e <<<"$line"
                                 r_int=$((r_int + d))
                                 [ "$e" = 1 ] && r_ierase="$r_ierase $n" ;;
            "RESTORE EXT "*)     read -r _ _ r_ext r_xslots r_xrec <<<"$line" ;;
            "RESTORE COUNTER "*) r_ctr=${line#RESTORE COUNTER } ;;
            "RESTORE S0 "*)      r_s0=${line#RESTORE S0 } ;;
            "RESTORE JEDEC "*)   r_jedec=${line#RESTORE JEDEC } ;;
            "RESTORE WROTE ext "*) r_wrote=${line#RESTORE WROTE ext } ;;
        esac
    done <"$slog"
    {
        printf 'failcode=%q failtext=%q ok=%q stopped=%q rc=%q\n' "$r_fail" "$r_text" "$r_done" "$r_stop" "$rc"
        printf 'c_int=%q c_ierase=%q c_ext=%q c_xslots=%q c_xrec=%q c_s0=%q c_ctr=%q r_jedec=%q r_wrote=%q\n' \
            "$r_int" "${r_ierase# }" "$r_ext" "$r_xslots" "$r_xrec" "$r_s0" "$r_ctr" "$r_jedec" "$r_wrote"
    } >"$work/result"
    rm -f "$work/openocd.pid"
}

fail_cause() { # code text
    case $1 in
        connect|reset)
            if grep -qiE 'open failed|LIBUSB_ERROR_ACCESS|unable to open|no device found' "$log"; then
                echo "no ST-Link found, or no permission to open it."
            elif grep -qiE 'target voltage may be too low|voltage.*0\.0' "$log"; then
                echo "the ST-Link sees no target voltage: power the bridge over USB."
            else
                echo "OpenOCD could not connect to the bridge: check the TC2050 and the wiring (step 1). $2"
            fi ;;
        devid)        echo "$2. Is this an IB01 bridge?" ;;
        uid)          echo "$2. Use a backup of this bridge (or --other-bridge, for a spare, knowing it copies the other bridge's identity and key)." ;;
        optbytes)     echo "$2. This tool never writes option bytes: stop and check the bridge by hand." ;;
        jedec)        echo "$2. Check that this is an IB01; if it is, the flash or its bus may be faulty." ;;
        flash-busy)   echo "$2: the external flash stays busy. Unplug the bridge's USB, wait 10 s, plug it in and run again." ;;
        protected)    echo "$2: the external flash's block protection is on. This tool does not change it." ;;
        counter)      echo "$2. Restore a newer backup of this bridge (tools/restore.sh --save makes one at the right moment). --allow-counter-rewind overrides this: the bridge would then send frames with counters it has already used under this network key." ;;
        stub-timeout) echo "$2: the SRAM stub hung." ;;
        stub-crash)   echo "$2: the SRAM stub faulted." ;;
        transfer)     echo "$2: the SWD connection is unreliable. Re-seat the TC2050, keep the cable short." ;;
        write|flash)  echo "$2." ;;
        final)        echo "$2: the flash does not hold the backup after the restore." ;;
        args)         echo "$2 (a bug in tools/restore.sh)." ;;
        *)            echo "unexpected OpenOCD error: $2" ;;
    esac
}

# One phase, once more after a link failure (it resumes where it stopped).
run_phase() { # phase message
    local ph=$1 try
    for try in 1 2; do
        [ "$interrupted" = 0 ] || stop_here
        say "$2"
        step="phase $ph"
        echo "=== phase $ph $(date -Is) swd $speed kHz, try $try" >>"$log"
        rm -f "$work/result" "$work/stop" "$work/killed"
        monitor "$ph" &
        mon_pid=$!
        while kill -0 "$mon_pid" 2>/dev/null; do wait "$mon_pid" || true; done
        mon_pid=
        cat "$work/session.log" >>"$log"
        [ -f "$work/result" ] || die "the phase ended without a result."
        # shellcheck disable=SC1091
        . "$work/result"
        [ -n "$r_jedec" ] && jedec=$r_jedec
        [ "$ph" = erase0 ] && [ "$ok" = 1 ] && s0=blank
        # int writes sector 0 back last: from then on the bridge can start.
        [ "$ph" = int ] && [ "$ok" = 1 ] && s0=equal
        # A stop request: a phase that stopped ends the run here; one that
        # finished first ends it before the next phase.
        [ "$stopped" = 1 ] && stop_here
        if [ -e "$work/stop" ] && [ "$ok" = 1 ]; then
            rm -f "$work/stop"
            interrupted=1
        fi
        if [ -e "$work/killed" ] && [ "$ok" = 0 ]; then
            die "OpenOCD was killed by Ctrl-C in phase $ph."
        fi
        if [ -z "$failcode" ] && [ "$rc" = 0 ] && [ "$ok" = 1 ]; then
            return 0
        fi
        case $failcode in
            connect|reset|transfer|stub-timeout|stub-crash|"")
                if [ "$try" = 1 ] && [ "$interrupted" = 0 ] && [ ! -e "$work/stop" ]; then
                    say "  phase $ph failed (${failcode:-openocd exit $rc}${failtext:+: $failtext}); trying it once more"
                    continue
                fi ;;
        esac
        if [ -n "$failcode" ]; then
            die "$(fail_cause "$failcode" "$failtext")" "phase $ph, SWD clock $speed kHz"
        fi
        die "OpenOCD ended without a result (exit status $rc)." "phase $ph, SWD clock $speed kHz"
    done
}

stop_here() {
    trap - INT TERM HUP
    end_bar
    {
        echo
        echo "Stopped by Ctrl-C."
        state_msg
        leave_bridge
        echo "Log: $log"
    } >&2
    exit 130
}

# --- the restore -------------------------------------------------------------------

trap on_interrupt INT TERM HUP
t0=$(date +%s)
say "Restoring $bdir onto the bridge (log: $log)"

if [ -n "$save" ]; then
    step=save
    say "Saving the bridge as it is into $save first (tools/backup.sh --halt):"
    echo "=== save into $save $(date -Is)" >>"$log"
    if ! "$repo/tools/backup.sh" -o "$save" --halt; then
        [ "$interrupted" = 1 ] && { say "Stopped by Ctrl-C. Nothing was written to the bridge."; exit 130; }
        die "tools/backup.sh --halt into $save failed (its report is above)." \
            "Nothing was written to the bridge."
    fi
    [ "$interrupted" = 0 ] || stop_here
fi

run_phase check "Comparing the bridge with the backup (read-only):"
[ "$interrupted" = 0 ] || stop_here
s0=$c_s0
int_pieces=$c_int int_erase=$c_ierase ext_sectors=$c_ext
# What differs, by area, in counts only (no contents): a backup made with
# a plain tools/backup.sh is followed by a `reset run`, so the firmware has
# written its own records since and a dry run against it is rarely 0.
{
    echo
    echo "Compared with $bdir:"
    echo "  internal flash:          $int_pieces of 128 pieces of 4 KB differ" \
        "(sectors that need an erase: ${int_erase:-none})"
    echo "  external, update slots:  $c_xslots of 256 sectors of 4 KB differ (0x000000-0x0FFFFF)"
    echo "  external, records area:  $c_xrec of 256 sectors of 4 KB differ (0x100000-0x1FFFFF)"
    case $c_ctr in
        not-checked)    echo "  frame counter log:       blank in the backup, not compared" ;;
        bridge-blank)   echo "  frame counter log:       no valid entry on the bridge" ;;
        not-ahead)      echo "  frame counter log:       the bridge's is not ahead of the backup's" ;;
        rewind-allowed) echo "  frame counter log:       the bridge's is AHEAD of the backup's (allowed by --allow-counter-rewind)" ;;
    esac
    if [ "$s0" = blank ] && [ "$int_pieces" -gt 0 ]; then
        echo "  internal sector 0 is erased: an earlier restore did not finish; this one"
        echo "  completes it."
    fi
} >&2

if [ "$int_pieces" = 0 ] && [ "$ext_sectors" = 0 ]; then
    say "The bridge already holds this backup: nothing to write."
    leave_bridge >&2
    exit 0
fi
if [ "$check" = 1 ]; then
    say "Dry run (--check): nothing was written."
    leave_bridge >&2
    exit 0
fi
if [ "$yes" = 0 ]; then
    printf '\nWrite %s to the bridge? This replaces its firmware and its external\nflash (identity and network key included). [y/N] ' "$bdir" >&2
    answer=
    read -r answer || true
    case $answer in
        y|Y|yes|YES) ;;
        *) say "Nothing was written."; leave_bridge >&2; exit 1 ;;
    esac
fi
[ "$interrupted" = 0 ] || stop_here

wrote=1
# Sector 0 first whenever anything differs, so that no firmware runs
# against half-restored flash on a reset or power cycle; int writes it back.
erased0=0
if [ "$s0" != blank ]; then
    run_phase erase0 "Erasing internal sector 0 (the firmware cannot start from here on):"
    erased0=1
fi
[ "$interrupted" = 0 ] || stop_here
if [ "$ext_sectors" -gt 0 ]; then
    run_phase ext "Writing the external flash:"
    say "  external flash: ${r_wrote:-done}"
fi
[ "$interrupted" = 0 ] || stop_here
if [ "$int_pieces" -gt 0 ] || [ "$erased0" = 1 ] || [ "$s0" = blank ]; then
    run_phase int "Writing the internal flash (vector table last):"
fi
[ "$interrupted" = 0 ] || stop_here
run_phase final "Checking both flashes against the backup (CRC):"
complete=1
[ "$interrupted" = 0 ] || stop_here

# Independent proof: another read path (tools/backup.sh, read twice), byte
# for byte. The copy holds the backup's secrets: private, deleted after.
step=proof
proof=$(mktemp -d "${TMPDIR:-/tmp}/ib01-restore-proof.XXXXXX")
say "Reading everything back with tools/backup.sh --halt for a byte-for-byte check (about a minute):"
echo "=== proof into $proof $(date -Is)" >>"$log"
if ! "$repo/tools/backup.sh" -o "$proof" --halt >>"$log" 2>&1; then
    rm -rf "$proof"
    proof=
    die "the read-back with tools/backup.sh failed (its report is in the log)." \
        "The final CRC check passed; run tools/backup.sh and compare by hand."
fi
bad=()
cmpset=(internal.bin external.bin option-bytes.bin)
[ "$other" = 1 ] || cmpset+=(uid.bin)
[ -f "$work/otp.bin" ] && cmpset+=(otp.bin)
for f in "${cmpset[@]}"; do
    # Offsets only, never contents.
    cmp -s "$proof/$f" "$work/$f" || bad+=("$f ($( (cmp -l "$proof/$f" "$work/$f" 2>/dev/null || true) | wc -l) bytes)")
done
# The read-back holds the bridge's key: deleted in every case.
rm -rf "$proof"
proof=
if [ ${#bad[@]} -gt 0 ]; then
    die "the read-back differs from the backup in: ${bad[*]}." \
        "The final CRC check passed: run tools/backup.sh and compare by hand."
fi
echo "=== proof: ${cmpset[*]} equal" >>"$log"

t1=$(date +%s)
{
    echo
    echo "Restore complete in $((t1 - t0)) s: the bridge holds $bdir"
    echo "(final CRC check and a byte-for-byte read-back of both flashes)."
    if [ "$halt" = 1 ]; then
        echo "The core is left halted (--halt): the firmware starts on the next reset or power cycle."
    elif reset_run; then
        echo "The bridge was reset and runs the restored firmware."
    else
        echo "Could not reset it: unplug the bridge's USB power and plug it in again."
    fi
    echo "Log: $log"
} >&2
