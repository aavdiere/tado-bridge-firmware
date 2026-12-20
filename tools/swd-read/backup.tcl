# One backup run over SWD, started by tools/backup.sh (not meant to be run
# by hand). Reads into $B_DIR: option-bytes.bin, otp.bin, uid.bin,
# internal.bin (512 KiB main flash) and external.bin (2 MiB MX25R1635F,
# through the SRAM stub tools/swd-read/stub.c).
#
# Read-only: the only writes are to SRAM (the stub, its mailbox), the
# core's registers, and, done by the stub, RCC clock enables, the GPIO
# fields of PA4-PA7 and PB9, and SPI1. Option bytes are only read. PA13/PA14
# (SWD) and PB6/PB7 (HomeKit I2C) are never touched. No NRST on this board:
# resets are SYSRESETREQ (target/stm32f4x.cfg, cortex_m reset_config).
#
# Every chunk pulled over SWD is checked against a CRC computed on the chip
# (verify_image_checksum, which never prints memory contents) and pulled
# again if it differs: the bench link has dropped words in bulk reads
# (docs/hardware.md, "Handling").
#
# Output for backup.sh, one per line: "BACKUP STEP <name>", "BACKUP PROGRESS
# <region> <done> <total>", "BACKUP DEVID 0x431 REV 0x1000", "BACKUP JEDEC
# c2 28 15", "BACKUP RETRY ...", "BACKUP FAIL <code> <text>", "BACKUP DONE".
# Nothing printed here contains memory contents.
#
# Set by backup.sh: B_DIR B_ELF B_ENTRY B_IDLE B_MBOX B_BUF B_BUFSZ B_END
# B_FAIL B_SPEED
# (B_END reset: restart the bridge's own firmware at the end; idle: park
# the core in the stub so nothing runs before the next run; halt: leave the
# core halted in the stub, for backup.sh --halt; B_FAIL halt: after a
# failure halt the core instead of `reset run`, also for --halt).

set CHUNK      0x10000
set TRIES      3
set DONE_MAGIC 0xB4C4D09E
set STEP       start
set CONNECTED  0

proc say {s} { echo "BACKUP $s" }
proc phase {s} { global STEP; set STEP $s; say "STEP $s" }
proc fail {code text} { error [list BACKUPFAIL $code $text] }

proc slurp {f} {
    set h [open $f rb]; set d [read $h]; close $h
    return $d
}

# Pull $len bytes at $addr into the open channel $out, checked by CRC.
proc pull {out addr len} {
    global B_DIR TRIES
    set chunk "$B_DIR/.chunk"
    for {set t 1} {$t <= $TRIES} {incr t} {
        file delete $chunk
        if {[catch {dump_image $chunk $addr $len} e]} {
            say [format "RETRY dump at 0x%08x: %s" $addr $e]
            continue
        }
        if {![file exists $chunk] || [file size $chunk] != $len} {
            say [format "RETRY short dump at 0x%08x" $addr]
            continue
        }
        if {[catch {verify_image_checksum $chunk $addr bin} e]} {
            say [format "RETRY CRC at 0x%08x" $addr]
            continue
        }
        puts -nonewline $out [slurp $chunk]
        file delete $chunk
        return
    }
    file delete $chunk
    fail transfer [format "SWD reads at 0x%08x did not match the chip's CRC %d times" $addr $TRIES]
}

# A whole memory region of the MCU into a file, in chunks.
proc read_mcu {region addr len file} {
    global CHUNK
    set out [open $file wb]
    for {set off 0} {$off < $len} {incr off $CHUNK} {
        set n [expr {$len - $off < $CHUNK ? $len - $off : $CHUNK}]
        pull $out [expr {$addr + $off}] $n
        say [format "PROGRESS %s %d %d" $region [expr {$off + $n}] $len]
    }
    close $out
}

# One stub command; returns the mailbox: cmd addr len done status jedec sr.
proc stub_cmd {cmd addr len ms} {
    global B_MBOX B_ENTRY DONE_MAGIC
    mww [expr {$B_MBOX + 0}] $cmd
    mww [expr {$B_MBOX + 4}] $addr
    mww [expr {$B_MBOX + 8}] $len
    mww [expr {$B_MBOX + 12}] 0
    mww [expr {$B_MBOX + 16}] 0xff
    resume $B_ENTRY
    if {[catch {wait_halt $ms}]} {
        catch {halt}
        fail stub-timeout [format "stub did not finish command %d at 0x%06x within %d ms" $cmd $addr $ms]
    }
    set m [read_memory $B_MBOX 32 7]
    if {[lindex $m 3] != $DONE_MAGIC} {
        fail stub-crash "stub stopped without finishing ([string trim [reg pc]])"
    }
    # read_memory gives hex strings ("0xe"): as a number, for the
    # dictionary lookups below.
    set st [expr {[lindex $m 4] + 0}]
    if {$st != 0} {
        set why [dict create 1 "unknown command" 2 "address out of range" \
            3 "SPI1 never finished a byte" 4 "flash stays busy (WIP=1)" \
            5 "radio chip select PA4 reads low" 6 "refused flash opcode" 7 "read before init"]
        set w [expr {[dict exists $why $st] ? [dict get $why $st] : "status $st"}]
        set code [expr {$st == 4 ? "flash-busy" : "stub"}]
        fail $code [format "stub status %d (%s) at 0x%06x" $st $w $addr]
    }
    return $m
}

