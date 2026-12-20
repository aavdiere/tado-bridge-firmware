# One record session over SWD, started by tools/swd-read/record.sh (for
# tools/identity/provision.sh and tools/server/provision.sh; not meant to be
# run by hand). Reads both sectors of one record of the external flash, or
# writes one of them and then reads both, through the sector-writer build of
# the SRAM stub tools/swd-read/stub.c (-DSTUB_SECTOR_WRITE).
#
# R_MODE read:  both sectors of R_RECORD into R_DIR/slot_a.bin, slot_b.bin.
# R_MODE write: R_FILE (one 4096-byte sector) into sector R_ADDR, then both
#               sectors into R_DIR as for read.
# R_RECORD identity: sectors 0x100000 (slot A) and 0x101000 (slot B);
# R_RECORD server:   sectors 0x10C000 (slot A) and 0x10D000 (slot B)
# (docs/design.md "Layout (external flash)", src/flash_layout.h).
#
# Guards, all checked before connecting: the two sectors are fixed here by
# the record's name, never taken from the caller; R_ADDR must be one of
# them; one sector per session; the file must be exactly one sector. The
# stub checks again (only the four record sectors, one write per load,
# stub.c sector_write()). Only SRAM (the stub, its buffer and mailbox) and
# the core's registers are written over SWD; the stub itself touches only
# RCC clock enables, the GPIO fields of PA4-PA7 and PB9, and SPI1. PA13/PA14
# (SWD) and PB6/PB7 (HomeKit I2C) are never touched. Option bytes and the
# internal flash are not touched. No NRST on this board: resets are
# SYSRESETREQ (target/stm32f4x.cfg, cortex_m reset_config).
#
# Every session ends with `reset run` once connected, on success and on
# failure, so the bridge's own firmware runs again; "RECORD RUNNING" says
# it was done.
#
# Output for record.sh, one per line: "RECORD CONNECTED", "RECORD STEP
# <name>", "RECORD JEDEC c2 28 15", "RECORD RETRY ...", "RECORD WROTE
# <addr>", "RECORD RUNNING", "RECORD FAIL <code> <text>", "RECORD DONE".
# Nothing printed here contains flash contents.
#
# Set by record.sh: R_ELF R_ENTRY R_MBOX R_BUF R_SPEED R_MODE R_RECORD
# R_DIR, and for write R_ADDR R_FILE.

set SECTOR     0x1000
set TRIES      3
set READS      8
set DONE_MAGIC 0xB4C4D09E
set STEP       start
set CONNECTED  0

proc say {s} { echo "RECORD $s" }
proc phase {s} { global STEP; set STEP $s; say "STEP $s" }
proc fail {code text} { error [list RECORDFAIL $code $text] }

proc slurp {f} {
    set h [open $f rb]; set d [read $h]; close $h
    return $d
}

# Pull $len bytes at $addr into the file $file, checked by the chip's CRC
# (verify_image_checksum, which never prints memory contents). The bench
# link has dropped words in bulk reads (docs/hardware.md, "Handling").
proc pull {file addr len} {
    global TRIES
    for {set t 1} {$t <= $TRIES} {incr t} {
        file delete $file
        if {[catch {dump_image $file $addr $len} e]} {
            say [format "RETRY dump at 0x%08x: %s" $addr $e]
            continue
        }
        if {![file exists $file] || [file size $file] != $len} {
            say [format "RETRY short dump at 0x%08x" $addr]
            continue
        }
        if {[catch {verify_image_checksum $file $addr bin} e]} {
            say [format "RETRY CRC at 0x%08x" $addr]
            continue
        }
        return
    }
    file delete $file
    fail transfer [format "SWD reads at 0x%08x did not match the chip's CRC %d times" $addr $TRIES]
}

