# Shared SWD part of tools/identity/provision.sh and tools/server/provision.sh,
# sourced by both (bash, after `set -euo pipefail`). Reads and writes the
# record sectors of the external flash through our own SRAM stub
# (tools/swd-read/stub.c, built here with -DSTUB_SECTOR_WRITE) and
# tools/swd-read/record.tcl. Nothing from outside this repository.
#
# The caller sets REPO and PROG (its name for messages) before sourcing,
# then calls, in this order:
#   swd_prepare <workdir>        prerequisites, stub build, log file
#   swd_session <message> read  <record> <dir>
#   swd_session <message> write <record> <dir> <addr> <file>
# and uses die / say. <record> is identity or server; record.tcl fixes the
# two sectors of each and refuses any other address.
#
# The bridge is never left stopped: every OpenOCD session ends with
# `reset run` (SYSRESETREQ; no NRST on this board), on success and on
# failure; if a session dies without it, swd_reset_run does it. Between
# sessions (at the [y/N] question) the bridge runs its own firmware, which
# never writes these sectors (src/flash_layout.h). Ctrl-C during a read
# stops OpenOCD and resets the bridge; during a write it lets the write
# finish first (a few seconds), so no sector is left half written by us.
#
# OpenOCD's output goes to <workdir>/openocd.log; the terminal gets one line
# per step. Env: OPENOCD_INTERFACE (default interface/stlink.cfg),
# PROVISION_SWD_KHZ (default 4000; 1800 is the fallback, as tools/backup.sh).

swd_iface=${OPENOCD_INTERFACE:-interface/stlink.cfg}
swd_speed=${PROVISION_SWD_KHZ:-4000}
swd_issues=https://github.com/aavdiere/tado-bridge-firmware/issues
swd_log=
swd_tmp=
swd_elf=
swd_step=prepare  # "prepare" until the first session: no bridge touched
swd_pid=          # the running OpenOCD
swd_mode=         # read or write, of the running session
swd_stop=0        # Ctrl-C during a write: stop after it
swd_killed=0      # Ctrl-C during a read: OpenOCD was killed
swd_write_state=none  # none, failed (the write step started and failed), done
swd_write_addr=
swd_jedec=
swd_running=1     # the bridge runs its own firmware (as far as we know)
swd_touched=0     # a session has connected to the bridge
swd_inline=0      # a "...  " progress line is open on the terminal
swd_report=0      # die adds the report for an issue (an SWD failure)

say() { printf '%s\n' "$*" >&2; }

swd_first_line() { "$@" 2>&1 | head -n 1 || true; }

# die <cause> [detail...]: what went wrong, the bridge's state, the log, and
# after an SWD failure a report to paste into an issue (no record contents,
# keys or serials: record.tcl prints none).
die() {
    local cause=$1 d
    shift
    {
        [[ ${swd_inline:-0} == 1 ]] && echo
        swd_inline=0
        echo "$PROG: ERROR: $cause"
        for d in "$@"; do echo "  $d"; done
        if [[ $swd_step != prepare && $swd_touched == 0 ]]; then
            echo "Nothing was written; the bridge was not touched."
        fi
        if [[ $swd_step != prepare && $swd_touched == 1 ]]; then
            case $swd_write_state in
                none)   echo "Nothing was written to the bridge." ;;
                failed) echo "The write of sector $swd_write_addr did not complete. The firmware ignores a"
                        echo "partial record (its CRC fails); the other sector is unchanged. Run this again." ;;
            esac
            if [[ $swd_running == 1 ]]; then
                echo "The bridge was restarted and runs its own firmware."
            else
                echo "Could not restart the bridge: unplug its USB power and plug it in again."
            fi
        fi
        if [[ $swd_step != prepare ]]; then
            [[ -n $swd_log && -f $swd_log ]] && echo "OpenOCD log: $swd_log"
            if [[ ${swd_report:-0} == 1 ]]; then
                echo
                echo "If this does not help, open an issue at $swd_issues/new"
                echo "and paste the report below. It holds no record contents, keys or serials."
                swd_report_block "$cause" "$@" | sed -e "s|$HOME|~|g"
            fi
        fi
    } >&2
    exit 1
}

swd_report_block() {
    local cause=$1 d
    shift
    echo '```'
    echo "${0#"$REPO"/} failed"
    echo "step:      $swd_step"
    echo "cause:     $cause"
    for d in "$@"; do echo "detail:    $d"; done
    echo "revision:  $(git -C "$REPO" describe --always --dirty 2>/dev/null || echo unknown)"
    echo "os:        $(uname -srm)"
    echo "openocd:   $(swd_first_line openocd --version)"
    echo "gcc:       $(swd_first_line arm-none-eabi-gcc --version)"
    echo "interface: $swd_iface, SWD $swd_speed kHz"
    echo "jedec:     ${swd_jedec:-not read}"
    if [[ -n $swd_log && -f $swd_log ]]; then
        echo "openocd log, last 20 lines:"
        tail -n 20 "$swd_log" | grep -iv 'serial' || true
    fi
    echo '```'
}

# --- prerequisites and stub -----------------------------------------------

