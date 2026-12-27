#!/usr/bin/env bash
# Compare the Enhanced ACK's interrupt path of two application images
# (stage S4, docs/radio-runtime.md "The 1 % build's Enhanced ACK and beacon
# timing"): exti1_isr (the GDO2 interrupt, with cc110l_ack_fire_from_isr()
# inlined), exti0_isr and everything they call. The function set is derived
# from each image's call graph (objdump branch and call targets, followed
# transitively from the two roots, not through log_printf and fw_panic), the union of both images; a function
# reached in only one image is reported as a difference. Three views per
# function, each
# compared between the two images:
#   instructions: addresses, branch targets and literal pool words masked,
#     so only a change of the instructions themselves shows;
#   calls: every branch and call target by symbol name (offsets inside the
#     function kept), so a call that now goes to another function shows;
#   literals: every literal pool word, resolved to symbol+offset when it
#     points into a symbol of that image (a RAM variable, a function,
#     a constant table); into flash without a symbol (a string literal,
#     e.g. a fault message) to the string or the 16 bytes found there;
#     else its raw value (a peripheral register, a constant). So a load
#     from another variable, register or text shows.
# Exit 0 if all are the same.
# Usage: tools/ack-path-diff.sh <base.elf> <new.elf>
set -euo pipefail
# Without them the literals are compared less closely, or not at all.
for tool in arm-none-eabi-objdump gawk xxd; do
    command -v "$tool" >/dev/null || { echo "ack-path-diff: $tool is missing" >&2; exit 2; }
done
base="$1"
new="$2"
roots=(exti1_isr exti0_isr)
# Listed and compared, but not followed: the logger and the fault handler lead
# into printf, malloc and sbrk, which are not the ACK path and whose literals
# (the heap end) move with every unrelated RAM change.
leaves=(log_printf fw_panic)
dis() {
    arm-none-eabi-objdump -d --no-show-raw-insn --disassemble="$1" "$2" | grep -P '^\s+[0-9a-f]+:'
}
insns() {
    sed -E 's/^\s+[0-9a-f]+:\s+//; s/\s*@.*$//; s/\b[0-9a-f]{7,8}\b/<A>/g; s/<[^>]*>/<S>/g; s/\.word\s+0x[0-9a-f]+/.word <W>/'
}
calls() {
    # Branch and call instructions with a symbolic target: mnemonic and
    # target name (objdump's <sym+off>), the address dropped.
    sed -E 's/^\s+[0-9a-f]+:\s+//; s/\s*@.*$//' |
        grep -P '^(b|bl|blx|b\.[nw]|b[a-z]{2}(\.[nw])?|cbn?z)\s.*<[^>]+>' |
        sed -E 's/^(\S+)\s.*<([^>]+)>.*$/\1 \2/' || true
}
# Functions reachable from the roots in one image, one per line, sorted.
reach() { # image
    local -A seen=()
    local -a todo=("${roots[@]}")
    local f t
    while ((${#todo[@]})); do
        f="${todo[-1]}"
        unset 'todo[-1]'
        [[ -n ${seen[$f]:-} ]] && continue
        seen[$f]=1
        [[ " ${leaves[*]} " == *" $f "* ]] && continue
        while read -r t; do
            [[ -n $t && -z ${seen[$t]:-} ]] && todo+=("$t")
        done < <(dis "$f" "$1" 2>/dev/null | sed -E 's/\s*@.*$//' |
            grep -P '^\s+[0-9a-f]+:\s+(b|bl|blx|b\.[nw]|b[a-z]{2}(\.[nw])?|cbn?z)\s.*<[^>]+>' |
            sed -E 's/^.*<([^>+]+)(\+0x[0-9a-f]+)?>.*$/\1/' || true)
    done
    printf '%s\n' "${!seen[@]}" | sort
}
# Symbols with a size, sorted by address: "addr size name", decimal.
symtab() {
    arm-none-eabi-nm -S -n "$1" | awk 'NF == 4 { printf "%d %d %s\n", strtonum("0x" $1), strtonum("0x" $2), $4 }'
}
literals() {
    # $1: the symbol table file of the image, $2 the image.
    grep -oP '\.word\s+0x\K[0-9a-f]+' |
        awk -v tab="$1" '
            BEGIN { n = 0; while ((getline l < tab) > 0) { split(l, f, " "); a[n] = f[1]; s[n] = f[2]; m[n] = f[3]; n++ } }
            {
                v = strtonum("0x" $1); hit = ""
                for (i = 0; i < n; i++) {
                    if (a[i] > v) break
                    if (v < a[i] + s[i]) { hit = sprintf("%s+0x%x", m[i], v - a[i]) }
                }
                print (hit != "" ? hit : sprintf("?%08x", v))
            }' |
        while read -r w; do
            if [[ $w == \?08* ]]; then
                flash_at "$2" "${w#\?}"
            elif [[ $w == \?* ]]; then
                echo "0x${w#\?}"
            else
                echo "$w"
            fi
        done
}
# What a flash address without a symbol holds: the C string there, or its
# first 16 bytes. $1 the image, $2 the address (hex, no 0x).
flash_at() {
    local v=$((0x$2)) a hex str
    a=$((v & ~15)) # rows of 16 bytes from an aligned start: four full words each
    hex="$(arm-none-eabi-objdump -s --start-address="$(printf '0x%x' $a)" \
        --stop-address="$(printf '0x%x' $((a + 96)))" "$1" |
        awk '/^ [0-9a-f]+ / { for (i = 2; i <= 5; i++) { if ($i !~ /^[0-9a-f]{8}$/) break; printf "%s", $i } }')"
    hex="${hex:$((2 * (v - a)))}"
    str="$(xxd -r -p <<<"$hex" | tr '\0' '\n' | head -n 1)"
    if [[ -n $str && $str =~ ^[[:print:]]+$ ]]; then
        echo "str:\"$str\""
    else
        echo "flash:${hex:0:32}"
    fi
}
tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT
symtab "$base" >"$tmp/base.sym"
symtab "$new" >"$tmp/new.sym"
fail=0
check() { # function, view, base text, new text
    if [[ $3 == "$4" ]]; then
        echo "$1 $2: $(grep -c . <<<"$3" || true), the same"
    else
        echo "$1 $2: DIFFERS"
        diff <(echo "$3") <(echo "$4") | head -20 || true
        fail=1
    fi
}
reach "$base" >"$tmp/base.fns"
reach "$new" >"$tmp/new.fns"
for f in $(comm -23 "$tmp/base.fns" "$tmp/new.fns"); do
    echo "$f: on the ACK path of the base image only"
    fail=1
done
for f in $(comm -13 "$tmp/base.fns" "$tmp/new.fns"); do
    echo "$f: on the ACK path of the new image only"
    fail=1
done
echo "functions on the ACK path: $(sort -u "$tmp/base.fns" "$tmp/new.fns" | wc -l)"
for f in $(sort -u "$tmp/base.fns" "$tmp/new.fns"); do
    b="$(dis "$f" "$base" || true)"
    n="$(dis "$f" "$new" || true)"
    if [[ -z $b || -z $n ]]; then
        echo "$f: not found in both images (inlining changed?)"
        fail=1
        continue
    fi
    check "$f" instructions "$(insns <<<"$b")" "$(insns <<<"$n")"
    check "$f" calls "$(calls <<<"$b")" "$(calls <<<"$n")"
    check "$f" literals "$(literals "$tmp/base.sym" "$base" <<<"$b")" \
        "$(literals "$tmp/new.sym" "$new" <<<"$n")"
done
exit $fail
