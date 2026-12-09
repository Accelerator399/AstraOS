/* SPDX-License-Identifier: GPL-2.0-only */
OUTPUT_ARCH(riscv)
ENTRY(_start)

PHDRS
{
    image PT_LOAD FLAGS(7);
}

SECTIONS
{
    . = 0x80200000;
    .text : { KEEP(*(.text.boot)) } :image
    /DISCARD/ : { *(.note*) *(.riscv.attributes) }
}
