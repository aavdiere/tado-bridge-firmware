# One phase of a restore over SWD, started by tools/restore.sh (not meant to
# be run by hand). Puts a tools/backup.sh folder back onto the IB01:
# internal.bin (512 KiB main flash) and external.bin (2 MiB MX25R1635F,
# through the full-chip build of the SRAM stub tools/swd-read/stub.c,
# -DSTUB_FULL_WRITE), so the bridge holds exactly the backed-up state.
# One OpenOCD session per phase; restore.sh runs them in this order:
#
#   check   Read-only dry run. Compares every internal 4 KB piece
#           (verify_image_checksum) and every external 4 KB sector (stub
#           CRC) with the backup and reports how many differ and which
#           internal sectors would need an erase. Refuses (before anything
#           is written) if external sectors differ while the external
#           flash's block protection is on, or if the bridge's frame counter
#           log is ahead of the backup's (R_CTR; unless R_REWIND). Writes no
#           flash.
#   erase0  Erases internal sector 0 (the vector table) unless it is blank
#           already; restore.sh runs it whenever anything differs. From then
#           on no code runs on a reset or power cycle until the very last
#           piece of `int`.
#   ext     External flash, sector by sector: stub CRC equal, skip; else the
#           sector is loaded into the stub's buffer, checked there by
#           on-target CRC, written by CMD_SECTOR (always erased first), and
#           checked again by stub CRC. Three tries per sector.
#   int     Internal sectors 1-7, then 0, in 4 KB pieces with
#           `flash write_bank` and an on-target CRC per piece. A sector is
#           erased only if it is neither equal to the backup nor made of
#           pieces that are each equal or blank. Piece 0 of sector 0 (the
#           vector table) is written last.
#   final   Internal flash by on-target CRC against internal.bin, external
#           flash by one stub CRC of all 2 MiB against external.bin.
#
# Every phase is resumable: each step first checks whether it is done
# already, so running a phase again after a stop or a failure finishes it.
# A stop request (the file R_STOP exists; restore.sh creates it on Ctrl-C)
# is honoured between external sectors and between internal 4 KB pieces.
#
# Every phase first checks the MCU (STM32F411, 512 KiB, RDP level 0), the
# unique ID against the backup's uid.bin (unless restore.sh was given
# --other-bridge) and the option bytes against the backup's
# option-bytes.bin, then loads the stub and runs its INIT, which drives the
# radio's CSn (PA4) high, and checks the option bytes again at the end;
# any difference stops it. Never: option bytes or OTP written (no `stm32f2x
# options_write`, `otp` or `lock`, the OTP bank stm32f4x.otp untouched), a
# mass or chip erase, an external block or chip erase, connect-under-reset
# or `reset run` (restore.sh starts the firmware after the proof). Only
# internal sectors 0-7 of bank stm32f4x.flash are erased and written. Over
# SWD only SRAM (the stub, its buffer and mailbox), the core's registers,
# the flash interface (by OpenOCD's stm32f2x driver) and the RCC clock
# registers of the reset-init event are written; the stub itself touches
# only RCC clock enables, the GPIO fields of PA4-PA7 and PB9, and SPI1.
# PA13/PA14 (SWD) and PB6/PB7 (HomeKit I2C) are never touched. No NRST on
# this board: resets are SYSRESETREQ (target/stm32f4x.cfg).
#
# SWD at R_SPEED kHz (480 from restore.sh), held across resets: the target
# script's reset-start (2000 kHz) and reset-init (8000 kHz) events are
# replaced (docs/hardware.md "Handling": the bench link loses whole 128 KB
# writes; 4 KB pieces with an on-target CRC at 480 kHz work).
#
# Output for restore.sh, one per line: "RESTORE STEP <name>", "RESTORE
# PROGRESS <region> <done> <total>", "RESTORE INT <sector> <pieces
# differing> <pieces> <erase 0|1>", "RESTORE EXT <differing> <in the
# update slots 0x000000-0x0FFFFF> <in the records 0x100000-0x1FFFFF>",
# "RESTORE COUNTER <not-checked|bridge-blank|not-ahead|rewind-allowed>",
# "RESTORE S0 <equal|blank|differs>", "RESTORE OB <when> <words>",
# "RESTORE JEDEC c2 28 15", "RESTORE RETRY ...", "RESTORE NOTE ...",
# "RESTORE ERASED int <n>", "RESTORE WROTE int <n>", "RESTORE WROTE ext
# <counts>", "RESTORE STOPPED", "RESTORE FAIL <code> <text>", "RESTORE
# DONE". Nothing printed here contains flash contents, CRCs of them, or
# the unique ID.
#
# Set by restore.sh: R_PHASE R_SPEED R_DIR R_ELF R_CODE R_ENTRY R_MBOX R_BUF
# R_OB R_UID R_STOP R_CTR R_REWIND. R_DIR holds internal.bin, int/pNNN.bin (128 pieces of
# 4 KB), int/sN.bin (the 8 sectors), int/ffsN.bin (blank sectors),
# ff4k.bin (a blank piece), ext/xNNN.bin (512 sectors of 4 KB) and
# ext-crc.txt (tools/swd-read/crc32.py of external.bin). R_CODE is the
# stub's code up to its mailbox, for a check by CRC while it runs. R_OB is
# the backup's option bytes as four words "0x%08x"; R_UID its unique ID as
# three words, or "" to skip the check. R_CTR is "" if the backup's counter
# log (0x104000-0x105FFF) is blank, else its highest valid reserved_until
# (-1 if none is valid); R_REWIND 1 lets the check pass a bridge whose log
# is ahead (restore.sh --allow-counter-rewind).