# One stub command; returns the mailbox: cmd addr len done status jedec sr
# inited written fail_off.
proc stub_cmd {cmd addr len ms} {
    global R_MBOX R_ENTRY DONE_MAGIC
    mww [expr {$R_MBOX + 0}] $cmd
    mww [expr {$R_MBOX + 4}] $addr
    mww [expr {$R_MBOX + 8}] $len
    mww [expr {$R_MBOX + 12}] 0
    mww [expr {$R_MBOX + 16}] 0xff
    resume $R_ENTRY
    if {[catch {wait_halt $ms}]} {
        catch {halt}
        fail stub-timeout [format "stub did not finish command %d at 0x%06x within %d ms" $cmd $addr $ms]
    }
    set m [read_memory $R_MBOX 32 10]
    if {[lindex $m 3] != $DONE_MAGIC} {
        fail stub-crash "stub stopped without finishing ([string trim [reg pc]])"
    }
    # read_memory gives hex strings ("0xe"): as a number, for the
    # dictionary lookups below.
    set st [expr {[lindex $m 4] + 0}]
    if {$st != 0} {
        set why [dict create 1 "unknown command" 2 "address out of range" \
            3 "SPI1 never finished a byte" 4 "flash stays busy (WIP=1)" \
            5 "radio chip select PA4 reads low" 6 "refused flash opcode" 7 "read before init" \
            8 "not a record sector" 9 "a second write in one session" \
            10 "block protection is on" 11 "write enable did not latch" \
            12 "erase failed" 13 "page program failed" 14 "read-back differs"]
        set w [expr {[dict exists $why $st] ? [dict get $why $st] : "status $st"}]
        set codes [dict create 4 flash-busy 10 protected 12 erase 13 program 14 verify]
        set code [expr {[dict exists $codes $st] ? [dict get $codes $st] : "stub"}]
        fail $code [format "stub status %d (%s) at 0x%06x, sector offset 0x%03x, status register 0x%02x" \
            $st $w $addr [lindex $m 9] [expr {[lindex $m 6] & 0xff}]]
    }
    return $m
}

# One sector into $file: SPI reads until two in a row agree (each pulled
# over SWD with the CRC check), as a marginal MISO would show.
proc read_sector {addr file} {
    global R_BUF SECTOR READS
    set prev ""
    set have 0
    for {set n 1} {$n <= $READS} {incr n} {
        stub_cmd 2 $addr $SECTOR 5000
        pull "$file.part" $R_BUF $SECTOR
        set d [slurp "$file.part"]
        file delete "$file.part"
        if {$have && $d eq $prev} {
            set out [open $file wb]
            puts -nonewline $out $d
            close $out
            return
        }
        if {$have} { say [format "RETRY two reads of 0x%06x differ" $addr] }
        set prev $d
        set have 1
    }
    fail spi-read [format "0x%06x never read the same twice in %d reads" $addr $READS]
}

# Which of record.sh's variables are missing (checked in main).
set MISSING {}
foreach v {R_ELF R_ENTRY R_MBOX R_BUF R_SPEED R_MODE R_RECORD R_DIR} {
    if {![info exists $v]} { lappend MISSING $v }
}
foreach v {R_ADDR R_FILE} {
    if {![info exists $v]} { set $v "" }
}

