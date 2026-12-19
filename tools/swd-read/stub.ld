/* SRAM layout of the stub (tools/swd-read/stub.c, both builds). STM32F411
 * SRAM is 128 KiB at 0x20000000 (rm0383.txt:1789, 1922).
 *
 *   0x20000000  code, mailbox, 64 KiB buffer (must end below 0x20018000;
 *               tools/backup.sh and tools/swd-read/record.sh check _end)
 *   0x20018000  OpenOCD work area, 16 KiB (backup.tcl and record.tcl move it
 *               here, away from the stub; verify_image_checksum runs its CRC
 *               there)
 *   0x20020000  top of the stub's stack, growing down (well under 1 KiB)
 */
ENTRY(stub_entry)
MEMORY { RAM (rwx) : ORIGIN = 0x20000000, LENGTH = 0x18000 }
_stack_top = 0x20020000;
SECTIONS
{
    .text : {
        KEEP(*(.text.entry))
        *(.text*)
        *(.rodata*)
        . = ALIGN(4);
        *(.mbox)
        . = ALIGN(4);
    } > RAM
    .bss (NOLOAD) : {
        *(.data*)
        *(.bss*)
        *(COMMON)
        . = ALIGN(4);
    } > RAM
    _end = .;
    /DISCARD/ : { *(.ARM.exidx*) *(.comment) }
}