set PIECE      0x1000
set IBASE      0x08000000
set ISIZE      0x80000
set XSIZE      0x200000
set BANK       stm32f4x.flash
set TRIES      3
set DONE_MAGIC 0xB4C4D09E
set STEP       start
set CONNECTED  0
# Internal sectors: number -> {base size} (rm0383.txt:2020-2031).
array set SEC {
    0 {0x08000000 0x4000}  1 {0x08004000 0x4000}  2 {0x08008000 0x4000}
    3 {0x0800C000 0x4000}  4 {0x08010000 0x10000} 5 {0x08020000 0x20000}
    6 {0x08040000 0x20000} 7 {0x08060000 0x20000}
}

proc say {s} { echo "RESTORE $s" }
proc phase {s} { global STEP; set STEP $s; say "STEP $s" }
proc fail {code text} { error [list RESTOREFAIL $code $text] }
proc stop_requested {} { global R_STOP; return [file exists $R_STOP] }

proc halted {} {
    catch {halt}
    if {[catch {set s [[target current] curstate]}]} { return 0 }
    return [expr {$s eq "halted"}]
}
proc must_halt {when} {
    if {![halted]} { fail transfer "the core is not halted $when" }
}

# Memory equals the file, by CRC on both sides (verify_image_checksum:
# OpenOCD's CRC of the file against the CRC an algorithm in the work area
# computes on the chip; it never prints memory contents). An SWD error
# counts as "differs", so an error can only cause extra work, never a
# skipped write.
proc same {file addr {tries 1}} {
    for {set t 1} {$t <= $tries} {incr t} {
        if {![catch {verify_image_checksum $file $addr bin}]} { return 1 }
    }
    return 0
}

proc rd {addr n} {
    for {set t 1} {$t <= 5} {incr t} {
        if {![catch {set w [read_memory $addr 32 $n]}]} { return $w }
        sleep 100
    }
    fail transfer [format "SWD reads at 0x%08x failed 5 times" $addr]
}

proc words {w} {
    set out {}
    foreach x $w { lappend out [format 0x%08x $x] }
    return $out
}

# Option bytes, 16 B at 0x1FFFC000 (rm0383.txt:2035-2036), against the
# backup's; FLASH_OPTCR (0x40023C14, rm0383.txt:3028-3031) for the log.
# Read only.
proc ob_check {when} {
    global R_OB
    set got [words [rd 0x1FFFC000 4]]
    set cr [lindex [rd 0x40023C14 1] 0]
    say [format "OB %s %s FLASH_OPTCR 0x%08x" $when $got $cr]
    if {$got ne $R_OB} {
        fail optbytes "the option bytes ($when the phase) differ from the backup's option-bytes.bin: $got, backup $R_OB"
    }
}