swd_prepare() {
    local work=$1 t
    [[ $swd_speed =~ ^[0-9]+$ ]] || die "PROVISION_SWD_KHZ must be a number (kHz)"
    for t in openocd arm-none-eabi-gcc arm-none-eabi-nm pgrep timeout; do
        command -v "$t" >/dev/null || die "$t not found" \
            "Install OpenOCD and the Arm GNU toolchain (install guide, step 0)."
    done
    if pgrep -x openocd >/dev/null; then
        die "another OpenOCD is running; it holds the ST-Link" "Stop it and run this again."
    fi
    swd_log=$work/openocd.log
    echo "=== $PROG $(date -Is)" >>"$swd_log"
    swd_tmp=$(mktemp -d)
    trap swd_on_exit EXIT
    trap swd_on_interrupt INT TERM HUP
    swd_elf=$swd_tmp/stub.elf
    if ! arm-none-eabi-gcc -mcpu=cortex-m4 -mthumb -Os -ffreestanding -nostdlib -nostartfiles \
            -Wall -Wextra -Werror -DSTUB_SECTOR_WRITE -I "$REPO/src" \
            -T "$REPO/tools/swd-read/stub.ld" -o "$swd_elf" "$REPO/tools/swd-read/stub.c" \
            >>"$swd_log" 2>&1; then
        die "the SRAM stub did not build (arm-none-eabi-gcc); compiler output in $swd_log"
    fi
    local s
    for s in stub_entry mbox buf sector_write _end; do
        [[ -n $(swd_sym "$s") ]] || die "stub symbol $s missing"
    done
    # The stub must end below OpenOCD's work area (record.tcl, stub.ld).
    (( $(swd_sym _end) <= 0x20018000 )) || die "the stub reaches into OpenOCD's work area"
}

swd_sym() { arm-none-eabi-nm "$swd_elf" | awk -v s="$1" '$3 == s { print "0x" $1 }'; }

swd_on_exit() {
    local rc=$?
    [[ -n $swd_tmp ]] && rm -rf "$swd_tmp"
    exit "$rc"
}

# Ctrl-C (or the terminal closing). At the question no session runs and
# the bridge runs its own firmware already.
swd_on_interrupt() {
    if [[ -n $swd_pid ]]; then
        if [[ $swd_mode == write ]]; then
            if [[ $swd_stop == 0 ]]; then
                swd_stop=1
                [[ ${swd_inline:-0} == 1 ]] && echo >&2
                swd_inline=0
                say "Interrupted: letting the write finish first (a few seconds)..."
            fi
            return
        fi
        swd_killed=1
        kill -KILL "$swd_pid" 2>/dev/null || true
        return
    fi
    trap - INT TERM HUP
    echo >&2
    if [[ $swd_write_state == done ]]; then
        say "$PROG: stopped. The bridge runs its own firmware."
    else
        say "$PROG: stopped; nothing was written. The bridge runs its own firmware."
    fi
    exit 130
}

# init; reset run; shutdown, for a session that ended without its own.
swd_reset_run() {
    echo "=== reset run $(date -Is)" >>"$swd_log"
    if timeout 20 openocd -f "$swd_iface" -f target/stm32f4x.cfg \
            -c "adapter speed 1800; init; reset run; shutdown" >>"$swd_log" 2>&1; then
        swd_running=1
    else
        swd_running=0
    fi
}

# --- one session -----------------------------------------------------------

swd_connect_cause() {
    if grep -qiE 'open failed|LIBUSB_ERROR_ACCESS|unable to open|no device found' "$swd_log"; then
        echo "no ST-Link found, or no permission to open it. Check that it is plugged in; on Linux install OpenOCD's udev rules (60-openocd.rules) and replug it."
    elif grep -qiE "can't find|couldn't find|no such file" "$swd_log"; then
        echo "OpenOCD could not find a config script ($swd_iface or target/stm32f4x.cfg)."
    elif grep -qiE 'target voltage may be too low|voltage.*0\.0' "$swd_log"; then
        echo "the ST-Link sees no target voltage: power the bridge over USB."
    elif grep -qiE 'init mode failed|Error connecting DP|unable to connect|Could not initialize the debug port|examination failed' "$swd_log"; then
        echo "the ST-Link works but the MCU does not answer: check that the TC2050 is seated (from the Ethernet connector side), the SWDIO/SWCLK/GND wiring, and that the bridge is powered over USB."
    else
        echo "OpenOCD could not connect to the bridge."
    fi
}

swd_fail_cause() { # code text
    case $1 in
        connect|reset) swd_connect_cause ;;
        devid)         echo "this is not the expected MCU: $2. Is this an IB01 bridge?" ;;
        jedec)         echo "$2. Check that this is an IB01; if it is, the flash or its bus may be faulty." ;;
        flash-busy)    echo "$2: the external flash stays busy. Unplug the bridge's USB, wait 10 s, plug it in and run this again." ;;
        protected)     echo "$2: the external flash's block protection is on. This tool does not change it." ;;
        erase|program|verify) echo "$2: the external flash did not take the write." ;;
        stub-timeout)  echo "$2: the SRAM stub hung. Power-cycle the bridge and run this again." ;;
        stub-crash)    echo "$2: the SRAM stub faulted." ;;
        transfer|spi-read) echo "$2: the SWD connection is unreliable. Re-seat the TC2050, keep the cable short, and run this again." ;;
        args)          echo "$2 (a bug in $PROG)." ;;
        *)             echo "$2." ;;
    esac
}

