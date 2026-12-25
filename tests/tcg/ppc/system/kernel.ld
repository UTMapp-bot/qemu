/* The vectors, the state at 0x3000 (rcg-low.h), then the program. */
ENTRY(rcg_run)

SECTIONS
{
    . = 0;
    .vectors : { *(.vectors) }
    . = 0x4000;
    .text : { *(.text .text.*) }
    .rodata : { *(.rodata .rodata.*) }
    .data : { *(.data .data.* .got .toc .sdata .sdata.*) }
    .bss : { *(.bss .bss.* .sbss .sbss.* COMMON) }
    .reset 0xfff00100 : { *(.reset) }
    /DISCARD/ : { *(.note*) *(.comment) *(.eh_frame*) }
}