proc identify {} {
    global R_UID
    # DBGMCU_IDCODE (rm0383.txt:45435-45436): DEV_ID 0x431 = STM32F411.
    # Flash size in KiB at 0x1FFF7A22 (rm0383.txt:46766). FLASH_OPTCR RDP
    # bits 15:8, 0xAA = level 0 (rm0383.txt:2424-2430, 3028-3031).
    set dev [expr {[lindex [rd 0xE0042000 1] 0] & 0xfff}]
    if {$dev != 0x431} { fail devid [format "DEV_ID 0x%03x, not an STM32F411 (0x431)" $dev] }
    set kib [expr {[lindex [rd 0x1FFF7A20 1] 0] >> 16}]
    if {$kib != 512} { fail devid "flash size $kib KiB, expected 512" }
    set rdp [expr {([lindex [rd 0x40023C14 1] 0] >> 8) & 0xff}]
    if {$rdp != 0xAA} { fail devid [format "read protection is on (RDP 0x%02x, not 0xAA)" $rdp] }
    # Unique ID, 12 B at 0x1FFF7A10 (rm0383.txt:46711). Never printed.
    if {$R_UID ne ""} {
        if {[words [rd 0x1FFF7A10 3]] ne $R_UID} {
            fail uid "this bridge's unique ID differs from the backup's uid.bin: the backup was made from another bridge"
        }
    }
}

proc connect {} {
    global R_SPEED CONNECTED
    phase connect
    # OpenOCD's work area (the flash driver's loader and
    # verify_image_checksum's CRC routine) away from the stub, which is
    # linked at 0x20000000 and ends below 0x20018000 (stub.ld; restore.sh
    # checks _end).
    [target current] configure -work-area-phys 0x20018000 -work-area-size 0x4000 -work-area-backup 0
    adapter speed $R_SPEED
    [target current] configure -event reset-start "adapter speed $R_SPEED"
    # target/stm32f4x.cfg's reset-init event with our SWD clock at the end
    # instead of 8000 kHz: HSI 16 MHz / 8 * 128 / 4 = 64 MHz from the PLL
    # (RCC_PLLCFGR 0x08012008), 2 flash wait states and prefetch (FLASH_ACR
    # 0x102, enough from 2.4 V, rm0383.txt:2058-2068), APB1 / 2, system
    # clock from the PLL. The stub's SPI1 then runs at 4 MHz (stub.c).
    [target current] configure -event reset-init "
        mww 0x40023804 0x08012008
        mww 0x40023C00 0x00000102
        mmw 0x40023800 0x01000000 0
        sleep 10
        mmw 0x40023808 0x00001000 0
        mmw 0x40023808 0x00000002 0
        adapter speed $R_SPEED
    "
    if {[catch {init} e]} { fail connect "init: $e" }
    set CONNECTED 1
    if {[llength [info commands verify_image_checksum]] == 0} {
        fail connect "this OpenOCD has no verify_image_checksum"
    }
    reset_init
}

# reset init: SYSRESETREQ, halt at the reset vector (no code runs), then
# the event above.
proc reset_init {} {
    global R_SPEED
    if {[catch {reset init} e]} { fail reset "reset init: $e" }
    adapter speed $R_SPEED
    must_halt "after reset init"
    set sp [adapter speed]
    if {![regexp "(^|\[^0-9\])$R_SPEED kHz" $sp]} { fail connect "SWD clock is not $R_SPEED kHz ($sp)" }
}

# The flash bank OpenOCD will write: bank 0, the 512 KiB main flash.
proc bank_check {} {
    global BANK IBASE ISIZE
    if {[catch {flash probe $BANK} e]} { fail flash "flash probe: $e" }
    set b [lindex [flash list] 0]
    if {[dict get $b name] ne $BANK || [dict get $b base] != $IBASE || [dict get $b size] != $ISIZE} {
        fail flash "bank 0 is not the 512 KiB main flash ($b)"
    }
}

proc ifile {kind n} {
    global R_DIR
    switch $kind {
        piece  { return [format "%s/int/p%03d.bin" $R_DIR $n] }
        sector { return [format "%s/int/s%d.bin" $R_DIR $n] }
        blank  { return [format "%s/int/ffs%d.bin" $R_DIR $n] }
    }
}

