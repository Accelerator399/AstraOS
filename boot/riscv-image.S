// SPDX-License-Identifier: GPL-2.0-only

/* QEMU's ELF loader places this flat Image at its OpenSBI hand-off address. */
.section .text.boot, "ax", @progbits
.globl _start
_start:
.incbin CSCC_IMAGE
