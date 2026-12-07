/* One flat piece: the entry first, then code and constants. */
ENTRY(box_entry)
SECTIONS {
    . = 0;
    .text : { KEEP(*(.text.entry)) *(.text .text.*) *(.rodata .rodata.*) }
    .data : { *(.data .data.* .got .got.plt .bss .bss.* COMMON) }
    /DISCARD/ : { *(.comment .note* .eh_frame* .llvm* .debug*) }
    ASSERT(SIZEOF(.data) == 0, "the blob must not have writable data")
}