# Internal sector n against the backup: {pieces that differ, needs an
# erase}. An erase is needed if a piece that differs is not blank.
proc int_diff {n} {
    global SEC PIECE IBASE R_DIR
    lassign $SEC($n) base size
    if {[same [ifile sector $n] $base]} { return {0 0} }
    set p0 [expr {($base - $IBASE) / $PIECE}]
    set diff 0
    set erase 0
    for {set i 0} {$i < $size / $PIECE} {incr i} {
        set a [expr {$base + $i * $PIECE}]
        if {[same [ifile piece [expr {$p0 + $i}]] $a]} { continue }
        incr diff
        if {![same "$R_DIR/ff4k.bin" $a]} { set erase 1 }
    }
    return [list $diff $erase]
}

# --- external flash, through the stub ---------------------------------------

set XCRC {}
set XALL ""
proc read_xcrc {} {
    global R_DIR XCRC XALL
    set h [open "$R_DIR/ext-crc.txt" r]
    set lines [split [string trim [read $h]] "\n"]
    close $h
    set XCRC [lrange $lines 0 511]
    set XALL [lindex [lindex $lines 512] 1]
    if {[llength $lines] != 514 || [lindex [lindex $lines 512] 0] ne "all"
            || [lindex [lindex $lines 513] 0] ne "blank"} {
        fail args "ext-crc.txt is not 512 sector CRCs plus all and blank"
    }
}

# Mailbox words (stub.c struct mbox, full build): 0 cmd, 1 addr, 2 len,
# 3 done, 4 status, 5 jedec, 6 sr, 7 inited, 8 written, 9 fail_off,
# 10 action, 11 crc.
proc stub_cmd {cmd addr len ms} {
    global R_MBOX R_ENTRY DONE_MAGIC
    if {[catch {
        mww [expr {$R_MBOX + 0}] $cmd
        mww [expr {$R_MBOX + 4}] $addr
        mww [expr {$R_MBOX + 8}] $len
        mww [expr {$R_MBOX + 12}] 0
        mww [expr {$R_MBOX + 16}] 0xff
        resume $R_ENTRY
    } e]} {
        halted
        fail transfer [format "starting stub command %d at 0x%06x: %s" $cmd $addr $e]
    }
    if {[catch {wait_halt $ms}]} {
        halted
        fail stub-timeout [format "stub did not finish command %d at 0x%06x within %d ms" $cmd $addr $ms]
    }
    # read_memory gives hex strings ("0xe"): numbers from here on, so that
    # status lists and dictionaries match.
    set m {}
    foreach x [rd $R_MBOX 12] { lappend m [expr {$x + 0}] }
    if {[lindex $m 3] != $DONE_MAGIC} {
        fail stub-crash [format "stub stopped without finishing command %d at 0x%06x" $cmd $addr]
    }
    return $m
}

set WHY [dict create 1 "unknown command" 2 "address out of range" \
    3 "SPI1 never finished a byte" 4 "flash stays busy (WIP=1)" \
    5 "radio chip select PA4 reads low" 6 "refused flash opcode" 7 "command before init" \
    8 "not a whole sector of the chip" 10 "block protection is on" \
    11 "write enable did not latch" 12 "erase failed" 13 "page program failed" \
    14 "read-back differs"]
proc why {st} {
    global WHY
    return [expr {[dict exists $WHY $st] ? [dict get $WHY $st] : "status $st"}]
}