proc main {} {
    global R_ELF R_ENTRY R_MBOX R_BUF R_SPEED R_MODE R_RECORD R_DIR R_ADDR R_FILE
    global SECTOR CONNECTED MISSING

    phase check
    if {[llength $MISSING]} { fail args "not set: $MISSING" }
    # The record's two sectors, fixed here.
    if {$R_RECORD eq "identity"} {
        set slots {0x100000 0x101000}
    } elseif {$R_RECORD eq "server"} {
        set slots {0x10C000 0x10D000}
    } else {
        fail args "R_RECORD must be identity or server"
    }
    if {$R_MODE eq "write"} {
        if {$R_ADDR eq "" || $R_FILE eq ""} { fail args "R_ADDR or R_FILE not set" }
        if {![regexp {^0x[0-9a-fA-F]{6}$} $R_ADDR]
                || ($R_ADDR != [lindex $slots 0] && $R_ADDR != [lindex $slots 1])} {
            fail args "refused: $R_ADDR is not a sector of the $R_RECORD record ([join $slots {, }])"
        }
        if {![file isfile $R_FILE] || [file size $R_FILE] != $SECTOR} {
            fail args "refused: $R_FILE is not one 4096-byte sector"
        }
    } elseif {$R_MODE ne "read"} {
        fail args "R_MODE must be read or write"
    }
    if {![file isdirectory $R_DIR]} { fail args "$R_DIR is not a folder" }

    phase connect
    # OpenOCD's work area (verify_image_checksum's CRC routine) away from the
    # stub, which is linked at 0x20000000, where stm32f4x.cfg puts the work
    # area; record.sh checks the stub ends below 0x20018000 (stub.ld).
    [target current] configure -work-area-phys 0x20018000 -work-area-size 0x4000 -work-area-backup 0
    # SWD clock R_SPEED kHz (record.sh: 4000, with 1800 as the fallback, as
    # tools/backup.sh). stm32f4x.cfg's reset-start event would set 2000 kHz.
    adapter speed $R_SPEED
    [target current] configure -event reset-start "adapter speed $R_SPEED"
    if {[catch {init} e]} { fail connect "init: $e" }
    set CONNECTED 1
    say CONNECTED
    # reset init: reset halt plus stm32f4x.cfg's reset-init event (HSI PLL
    # to 64 MHz, so SPI1 runs at 4 MHz, stub.c). The event also sets
    # 8000 kHz SWD: set ours again.
    if {[catch {reset init} e]} { fail reset "reset init: $e" }
    adapter speed $R_SPEED

    phase identify
    # DBGMCU_IDCODE DEV_ID 0x431 = STM32F411 (rm0383.txt:45435-45436).
    set dev [expr {[mrw 0xE0042000] & 0xfff}]
    if {$dev != 0x431} { fail devid [format "DEV_ID 0x%03x, not an STM32F411 (0x431)" $dev] }

    phase stub
    if {[catch {load_image $R_ELF} e]} { fail stub "load_image: $e" }
    if {[catch {verify_image_checksum $R_ELF} e]} { fail stub "stub in RAM does not verify: $e" }
    if {$R_MODE eq "write"} {
        phase load
        # The sector into the stub's buffer, checked by CRC before anything
        # is erased. Done before INIT: INIT writes mbox, which lies inside
        # the stub's image, so the stub's checksum only holds before it.
        if {[catch {load_image $R_FILE $R_BUF bin} e]} { fail load "load_image: $e" }
        if {[catch {verify_image_checksum $R_FILE $R_BUF bin} e]} {
            fail load "the sector in RAM does not verify; nothing erased"
        }
    }
    set m [stub_cmd 1 0 0 30000]
    set j [lindex $m 5]
    set jedec [format "%02x %02x %02x" [expr {($j >> 16) & 0xff}] [expr {($j >> 8) & 0xff}] [expr {$j & 0xff}]]
    say "JEDEC $jedec"
    # MX25R1635F: C2 28 15 (mx25r1635f.txt:1120-1125).
    if {$jedec ne "c2 28 15"} {
        fail jedec "external flash JEDEC ID $jedec, expected c2 28 15 (MX25R1635F)"
    }

    if {$R_MODE eq "write"} {
        phase write
        # Erase (tSE <= 240 ms), up to 16 page programs (tPP <= 10 ms each)
        # and two 4 KB reads at 4 MHz: well under a second; the stub's own
        # bounds are longer (stub.c SE_POLLS, PP_POLLS).
        stub_cmd 3 $R_ADDR $SECTOR 30000
        say "WROTE $R_ADDR"
    }

    phase read
    read_sector [lindex $slots 0] "$R_DIR/slot_a.bin"
    read_sector [lindex $slots 1] "$R_DIR/slot_b.bin"

    phase finish
    if {[catch {reset run} e]} { fail reset "reset run: $e" }
    say RUNNING
    say DONE
}

if {[catch {main} err]} {
    if {[lindex $err 0] eq "RECORDFAIL"} {
        say "FAIL [lindex $err 1] [lindex $err 2]"
    } else {
        say "FAIL unexpected $STEP: $err"
    }
    # Restart the bridge's own firmware: the stub replaced its RAM.
    if {$CONNECTED && ![catch {reset run}]} { say RUNNING }
    shutdown error
} else {
    shutdown
}
