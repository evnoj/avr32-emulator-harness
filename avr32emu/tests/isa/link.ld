OUTPUT_FORMAT("elf32-avr32")
OUTPUT_ARCH(avr32:uc)
ENTRY(_start)
MEMORY
{
  FLASH (rx) : ORIGIN = 0x80000000, LENGTH = 0x00080000
  RAM (rwx)  : ORIGIN = 0x00000004, LENGTH = 0x00017FFC
}
SECTIONS
{
  .text : {
    KEEP(*(.reset))
    *(.text*)
    *(.rodata*)
    . = ALIGN(4);
  } > FLASH
  .data : {
    _data_start = .;
    *(.data*)
    . = ALIGN(4);
    _data_end = .;
  } > RAM AT > FLASH
  _data_lma = LOADADDR(.data);
  .bss : {
    _bss_start = .;
    *(.bss*)
    *(COMMON)
    . = ALIGN(4);
    _bss_end = .;
  } > RAM
}