# Load the stub, check it by CRC before it runs (its mailbox lies in the
# loaded image, so the whole-image check only holds before INIT), INIT.
# INIT drives the radio's CSn (PA4) high and leaves the external flash's
# status register in XSR.
set XSR 0
proc stub_load {} {
    global R_ELF XSR
    must_halt "before loading the stub"
    if {[catch {load_image $R_ELF} e]} { fail transfer "load_image of the stub: $e" }
    if {[catch {verify_image_checksum $R_ELF}] && [catch {verify_image_checksum $R_ELF}]} {
        fail transfer "the stub in RAM does not verify"
    }
    # Thumb state (EPSR.T, xPSR bit 24) for the stub, whatever the reset
    # vector held; read back, a transfer error if it did not take.
    if {[catch {reg xPSR 0x01000000} e]} { fail transfer "setting xPSR: $e" }
    if {[catch {reg xPSR} r] || ![regexp {0x[0-9a-fA-F]+} $r x] || !([expr {$x + 0}] & 0x01000000)} {
        fail transfer "xPSR does not read back with the Thumb bit set"
    }
    set m [stub_cmd 1 0 0 30000]
    set st [lindex $m 4]
    if {$st != 0} {
        fail [expr {$st == 4 ? "flash-busy" : "stub"}] [format "stub init: status %d (%s)" $st [why $st]]
    }
    set XSR [expr {[lindex $m 6] & 0xff}]
    set j [lindex $m 5]
    set jedec [format "%02x %02x %02x" [expr {($j >> 16) & 0xff}] [expr {($j >> 8) & 0xff}] [expr {$j & 0xff}]]
    say "JEDEC $jedec"
    # MX25R1635F: C2 28 15 (mx25r1635f.txt:1120-1125).
    if {$jedec ne "c2 28 15"} { fail jedec "external flash JEDEC ID $jedec, expected c2 28 15 (MX25R1635F)" }
}

# After the link or the stub failed: reset (halts at the reset vector, no
# code runs; the stub's RAM state and SPI1 start over), then the stub again.
proc stub_reload {} {
    reset_init
    stub_load
}

# A stub command, again after reloading the stub if the link or the stub
# failed (at most TRIES times). Returns the mailbox; its status is the
# caller's to judge.
proc stub_try {cmd addr len ms} {
    global TRIES
    for {set t 1} {$t <= $TRIES} {incr t} {
        if {![catch {stub_cmd $cmd $addr $len $ms} m]} { return $m }
        if {[lindex $m 0] ne "RESTOREFAIL"
                || [lsearch -exact {transfer stub-timeout stub-crash} [lindex $m 1]] < 0
                || $t == $TRIES} {
            error $m
        }
        say [format "RETRY stub command %d at 0x%06x: %s; reloading the stub" $cmd $addr [lindex $m 2]]
        stub_reload
    }
}

# Stub CRC of [addr, addr + len): 2 MiB take about 7 s at 4 MHz SCK.
proc xcrc {addr len} {
    set m [stub_try 5 $addr $len 60000]
    set st [lindex $m 4]
    if {$st != 0} { fail stub [format "stub CRC at 0x%06x: status %d (%s)" $addr $st [why $st]] }
    return [lindex $m 11]
}

proc xfile {i} {
    global R_DIR
    return [format "%s/ext/x%03d.bin" $R_DIR $i]
}

# External sector i: returns skipped (already equal) or written.
proc xsector {i} {
    global PIECE TRIES XCRC R_BUF R_CODE
    set a [expr {$i * $PIECE}]
    set want [lindex $XCRC $i]
    if {[xcrc $a $PIECE] == $want} { return skipped }
    set f [xfile $i]
    for {set t 1} {$t <= $TRIES} {incr t} {
        # The sector into the stub's buffer (only [buf, buf + 4 KB) may be
        # written), checked there by on-target CRC before anything is
        # erased; and the stub's code unchanged.
        if {[catch {load_image $f $R_BUF bin $R_BUF $PIECE} e]} {
            say [format "RETRY ext 0x%06x try %d: load failed: %s" $a $t $e]
            halted
            continue
        }
        if {![same $f $R_BUF]} {
            say [format "RETRY ext 0x%06x try %d: buffer CRC mismatch, nothing written" $a $t]
            continue
        }
        if {![same $R_CODE 0x20000000]} {
            say [format "RETRY ext 0x%06x try %d: stub code changed; reloading it, nothing written" $a $t]
            stub_reload
            continue
        }
        # Erase <= 240 ms, 16 programs <= 10 ms each, three 4 KB reads:
        # well under a second; the stub's own bounds are longer. After a
        # link or stub failure the stub is reloaded and the sector loaded
        # again: the buffer is not trusted after a reload.
        if {[catch {stub_cmd 4 $a $PIECE 10000} m]} {
            if {[lindex $m 0] ne "RESTOREFAIL"
                    || [lsearch -exact {transfer stub-timeout stub-crash} [lindex $m 1]] < 0} {
                error $m
            }
            say [format "RETRY stub command 4 at 0x%06x: %s; reloading the stub" $a [lindex $m 2]]
            stub_reload
            continue
        }
        set st [lindex $m 4]
        if {$st != 0} {
            set txt [format "stub status %d (%s) at 0x%06x, sector offset 0x%03x, status register 0x%02x" \
                $st [why $st] $a [lindex $m 9] [expr {[lindex $m 6] & 0xff}]]
            # Refusals and protection are not retried.
            if {[lsearch -exact {3 11 12 13 14} $st] < 0} {
                fail [expr {$st == 10 ? "protected" : ($st == 4 ? "flash-busy" : "stub")}] $txt
            }
            say "RETRY ext try $t: $txt"
            continue
        }
        set act [lindex {none skipped written} [lindex $m 10]]
        if {$act eq "none" || $act eq ""} {
            fail stub [format "stub reported success without an action at 0x%06x" $a]
        }
        if {[xcrc $a $PIECE] == $want} { return $act }
        say [format "RETRY ext 0x%06x try %d: CRC after the write differs" $a $t]
    }
    fail write [format "external sector 0x%06x failed %d tries" $a $TRIES]
}