# swd_session <message> <mode> <record> <dir> [<addr> <file>]
swd_session() {
    local msg=$1 mode=$2 record=$3 dir=$4 addr=${5:-} file=${6:-}
    local slog=$swd_tmp/session.log line failcode failtext laststep connected running done wrote
    local -a ocd
    mkdir -p "$dir"
    rm -f "$dir/slot_a.bin" "$dir/slot_b.bin"
    printf '%s... ' "$msg" >&2
    swd_inline=1
    while :; do
        failcode= failtext= laststep= connected=0 running=0 done=0 wrote=0
        swd_step="$mode session"
        swd_killed=0
        : >"$slog"
        echo "=== $mode $record ${addr:+$addr }$(date -Is) swd $swd_speed kHz" >>"$swd_log"
        ocd=(openocd -f "$swd_iface" -f target/stm32f4x.cfg
             -c "set R_ELF {$swd_elf}; set R_SPEED $swd_speed"
             -c "set R_ENTRY $(swd_sym stub_entry); set R_MBOX $(swd_sym mbox); set R_BUF $(swd_sym buf)"
             -c "set R_MODE $mode; set R_RECORD $record; set R_DIR {$dir}")
        [[ $mode == write ]] && ocd+=(-c "set R_ADDR $addr; set R_FILE {$file}")
        ocd+=(-f "$REPO/tools/swd-read/record.tcl")
        # Its own session (setsid), so Ctrl-C reaches only this script,
        # which decides (swd_on_interrupt).
        swd_mode=$mode
        if command -v setsid >/dev/null; then
            setsid "${ocd[@]}" >"$slog" 2>&1 </dev/null &
        else
            "${ocd[@]}" >"$slog" 2>&1 </dev/null &
        fi
        swd_pid=$!
        while kill -0 "$swd_pid" 2>/dev/null; do
            wait "$swd_pid" 2>/dev/null || true
        done
        swd_pid=
        cat "$slog" >>"$swd_log"
        while IFS= read -r line; do
            case $line in
                "RECORD STEP "*)  laststep=${line#RECORD STEP } ; swd_step="$mode session: $laststep" ;;
                "RECORD CONNECTED") connected=1 ;;
                "RECORD JEDEC "*) swd_jedec=${line#RECORD JEDEC } ;;
                "RECORD WROTE "*) wrote=1 ;;
                "RECORD RUNNING") running=1 ;;
                "RECORD FAIL "*)  read -r _ _ failcode failtext <<<"$line" ;;
                "RECORD DONE")    done=1 ;;
            esac
        done <"$slog"
        if [[ $mode == write ]]; then
            swd_write_addr=$addr
            if [[ $wrote == 1 ]]; then
                swd_write_state=done
            elif [[ $laststep == write ]]; then
                swd_write_state=failed
            fi
        fi
        # Stopped by Ctrl-C after `init` may have begun: treat as connected.
        if [[ $swd_killed == 1 && -n $laststep && $laststep != check ]]; then
            connected=1
        fi
        [[ $connected == 1 ]] && swd_touched=1
        if [[ $connected == 1 && $running == 0 ]]; then
            swd_reset_run
        elif [[ $connected == 1 ]]; then
            swd_running=1
        fi
        if [[ $swd_killed == 1 ]]; then
            trap - INT TERM HUP
            swd_inline=0
            echo >&2
            die "stopped by Ctrl-C"
        fi
        if [[ $done == 1 && -z $failcode ]]; then
            break
        fi
        # Once more at 1800 kHz if the link failed before anything was
        # written in this session (as tools/backup.sh).
        case $failcode in
            connect|reset|transfer|spi-read|"")
                if [[ $swd_speed -gt 1800 && $laststep != write && $wrote == 0 && $swd_write_state != failed ]]; then
                    echo "=== failed at $swd_speed kHz (${failcode:-no result}), again at 1800 kHz" >>"$swd_log"
                    swd_speed=1800
                    continue
                fi ;;
        esac
        swd_report=1
        if [[ -n $failcode ]]; then
            die "$(swd_fail_cause "$failcode" "$failtext")" "SWD clock $swd_speed kHz"
        fi
        die "$(swd_connect_cause)" "OpenOCD ended without a result, SWD clock $swd_speed kHz"
    done
    echo "done" >&2
    swd_inline=0
    [[ -s $dir/slot_a.bin && -s $dir/slot_b.bin ]] || die "the session did not produce both sectors"
    if [[ $swd_stop == 1 ]]; then
        trap - INT TERM HUP
        say "$PROG: stopped after the write, as asked. Sector $addr was written and verified;"
        say "the bridge runs again. Run this again to check the record."
        exit 130
    fi
}
