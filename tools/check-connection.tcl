# Connection check over SWD, run by tools/check-connection.sh.
# 1. Reads the MCU ID and flash size: proves SWDIO, SWCLK and GND.
# 2. If the running image (stock or ours) has set up SPI2, halts the core
#    between two SPI2 transactions (CS, PB12, high), reads the ENC28J60's
#    revision and MAC address registers, restores the chip's bank select and
#    SPI2_CR1, and resumes. The IWDG is frozen while halted (docs/build.md).
# Writes only SPI2_CR1 (restored), PB12 through BSRR (left high, as found)
# and the ENC28J60's ECON1 bank bits (restored). Never touches PA13/PA14
# (SWD), PB6/PB7 (HomeKit I2C), the radio, the flash or option bytes.
# Lines for the user start with "CHECK: ".
set GB       0x40020400
set SPI2     0x40003800
set AHB1ENR  0x40023830
set APB1ENR  0x40023840

proc say {s} { echo "CHECK: $s" }
proc cs {level} {
    global GB
    mww [expr {$GB+0x18}] [expr {$level ? (1 << 12) : (1 << 28)}]
}
proc xfer {b} {
    global SPI2
    mrw [expr {$SPI2+0x0c}]
    mww [expr {$SPI2+0x0c}] $b
    for {set i 0} {$i < 100} {incr i} { if {[mrw [expr {$SPI2+0x08}]] & 1} break }
    return [expr {[mrw [expr {$SPI2+0x0c}]] & 0xff}]
}
proc op {bytes} {
    cs 0
    set r 0
    foreach b $bytes { set r [xfer $b] }
    cs 1
    return $r
}

proc main {} {
    global GB SPI2 AHB1ENR APB1ENR
    set id [mrw 0xE0042000]
    set dev [expr {$id & 0xfff}]
    set kib [expr {[mrw 0x1FFF7A20] >> 16}]
    if {$dev != 0x431} {
        say [format "FAIL swd: DEV_ID 0x%03x, not an STM32F411 (0x431)" $dev]
        return
    }
    say [format "ok   swd: STM32F411 (DEV_ID 0x431, rev 0x%04x), %d KiB flash" [expr {$id >> 16}] $kib]

    if {!([mrw $AHB1ENR] & 2) || !([mrw $APB1ENR] & (1 << 14)) || !([mrw $SPI2] & 0x40)} {
        say "skip ethernet: the running image has not set up SPI2 (no image, or it stopped early)"
        return
    }
    set halted 0
    for {set t 0} {$t < 20} {incr t} {
        halt
        if {[mrw [expr {$GB+0x14}]] & (1 << 12)} { set halted 1; break }
        resume
        sleep 3
    }
    if {!$halted} {
        say "FAIL ethernet: SPI2 never idle at halt; nothing changed"
        resume
        return
    }
    set cr1 [mrw $SPI2]
    mww $SPI2 [expr {$cr1 & ~0x40}]
    mww $SPI2 [expr {($cr1 & ~0x78) | (7 << 3) | 0x40}]   ;# 187 kHz
    set econ1 [op {0x1f 0}]
    op {0x9f 0x03}                                        ;# BFS ECON1: bank 3
    set rev [op {0x12 0}]
    set mac {}
    foreach a {0x04 0x05 0x02 0x03 0x00 0x01} {           ;# MAADR1..MAADR6
        lappend mac [format %02x [op [list $a 0 0]]]      ;# MAC register: dummy byte first
    }
    op {0xbf 0x03}                                        ;# BFC ECON1 bank bits
    if {$econ1 & 3} { op [list 0x9f [expr {$econ1 & 3}]] } ;# BFS: bank as found
    set econ1_now [op {0x1f 0}]
    mww $SPI2 [expr {$cr1 & ~0x40}]
    mww $SPI2 $cr1
    set ok [expr {[mrw $SPI2] == $cr1 && ($econ1_now & 3) == ($econ1 & 3)}]
    resume
    if {!$ok} { say "WARN restore mismatch: power-cycle the board" }

    if {$rev == 0x00 || $rev == 0xff} {
        say [format "FAIL ethernet: EREVID %02x, the ENC28J60 does not answer (supply or SPI2)" $rev]
        return
    }
    say [format "ok   ethernet: ENC28J60 answers (EREVID %02x, 06 = B7)" $rev]
    set m [join $mac :]
    if {$m eq "00:00:00:00:00:00"} {
        say "skip mac: registers still zero, the firmware has not set the MAC yet"
    } else {
        say "ok   mac: $m"
    }
}
main