# --- internal flash ---------------------------------------------------------

# FLASH_CR 0x40023C10, FLASH_SR 0x40023C0C (rm0383.txt:2889-2953): after an
# erase that reported an error, BSY (bit 16) must be clear and no error
# flag set (PGSERR 7, PGPERR 6, PGAERR 5, WRPERR 4, OPERR 1).
proc flash_regs_ok {} {
    set cr [lindex [rd 0x40023C10 1] 0]
    set sr [lindex [rd 0x40023C0C 1] 0]
    say [format "NOTE after the error FLASH_CR 0x%08x FLASH_SR 0x%08x" $cr $sr]
    return [expr {($sr & 0x000100F2) == 0}]
}

# Erase internal sector n until it reads blank (at most TRIES erases). An
# SWD error during the erase is tolerated: the erase runs on in hardware
# (up to 2 s for 128 KB); the blank check decides.
proc erase_blank {n} {
    global BANK TRIES SEC
    set base [lindex $SEC($n) 0]
    for {set t 1} {$t <= $TRIES} {incr t} {
        must_halt "before an erase"
        if {[catch {flash erase_sector $BANK $n $n} e]} {
            say "RETRY sector $n erase try $t reported an error: $e"
            sleep 3000
            must_halt "after an erase"
            if {![flash_regs_ok]} { fail flash "flash interface reports an error after erasing sector $n" }
        }
        if {[same [ifile blank $n] $base 3]} {
            say "ERASED int $n"
            return
        }
        say "RETRY sector $n not blank after erase try $t"
    }
    fail flash "internal sector $n not blank after $TRIES erases"
}

# Write internal sector n from the backup. Returns 0 if stopped.
proc int_sector {n} {
    global SEC PIECE IBASE BANK TRIES R_DIR DONE_PIECES
    lassign $SEC($n) base size
    set np [expr {$size / $PIECE}]
    set p0 [expr {($base - $IBASE) / $PIECE}]
    if {[stop_requested]} { return 0 }
    lassign [int_diff $n] diff erase
    if {$diff == 0} {
        incr DONE_PIECES $np
        say "PROGRESS int $DONE_PIECES 128"
        return 1
    }
    if {$erase} {
        # A piece is neither equal nor blank: a different image, or a piece
        # cut short by an earlier stop or failure.
        erase_blank $n
    }
    set order {}
    for {set i 0} {$i < $np} {incr i} { if {!($n == 0 && $i == 0)} { lappend order $i } }
    if {$n == 0} { lappend order 0 }
    foreach i $order {
        if {[stop_requested]} { return 0 }
        set a [expr {$base + $i * $PIECE}]
        set f [ifile piece [expr {$p0 + $i}]]
        if {![same $f $a]} {
            set ok 0
            for {set t 1} {$t <= $TRIES} {incr t} {
                must_halt "before a write"
                if {[catch {flash write_bank $BANK $f [expr {$a - $IBASE}]} e]} {
                    say [format "RETRY s%d p%02d try %d: write error: %s" $n $i $t $e]
                }
                must_halt "after a write"
                if {[same $f $a 2]} { set ok 1; break }
                if {![same "$R_DIR/ff4k.bin" $a 2]} {
                    fail flash [format "internal piece 0x%08x failed and is not blank; run the restore again (it erases the sector again)" $a]
                }
                say [format "RETRY s%d p%02d try %d failed, the piece is still blank" $n $i $t]
            }
            if {!$ok} { fail flash [format "internal piece 0x%08x failed %d tries" $a $TRIES] }
        }
        incr DONE_PIECES
        say "PROGRESS int $DONE_PIECES 128"
    }
    if {![same [ifile sector $n] $base 3]} { fail flash "internal sector $n does not verify as a whole" }
    say "WROTE int $n"
    return 1
}