proc main {} {
    global B_DIR B_ELF B_ENTRY B_IDLE B_BUF B_BUFSZ B_END B_SPEED CHUNK CONNECTED

    phase connect
    if {[lsearch -exact {reset idle halt} $B_END] < 0} { fail args "B_END must be reset, idle or halt" }
    # Keep OpenOCD's work area (verify_image_checksum's CRC routine) clear of
    # the stub, which is linked at 0x20000000 where stm32f4x.cfg puts it.
    [target current] configure -work-area-phys 0x20018000 -work-area-size 0x4000 -work-area-backup 0
    # SWD clock: B_SPEED kHz (backup.sh: 4000, the ST-Link V2's fastest, with
    # 1800 as the fallback; docs/hardware.md, "Backup tool and SWD speed").
    # stm32f4x.cfg's reset-start event would set 2000 kHz at every reset;
    # keep ours.
    adapter speed $B_SPEED
    [target current] configure -event reset-start "adapter speed $B_SPEED"
    if {[catch {init} e]} { fail connect "init: $e" }
    set CONNECTED 1
    # reset init = reset halt plus stm32f4x.cfg's reset-init event: HSI PLL
    # to 64 MHz with 2 flash wait states (enough from 2.4 V, rm0383.txt:
    # 2058-2068), so the on-chip CRC and the stub run 4x faster than on the
    # bare HSI. Clock registers only; the event also sets 8000 kHz SWD, so
    # set ours again after it.
    if {[catch {reset init} e]} { fail reset "reset init: $e" }
    adapter speed $B_SPEED

    phase identify
    # DBGMCU_IDCODE (rm0383.txt:45435-45436): DEV_ID bits 11:0, 0x431 =
    # STM32F411; REV_ID bits 31:16. Flash size in KiB at 0x1FFF7A22
    # (rm0383.txt:46766).
    set id [mrw 0xE0042000]
    set dev [expr {$id & 0xfff}]
    say [format "DEVID 0x%03x REV 0x%04x" $dev [expr {$id >> 16}]]
    if {$dev != 0x431} { fail devid [format "DEV_ID 0x%03x, not an STM32F411 (0x431)" $dev] }
    set kib [expr {[mrw 0x1FFF7A20] >> 16}]
    if {$kib != 512} { fail flashsize "flash size $kib KiB, expected 512" }
    # FLASH_OPTCR RDP bits 15:8: 0xAA is level 0, no read protection
    # (FLASH_OPTCR at 0x40023C14, rm0383.txt:3028-3031; RDP values
    # rm0383.txt:2424-2430).
    set rdp [expr {([mrw 0x40023C14] >> 8) & 0xff}]
    if {$rdp != 0xAA} { fail rdp [format "read protection is on (RDP 0x%02x, not 0xAA)" $rdp] }

    phase system
    # Option bytes 0x1FFFC000 16 B, OTP 0x1FFF7800 528 B (rm0383.txt:2035-2036),
    # unique ID 0x1FFF7A10 12 B (rm0383.txt:46711).
    set done 0
    foreach {file addr len} {option-bytes.bin 0x1FFFC000 16 otp.bin 0x1FFF7800 528 uid.bin 0x1FFF7A10 12} {
        set out [open "$B_DIR/$file" wb]
        pull $out $addr $len
        close $out
        incr done $len
        say "PROGRESS system $done 556"
    }

    phase internal
    read_mcu internal 0x08000000 0x80000 "$B_DIR/internal.bin"

    phase stub
    if {$CHUNK > $B_BUFSZ} { fail stub "chunk larger than the stub's buffer" }
    if {[catch {load_image $B_ELF} e]} { fail stub "load_image: $e" }
    if {[catch {verify_image_checksum $B_ELF} e]} { fail stub "stub in RAM does not verify: $e" }
    set m [stub_cmd 1 0 0 30000]
    set j [lindex $m 5]
    set jedec [format "%02x %02x %02x" [expr {($j >> 16) & 0xff}] [expr {($j >> 8) & 0xff}] [expr {$j & 0xff}]]
    say "JEDEC $jedec"
    # MX25R1635F: C2 28 15 (mx25r1635f.txt:1120-1125).
    if {$jedec ne "c2 28 15"} {
        if {$jedec eq "ff ff ff" || $jedec eq "00 00 00"} {
            fail jedec "external flash does not answer (JEDEC ID $jedec, expected c2 28 15)"
        }
        fail jedec "external flash JEDEC ID $jedec, expected c2 28 15 (MX25R1635F)"
    }

    phase external
    set len 0x200000
    set out [open "$B_DIR/external.bin" wb]
    for {set off 0} {$off < $len} {incr off $CHUNK} {
        stub_cmd 2 $off $CHUNK 5000
        pull $out $B_BUF $CHUNK
        say [format "PROGRESS external %d %d" [expr {$off + $CHUNK}] $len]
    }
    close $out

    phase finish
    if {$B_END eq "reset"} {
        reset run
    } elseif {$B_END eq "idle"} {
        resume $B_IDLE
    }
    say DONE
}

if {[catch {main} err]} {
    if {[lindex $err 0] eq "BACKUPFAIL"} {
        say "FAIL [lindex $err 1] [lindex $err 2]"
    } else {
        say "FAIL unexpected $STEP: $err"
    }
    # Restart the bridge's own firmware: the stub may have replaced its RAM.
    # With backup.sh --halt (B_FAIL halt) the core stays halted instead, so
    # the firmware does not run after a failed backup either.
    if {$CONNECTED} {
        if {[info exists B_FAIL] && $B_FAIL eq "halt"} { catch {halt} } else { catch {reset run} }
    }
    shutdown error
} else {
    shutdown
}
