# A simulated IB01 for tools/swd-read/restore.tcl, loaded by
# test_restore_tcl.sh into OpenOCD before restore.tcl, with no adapter or
# target configured: it replaces every OpenOCD command restore.tcl uses
# (init, reset, adapter, target, halt, resume, wait_halt, reg, mww,
# read_memory, load_image, verify_image_checksum, flash) by a model of the
# bridge, so nothing ever reaches hardware.
#
# The model keeps one content tag per 4 KB block (a hash computed by the
# test): 128 internal pieces and 512 external sectors, in SIM_DIR/int.txt
# and ext.txt, saved at shutdown so the phases follow each other as on the
# bridge. FILES(path) lists the tags of a work file's 4 KB blocks, CRCOF(tag)
# the CRC of a block (tools/swd-read/crc32.py), WORDS(tag) the 1024 words
# of a block that may sit in the counter log (0x104000-0x105FFF), BEXT the
# backup's external tags, HB the tag of a blank block (all set in
# SIM_DIR/files.tcl). Like OpenOCD, read_memory answers in hex strings
# ("0xe"), and `reg xPSR` reads back as "xPSR (/32): 0x01000000". Every
# erase, write and stub command goes to SIM_DIR/ops.txt; anything
# restore.tcl must never do goes there as "VIOLATION ...".
#
# Faults, from SIM_DIR/faults.tcl (optional): SIM(uid), SIM(ob) words;
# SIM(protected) 1: CMD_SECTOR answers status 10; SIM(sr) the flash status
# register INIT reports (BP bits 5:2); SIM(xpsr) the xPSR read back; SIM(sector_fail,<i>) n: CMD_SECTOR on external sector i
# reports a read-back error n times, leaving it garbled; SIM(hang,<i>) n:
# the stub hangs n times on sector i; SIM(stop_after) n: the stop file
# appears after n CMD_SECTOR or internal writes; SIM(wfail,<piece>) n: an
# internal piece write fails n times leaving garbage; SIM(xgarble,<i>) 1:
# external sector i garbled at start; SIM(delay) ms: every stub command
# takes that long (to stop a run by hand).

source "$SIM_DIR/files.tcl"
set SIM(uid) {0x11111111 0x22222222 0x33333333}
set SIM(ob) {0x5510aaef 0x5510aaef 0x80007fff 0x80007fff}
set SIM(protected) 0
set SIM(sr) 0
set SIM(xpsr) 0x01000000
set SIM(stop_after) -1
if {[file exists "$SIM_DIR/faults.tcl"]} { source "$SIM_DIR/faults.tcl" }

proc sim_load {name n} {
    set h [open "$::SIM_DIR/$name.txt" r]
    set l [split [string trim [read $h]] "\n"]
    close $h
    if {[llength $l] != $n} { error "sim: $name.txt has [llength $l] lines" }
    return $l
}
proc sim_save {name l} {
    set h [open "$::SIM_DIR/$name.txt" w]
    puts $h [join $l "\n"]
    close $h
}
set INT [sim_load int 128]
set EXT [sim_load ext 512]
foreach k [array names SIM xgarble,*] { lset EXT [lindex [split $k ,] 1] garbage }
set BUF ""
set BUFW {}
set LOADED 0
set MB {0 0 0 0 0 0 0 0 0 0 0 0}
set PENDING ""
set OPS [open "$SIM_DIR/ops.txt" a]
set SP 2000
set NWRITES 0

proc op {s} { puts $::OPS $s; flush $::OPS }
proc violation {s} { op "VIOLATION $s"; error "sim violation: $s" }
proc counted_write {} {
    incr ::NWRITES
    if {$::SIM(stop_after) >= 0 && $::NWRITES >= $::SIM(stop_after)} {
        close [open $::R_STOP w]
    }
}
proc fault {key} {
    if {[info exists ::SIM($key)] && $::SIM($key) > 0} {
        incr ::SIM($key) -1
        return 1
    }
    return 0
}

rename shutdown sim_real_shutdown
proc shutdown {args} {
    sim_save int $::INT
    sim_save ext $::EXT
    close $::OPS
    sim_real_shutdown {*}$args
}