# --- phases -----------------------------------------------------------------

proc phase_check {} {
    global SEC XCRC PIECE XSR
    phase check-internal
    set pieces 0
    set done 0
    foreach n {0 1 2 3 4 5 6 7} {
        lassign $SEC($n) base size
        set np [expr {$size / $PIECE}]
        lassign [int_diff $n] diff need
        say "INT $n $diff $np $need"
        incr pieces $diff
        if {$n == 0} { say "S0 [s0_state]" }
        incr done $np
        say "PROGRESS int-check $done 128"
        if {[stop_requested]} { return 0 }
    }
    phase check-external
    set diff 0
    set slots 0
    set list {}
    for {set i 0} {$i < 512} {incr i} {
        set c [xcrc [expr {$i * $PIECE}] $PIECE]
        if {$c != [lindex $XCRC $i]} {
            incr diff
            # Update slots 0x000000-0x0FFFFF (src/flash_layout.h), then the
            # records and the rest.
            if {$i < 256} { incr slots }
            lappend list [format 0x%06x [expr {$i * $PIECE}]]
        }
        if {($i + 1) % 16 == 0} {
            say "PROGRESS ext-check [expr {$i + 1}] 512"
            if {[stop_requested]} { return 0 }
        }
    }
    if {[llength $list] > 0} {
        set more [expr {[llength $list] > 32 ? " ..." : ""}]
        say "NOTE external sectors that differ: [join [lrange $list 0 31] { }]$more"
    }
    say "EXT $diff $slots [expr {$diff - $slots}]"
    # Block protection (status register BP3-BP0, bits 5:2,
    # mx25r1635f.txt:1380-1394): the stub would refuse every sector, so
    # refuse now, before internal sector 0 is erased.
    if {$diff > 0 && ($XSR & 0x3C) != 0} {
        fail protected [format "the external flash's block protection is on (status register 0x%02x) and %d sectors differ" $XSR $diff]
    }
    counter_check
    return 1
}

# The frame counter log, sectors 0x104000 and 0x105000 (src/flash_layout.h;
# docs/design.md "Counter log"): 8-byte entries, reserved_until (u32,
# little-endian) then its bitwise inverse; an entry is valid if the two
# match (src/store.c ctr_scan()). If the bridge's highest valid entry is
# above the backup's (R_CTR), restoring would rewind the counter under the
# same network key: refused unless R_REWIND. Read through the stub, pulled
# over SWD twice and compared; the values are never printed.
proc counter_check {} {
    global R_CTR R_REWIND R_BUF
    if {$R_CTR eq ""} {
        say "COUNTER not-checked"
        return
    }
    set m [stub_try 2 0x104000 0x2000 5000]
    if {[lindex $m 4] != 0} { fail stub "stub read of the counter log: status [lindex $m 4] ([why [lindex $m 4]])" }
    set w ""
    for {set t 1} {$t <= 3} {incr t} {
        set a [rd $R_BUF 2048]
        set b [rd $R_BUF 2048]
        if {$a eq $b} { set w $a; break }
        say "RETRY two reads of the counter log differ"
    }
    if {$w eq ""} { fail transfer "the counter log never read the same twice" }
    set found 0
    set max 0
    foreach {v inv} $w {
        set v [expr {$v + 0}]
        set inv [expr {$inv + 0}]
        if {(($v ^ $inv) & 0xFFFFFFFF) == 0xFFFFFFFF && (!$found || $v > $max)} {
            set found 1
            set max $v
        }
    }
    if {!$found} {
        say "COUNTER bridge-blank"
    } elseif {$max <= $R_CTR} {
        say "COUNTER not-ahead"
    } elseif {$R_REWIND} {
        say "COUNTER rewind-allowed"
    } else {
        fail counter "the bridge's frame counter log is ahead of the backup's: restoring it would rewind the frame counter under the same network key"
    }
}

