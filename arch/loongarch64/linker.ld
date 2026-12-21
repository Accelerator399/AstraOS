OUTPUT_ARCH(loongarch)
ENTRY(_start)

KERNEL_VBASE = 0x9000000000000000;
KERNEL_PBASE = 0x00200000;

SECTIONS
{
    /* Physical boot stub: VMA == LMA == 0x00200000 so QEMU jumps directly here in DA mode */
    . = KERNEL_PBASE;
    _boot_start = .;

    .text.boot : AT(KERNEL_PBASE) {
        *(.text.boot)
    }

    . = ALIGN(4096);
    _tlb_refill_pa = .;
    .text.tlb_refill : AT(_tlb_refill_pa) {
        *(.text.tlb_refill)
    }

    . = ALIGN(4096);
    _zero_pt_pa = .;
    . += 4096;

    _boot_stack_bottom = .;
    . += 32768;
    _boot_stack_top = .;
    _boot_stack1_bottom = .;
    . += 32768;
    _boot_stack1_top = .;
    _boot_end = .;

    /* High-half DMW1 kernel: VMA = 0x9000000000000000 + PA */
    . = KERNEL_VBASE + _boot_end;
    _kernel_start = .;

    .text : AT(_boot_end) {
        *(.text .text.*)
    }

    . = ALIGN(4096);
    .rodata : AT(ADDR(.rodata) - KERNEL_VBASE) {
        *(.rodata .rodata.*)
    }

    . = ALIGN(4096);
    .data : AT(ADDR(.data) - KERNEL_VBASE) {
        *(.data .data.*)
    }

    . = ALIGN(4096);
    _bss_start = .;
    .bss : AT(ADDR(.bss) - KERNEL_VBASE) {
        *(.bss .bss.*)
        *(COMMON)
    }
    . = ALIGN(4096);
    _bss_end = .;
    _kernel_end = .;
    _kernel_end_pa = _kernel_end - KERNEL_VBASE;

    /DISCARD/ : {
        *(.comment)
        *(.note.*)
        *(.eh_frame*)
    }
}