proc init {} { op init }
proc reset {mode} {
    if {$mode ne "init"} { violation "reset $mode" }
    op "reset init"
}
proc adapter {sub args} {
    if {$sub ne "speed"} { violation "adapter $sub" }
    if {[llength $args]} { set ::SP [lindex $args 0]; return "" }
    return "adapter speed: $::SP kHz"
}
proc target {sub} {
    if {$sub ne "current"} { violation "target $sub" }
    return simcpu
}
proc simcpu {sub args} {
    switch $sub {
        configure { return "" }
        curstate  { return halted }
    }
    violation "target $sub"
}
proc halt {} { return "" }
proc reg {args} {
    if {$args eq "xPSR"} { return "xPSR (/32): $::SIM(xpsr)" }
    if {$args ne "xPSR 0x01000000"} { violation "reg $args" }
}
proc mmw {args} { violation "mmw $args" }
proc stm32f2x {args} { violation "stm32f2x $args" }
proc mdw {args} { violation "mdw $args" }

proc mww {addr val} {
    set off [expr {$addr - $::R_MBOX}]
    if {$off < 0 || $off > 16 || $off % 4} { violation [format "mww 0x%08x" $addr] }
    lset ::MB [expr {$off / 4}] $val
}

proc hex {l} {
    set out {}
    foreach x $l { lappend out [format 0x%x $x] }
    return $out
}
proc read_memory {addr width n} {
    if {$width != 32} { violation "read_memory width $width" }
    switch -- [format 0x%08x $addr] {
        0xe0042000 { return [hex 0x10006431] }
        0x1fff7a20 { return [hex [expr {512 << 16}]] }
        0x40023c14 { return [hex 0x0fffaaed] }
        0x40023c10 { return [hex 0x80000000] }
        0x40023c0c { return [hex 0] }
        0x1fffc000 { if {$n != 4} { violation "option bytes $n" }; return [hex $::SIM(ob)] }
        0x1fff7a10 { if {$n != 3} { violation "uid $n" }; return [hex $::SIM(uid)] }
    }
    if {$addr == $::R_MBOX && $n == 12} { return [hex $::MB] }
    if {$addr == $::R_BUF && $n == 2048 && [llength $::BUFW] == 2048} { return [hex $::BUFW] }
    violation [format "read_memory 0x%08x %d" $addr $n]
}

proc sim_sector_tag {i} { return [lindex $::EXT $i] }

# The stub, run on resume at R_ENTRY; the result waits for wait_halt.
proc resume {args} {
    if {$args ne $::R_ENTRY} { violation "resume $args" }
    if {!$::LOADED} { violation "resume without the stub" }
    if {[info exists ::SIM(delay)]} { sleep $::SIM(delay) }
    set cmd [lindex $::MB 0]
    set a [lindex $::MB 1]
    set len [lindex $::MB 2]
    set st 0
    lset ::MB 10 0
    switch $cmd {
        1 {
            lset ::MB 5 0x00c22815
            lset ::MB 6 $::SIM(sr)
            lset ::MB 7 1
        }
        2 {
            # Only the counter log is ever read in a restore.
            if {$a != 0x104000 || $len != 0x2000} { violation "CMD_READ $a $len" }
            set ::BUF ""
            set ::BUFW [concat $::WORDS([lindex $::EXT 260]) $::WORDS([lindex $::EXT 261])]
        }
        5 {
            if {$len == 0x1000 && $a % 0x1000 == 0 && $a < 0x200000} {
                lset ::MB 11 $::CRCOF([sim_sector_tag [expr {$a / 0x1000}]])
            } elseif {$a == 0 && $len == 0x200000} {
                lset ::MB 11 [expr {$::EXT eq $::BEXT ? $::XALL : 0x0bad0bad}]
            } else {
                violation "CMD_CRC $a $len"
            }
        }
        4 {
            set i [expr {$a / 0x1000}]
            if {$len != 0x1000 || $a % 0x1000 || $a >= 0x200000} {
                set st 8
            } elseif {[fault hang,$i]} {
                set ::PENDING hang
                return
            } elseif {$::SIM(protected)} {
                set st 10
            } elseif {[lindex $::EXT $i] eq $::BUF} {
                lset ::MB 10 1
            } else {
                # Always erased, then programmed (stub.c sector_put()).
                lset ::EXT $i [expr {[fault sector_fail,$i] ? "garbage" : $::BUF}]
                op [format "ext write 0x%06x" $a]
                counted_write
                if {[lindex $::EXT $i] ne $::BUF} {
                    set st 14
                } else {
                    lset ::MB 10 2
                }
            }
        }
        default { violation "stub command $cmd" }
    }
    lset ::MB 3 0xB4C4D09E
    lset ::MB 4 $st
    set ::PENDING done
}
proc wait_halt {ms} {
    set p $::PENDING
    set ::PENDING ""
    if {$p eq "hang"} { error "timed out" }
    if {$p ne "done"} { violation "wait_halt without a command" }
}

