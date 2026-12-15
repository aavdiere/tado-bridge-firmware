#!/usr/bin/env bash
# Compare the Enhanced ACK's interrupt path of two application images
# instruction by instruction (stage S4, docs/radio-runtime.md "The 1 %
# build's Enhanced ACK and beacon timing"): exti1_isr (the GDO2 interrupt,
# with cc110l_ack_fire_from_isr() inlined), exti0_isr and their callees.
# Addresses, branch targets and literal pool words are masked, so only a
# change of the instructions themselves shows. Exit 0 if all are the same.
# Usage: tools/ack-path-diff.sh <base.elf> <new.elf>
set -euo pipefail
base="$1"
new="$2"
fns=(exti1_isr exti0_isr cc110l_tx_expected more wait_so_low spi1_select_from_isr.constprop.0
    deselect_drained spi1_xfer state_blocks_flush cc110l_cal_ok txgate_check_channel)
norm() {
    arm-none-eabi-objdump -d --no-show-raw-insn --disassemble="$1" "$2" |
        grep -P '^\s+[0-9a-f]+:' |
        sed -E 's/^\s+[0-9a-f]+:\s+//; s/\s*@.*$//; s/\b[0-9a-f]{7,8}\b/<A>/g; s/<[^>]*>/<S>/g; s/\.word\s+0x[0-9a-f]+/.word <W>/'
}
fail=0
for f in "${fns[@]}"; do
    b="$(norm "$f" "$base")"
    n="$(norm "$f" "$new")"
    if [[ -z $b || -z $n ]]; then
        echo "$f: not found in both images (inlining changed?)"
        fail=1
    elif [[ $b == "$n" ]]; then
        echo "$f: $(wc -l <<<"$b") instructions, the same"
    else
        echo "$f: DIFFERS"
        diff <(echo "$b") <(echo "$n") | head -20
        fail=1
    fi
done
exit $fail
