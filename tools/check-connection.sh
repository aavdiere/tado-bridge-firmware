#!/usr/bin/env bash
# Check that the ST-Link reaches the IB01 (install guide, step 1).
# Reads the MCU ID over SWD and, if the running image has set up Ethernet,
# the ENC28J60's MAC address. Read-only apart from a brief halt; see
# tools/check-connection.tcl. Power the board over USB, ST-Link 3V3 open.
#
# Usage: tools/check-connection.sh
set -euo pipefail
cd "$(dirname "$0")/.."
if [ $# -ne 0 ]; then
    sed -n '2,7s/^# \{0,1\}//p' "$0" >&2; exit 2
fi
log=$(mktemp)
trap 'rm -f "$log"' EXIT
if ! openocd -f interface/stlink.cfg -f target/stm32f4x.cfg -c init \
        -f tools/check-connection.tcl -c shutdown >"$log" 2>&1; then
    if ! grep -q '^CHECK: ' "$log"; then
        echo "FAIL swd: OpenOCD could not connect. Last lines:" >&2
        tail -n 5 "$log" >&2
        echo "Check: ST-Link on USB, TC2050 seated from the Ethernet side, SWDIO/SWCLK/GND wiring, board powered over USB." >&2
        exit 1
    fi
fi
sed -n 's/^CHECK: //p' "$log"
! grep -q '^CHECK: FAIL' "$log"