proc load_image {file args} {
    if {$file eq $::R_ELF && $args eq ""} {
        set ::LOADED 1
        set ::MB {0 0 0 0 0 0 0 0 0 0 0 0}
        set ::BUFW {}
        return
    }
    lassign $args addr type min max
    if {[llength $args] != 4 || $addr != $::R_BUF || $type ne "bin" || $min != $::R_BUF || $max != 4096} {
        violation "load_image $file $args"
    }
    set ::BUF [lindex $::FILES($file) 0]
    set ::BUFW {}
}

proc verify_image_checksum {file args} {
    if {$file eq $::R_ELF && $args eq ""} {
        if {!$::LOADED} { error "stub not loaded" }
        return
    }
    lassign $args addr type
    if {$type ne "bin"} { violation "verify $file $args" }
    if {$file eq $::R_CODE} {
        if {$addr != 0x20000000} { violation "verify code at $addr" }
        return
    }
    set tags $::FILES($file)
    if {$addr == $::R_BUF} {
        if {[llength $tags] != 1 || $::BUF ne [lindex $tags 0]} { error "checksum mismatch" }
        return
    }
    set i0 [expr {($addr - 0x08000000) / 0x1000}]
    if {$addr % 0x1000 || $i0 < 0 || $i0 + [llength $tags] > 128} { violation "verify $file at $addr" }
    if {[lrange $::INT $i0 [expr {$i0 + [llength $tags] - 1}]] ne $tags} { error "checksum mismatch" }
}

# Internal sectors (first piece, pieces), rm0383.txt:2020-2031.
array set ISEC {0 {0 4} 1 {4 4} 2 {8 4} 3 {12 4} 4 {16 16} 5 {32 32} 6 {64 32} 7 {96 32}}
proc flash {sub args} {
    switch $sub {
        probe {
            if {$args ne "stm32f4x.flash"} { violation "flash probe $args" }
            return
        }
        list {
            return [list [dict create name stm32f4x.flash driver stm32f2x base 134217728 size 524288]]
        }
        erase_sector {
            lassign $args bank first last
            if {$bank ne "stm32f4x.flash" || $first != $last || $first < 0 || $first > 7} {
                violation "flash erase_sector $args"
            }
            lassign $::ISEC($first) p n
            for {set i $p} {$i < $p + $n} {incr i} { lset ::INT $i $::HB }
            op "int erase $first"
            return
        }
        write_bank {
            lassign $args bank file off
            set tags $::FILES($file)
            if {$bank ne "stm32f4x.flash" || [llength $tags] != 1 || $off % 0x1000 || $off >= 0x80000} {
                violation "flash write_bank $args"
            }
            set i [expr {$off / 0x1000}]
            if {[lindex $::INT $i] ne $::HB} { violation "write over a piece that is not blank: $i" }
            op "int write $i"
            counted_write
            if {[fault wfail,$i]} {
                lset ::INT $i garbage
                error "simulated write error"
            }
            lset ::INT $i [lindex $tags 0]
            return
        }
    }
    violation "flash $sub $args"
}
