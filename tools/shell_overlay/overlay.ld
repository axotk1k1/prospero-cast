/* Flat position-independent blob for SceShellUI:
 * .text.entry at offset 0, followed by .text.ctx (8-byte pointer to overlay_args),
 * then all code and read-only constants. Zero writable .data/.bss. */
ENTRY(overlay_entry)
SECTIONS {
    . = 0;
    .text : {
        KEEP(*(.text.entry))
        KEEP(*(.text.ctx))
        *(.text .text.*)
        *(.rodata .rodata.*)
    }
    .data : { *(.data .data.* .got .got.plt .bss .bss.* COMMON) }
    /DISCARD/ : { *(.comment .note* .eh_frame* .llvm* .debug*) }
    ASSERT(SIZEOF(.data) == 0, "the overlay blob must not have writable data")
}
