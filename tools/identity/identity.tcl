# Identity record sectors over SWD (#21), and the server record's (#93):
# read both, or write one, through tanoclo's SRAM stub for the MX25R1635F
# (tanoclo/patch_ib_firmware/spi_stub.c, the stub the P0 backup was read
# with). Run by tools/identity/provision.sh and tools/server/provision.sh,
# which check the stub's symbols first; not meant to be run by hand.
#
#   openocd -f interface/stlink.cfg -f target/stm32f4x.cfg \
#     -c "set ID_STUB_DIR <dir>; set ID_MODE read; set ID_DIR <dir>" \
#     -f tools/identity/identity.tcl
#   ... -c "set ID_MODE write; set ID_ADDR 0x101000; set ID_FILE <file>" ...
#   ID_RECORD server (default identity) selects the server record's sectors.
#
# Guards: only the two sectors of the record named by ID_RECORD are ever
# written: the identity's 0x100000 and 0x101000, or the server record's
# 0x10C000 and 0x10D000 (docs/design.md "Layout (external flash)"), both
# pairs fixed here, never taken from the caller; one whole 4 KB sector
# per run; the stub erases it, programs all 16 pages and compares each page
# with the buffer (spi_stub.c mx25_write_sector_full_verify). No option
# byte, no internal flash, no other sector. PA13/PA14 (SWD) are never
# touched: the only GPIO write here is PA4's fields, and the stub changes
# only PA5-PA7 and PB9 (spi_stub.c spi1_init).

foreach v {ID_STUB_DIR ID_MODE} {
    if {![info exists $v]} {
        puts "identity.tcl: $v not set"
        shutdown error
    }
}

set STUB_ELF "$ID_STUB_DIR/spi_stub.elf"
source "$ID_STUB_DIR/spi_stub_addrs.tcl"

set SECTOR    0x1000
set MAX_TRIES 16
if {![info exists ID_RECORD]} {
    set ID_RECORD identity
}
if {$ID_RECORD eq "identity"} {
    set ID_SLOT_A 0x100000
    set ID_SLOT_B 0x101000
} elseif {$ID_RECORD eq "server"} {
    set ID_SLOT_A 0x10C000
    set ID_SLOT_B 0x10D000
} else {
    puts "identity.tcl: ID_RECORD must be identity or server"
    shutdown error
}

# The stub's status block g_out: A5 5A then the status, 0x11 read done,
# 0x22 write done, 0xEE JEDEC ID wrong, 0xEF bad parameters, 0xE1/0xE2
# verify failed (spi_stub.c).
proc stub_run {op addr done} {
    global G_OP G_ADDR G_LEN G_OUT SECTOR STUB_ENTRY
    mww $G_OP $op
    mww $G_ADDR $addr
    mww $G_LEN $SECTOR
    mww $G_OUT 0
    resume $STUB_ENTRY
    # A 4 KB erase is at most 240 ms (mx25r1635f.txt:3340) and 16 page
    # programs at most 10 ms each (:3337); 5 s leaves room for the stub's
    # 500 kHz SPI.
    for {set t 0} {$t < 5000} {incr t 5} {
        set d [read_memory $G_OUT 8 3]
        if {[lindex $d 0] == 0xA5 && [lindex $d 1] == 0x5A} {
            set st [lindex $d 2]
            if {$st == $done} {
                halt
                return 1
            }
            if {$st == 0xEE || $st == 0xEF || $st == 0xE1 || $st == 0xE2} {
                halt
                puts [format "identity.tcl: stub status 0x%02X at 0x%06X" $st $addr]
                return 0
            }
        }
        sleep 5
    }
    halt
    puts [format "identity.tcl: stub timeout at 0x%06X" $addr]
    return 0
}

proc same_file {a b} {
    set fa [open $a rb]; set da [read $fa]; close $fa
    set fb [open $b rb]; set db [read $fb]; close $fb
    return [string equal $da $db]
}

