/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Code in the code TCM, data and the stack in the data TCM, both without
 * wait states. The first 12 KiB of the data TCM belong to the suspend code of
 * NXP, and from 0x2000f000 on something writes into it before the firmware
 * runs (found by FART): nothing of ours is there. Linux finds the start
 * address by the name .interrupts.
 */
ENTRY(reset_handler)

MEMORY
{
  code (RX) : ORIGIN = 0x0ffe0000, LENGTH = 128K
  data (RW) : ORIGIN = 0x20003000, LENGTH = 44K
}

SECTIONS
{
  .interrupts : { KEEP(*(.vectors)) } > code
  .resource_table : { . = ALIGN(8); KEEP(*(.resource_table)) } > code
  .text : { *(.text*) *(.rodata*) . = ALIGN(8); } > code
  .ARM.exidx : { *(.ARM.exidx*) . = ALIGN(8); } > code
  __data_load = .;
  .data : AT(__data_load)
  {
    __data_start = .;
    *(.data*)
    . = ALIGN(8);
    __data_end = .;
  } > data
  .bss (NOLOAD) : { . = ALIGN(16); *(.trace) *(.bss*) *(COMMON) } > data
  __ram_start = ORIGIN(data);
  __stack_top = ORIGIN(data) + LENGTH(data);
  ASSERT(__stack_top - (ADDR(.bss) + SIZEOF(.bss)) >= 16K, "no room for the stack")
}