# Internal sector 0: equal (to the backup), blank, or differs.
proc s0_state {} {
    global SEC
    set base [lindex $SEC(0) 0]
    if {[same [ifile sector 0] $base]} { return equal }
    if {[same [ifile blank 0] $base]} { return blank }
    return differs
}

# Erased unless blank, also when it equals the backup: restore.sh runs this
# whenever anything differs, so that nothing can run until the end of `int`
# (which writes sector 0 back last).
proc phase_erase0 {} {
    bank_check
    set s [s0_state]
    say "S0 $s"
    if {$s ne "blank"} { erase_blank 0 }
    return 1
}

proc phase_ext {} {
    global PIECE
    set n(skipped) 0
    set n(written) 0
    for {set i 0} {$i < 512} {incr i} {
        if {[stop_requested]} { return 0 }
        incr n([xsector $i])
        say "PROGRESS ext [expr {$i + 1}] 512"
    }
    say "WROTE ext $n(written) written, $n(skipped) already equal"
    return 1
}

proc phase_int {} {
    global DONE_PIECES
    bank_check
    set DONE_PIECES 0
    foreach n {1 2 3 4 5 6 7 0} {
        if {![int_sector $n]} { return 0 }
    }
    return 1
}

proc phase_final {} {
    global R_DIR IBASE XALL XCRC PIECE XSIZE
    phase final-internal
    if {![same "$R_DIR/internal.bin" $IBASE 3]} {
        fail final "the internal flash does not equal internal.bin"
    }
    say "PROGRESS final 1 2"
    phase final-external
    if {[xcrc 0 $XSIZE] != $XALL} {
        set list {}
        for {set i 0} {$i < 512} {incr i} {
            if {[xcrc [expr {$i * $PIECE}] $PIECE] != [lindex $XCRC $i]} {
                lappend list [format 0x%06x [expr {$i * $PIECE}]]
            }
        }
        fail final "the external flash does not equal external.bin (sectors: [join [lrange $list 0 15] { }])"
    }
    say "PROGRESS final 2 2"
    return 1
}

# Which of restore.sh's variables are missing (checked in main).
set MISSING {}
foreach v {R_PHASE R_SPEED R_DIR R_ELF R_CODE R_ENTRY R_MBOX R_BUF R_OB R_UID R_STOP R_CTR R_REWIND} {
    if {![info exists $v]} { lappend MISSING $v }
}

proc main {} {
    global R_PHASE MISSING R_OB R_UID
    phase args
    if {[llength $MISSING]} { fail args "not set: $MISSING" }
    if {[lsearch -exact {check erase0 ext int final} $R_PHASE] < 0} { fail args "unknown phase $R_PHASE" }
    if {[llength $R_OB] != 4 || ($R_UID ne "" && [llength $R_UID] != 3)} {
        fail args "R_OB must be four words, R_UID three or empty"
    }
    if {[lsearch -exact {check ext final} $R_PHASE] >= 0} { read_xcrc }
    connect
    phase identify
    identify
    ob_check before
    # Every phase: the stub's INIT drives the radio's CSn (PA4) high, so the
    # CC110L is never selected while the flash interface or SPI1 work.
    phase stub
    stub_load
    phase $R_PHASE
    set r [phase_$R_PHASE]
    must_halt "at the end of the phase"
    ob_check after
    if {$r} { say DONE } else { say STOPPED }
}

if {[catch {main} err]} {
    if {[lindex $err 0] eq "RESTOREFAIL"} {
        say "FAIL [lindex $err 1] [lindex $err 2]"
    } else {
        say "FAIL unexpected $STEP: $err"
    }
    # The core stays halted: no reset run here (restore.sh decides). The
    # option bytes are checked again, for the report.
    if {$CONNECTED} {
        catch {halt}
        if {[catch {ob_check after} e]} { say "NOTE option bytes after the failure: [lindex $e 2]" }
    }
    shutdown error
} else {
    catch {halt}
    shutdown
}