# One sector into $out, read until two reads in a row agree: MISO on this
# board can be marginal (tanoclo dump_external_flash.tcl).
proc read_sector {addr out} {
    global BUF_ADDR SECTOR MAX_TRIES
    set have 0
    for {set try 1} {$try <= $MAX_TRIES} {incr try} {
        if {![stub_run 0 $addr 0x11]} {
            set have 0
            continue
        }
        if {!$have} {
            dump_image $out $BUF_ADDR $SECTOR
            set have 1
            continue
        }
        dump_image "$out.chk" $BUF_ADDR $SECTOR
        if {[same_file $out "$out.chk"]} {
            file delete "$out.chk"
            return 1
        }
        file rename -force "$out.chk" $out
    }
    puts [format "identity.tcl: 0x%06X never read the same twice" $addr]
    return 0
}

# OpenOCD's work area must stay clear of the stub. stm32f4x.cfg puts it at
# 0x20000000 with no backup (target/stm32f4x.cfg:50), exactly where the
# stub's code is linked (-Ttext=0x20000000), and verify_image runs a CRC
# routine there (OpenOCD contrib/loaders/checksum/armv7m_crc.s, bkpt at
# +0x2e). On the bench (2026-11-18) that overwrote spi1_xfer, so the write
# stopped on the routine's bkpt at 0x2000002e before any SPI byte went out
# (docs/design.md, "Implementation: identity record (#21)"). 0x20010000-0x20017FFF lies
# above the stub's last symbol (provision.sh checks _end) and below its stack,
# which starts at 0x20020000 and uses well under 1 KB.
[target current] configure -work-area-phys 0x20010000 -work-area-size 0x8000 -work-area-backup 0

init
reset halt

# Radio CSn (PA4) high, push-pull output, before the stub drives SPI1: after
# reset PA4 floats as an input and the CC110L may see itself selected (#28,
# src/board.c board_cs_early()). RCC_AHB1ENR 0x40023830 GPIOAEN bit 0
# (rm0383.txt:1723, 5900-5901); GPIOA at 0x40020000 (rm0383.txt:1732):
# BSRR +0x18 BS4 (:8222-8223), OTYPER +0x04 bit 4 clear (:8092-8094), MODER
# +0x00 field 9:8 = 01 (:8064-8065). mmw is a read-modify-write of those
# bits only; MODER bits 29:26 (PA13, PA14) are kept.
mmw 0x40023830 0x00000001 0
mww 0x40020018 0x00000010
mmw 0x40020004 0 0x00000010
mmw 0x40020000 0x00000100 0x00000200

load_image $STUB_ELF
reg sp 0x20020000

if {$ID_MODE eq "read"} {
    if {![read_sector $ID_SLOT_A "$ID_DIR/slot_a.bin"] || ![read_sector $ID_SLOT_B "$ID_DIR/slot_b.bin"]} {
        shutdown error
    }
    puts [format "identity.tcl: read 0x%06X and 0x%06X" $ID_SLOT_A $ID_SLOT_B]
} elseif {$ID_MODE eq "write"} {
    if {$ID_ADDR != $ID_SLOT_A && $ID_ADDR != $ID_SLOT_B} {
        puts [format "identity.tcl: refused: 0x%06X is not a sector of the %s record" $ID_ADDR $ID_RECORD]
        shutdown error
    }
    if {[file size $ID_FILE] != $SECTOR} {
        puts "identity.tcl: refused: $ID_FILE is not one 4096-byte sector"
        shutdown error
    }
    # load_image <file> <offset> bin <min> <len>: the whole file into g_buf.
    load_image $ID_FILE $BUF_ADDR bin $BUF_ADDR $SECTOR
    # Read the buffer back before the erase: a bad SWD load is never written.
    if {[catch {verify_image $ID_FILE $BUF_ADDR bin} err]} {
        puts "identity.tcl: load to RAM does not verify ($err); nothing erased"
        shutdown error
    }
    # And the stub's code, last: nothing loaded or run since load_image may
    # have changed it.
    if {[catch {verify_image $STUB_ELF} err]} {
        puts "identity.tcl: stub code in RAM does not verify ($err); nothing erased"
        shutdown error
    }
    if {![stub_run 1 $ID_ADDR 0x22]} {
        puts "identity.tcl: write failed; the other slot is untouched"
        shutdown error
    }
    puts [format "identity.tcl: wrote and verified 0x%06X" $ID_ADDR]
} else {
    puts "identity.tcl: ID_MODE must be read or write"
    shutdown error
}
shutdown
