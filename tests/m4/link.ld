ENTRY(_start)
SECTIONS {
  . = 0x40080000;
  .text : { *start.o(.text) *(.text*) *(.rodata*) }
  . = ALIGN(65536);
  .data : { *(.data*) }
  .bss : { *(.bss*) *(COMMON) }
  /DISCARD/ : { *(.note*) *(.comment) }
}
