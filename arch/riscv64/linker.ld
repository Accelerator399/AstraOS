OUTPUT_ARCH(riscv)
ENTRY(_start)

KERNEL_VBASE = 0xFFFFFFC000000000;
KERNEL_PBASE = 0x80200000;

SECTIONS
{
    /* Physical boot stub: VMA == LMA == 0x80200000 so OpenSBI jumps directly here */
    . = KERNEL_PBASE;
    _boot_start = .;

    .text.boot : AT(KERNEL_PBASE) {
        *(.text.boot)
    }

    . = ALIGN(4096);
    _boot_pgtbl = .;
    . += 4096;
    _boot_stack_bottom = .;
    . += 32768;
    _boot_stack_top = .;
    _boot_stack1_bottom = .;
    . += 32768;
    _boot_stack1_top = .;
    _boot_end = .;

    _boot_pgtbl_va      = KERNEL_VBASE + _boot_pgtbl;
    _boot_stack_top_va  = KERNEL_VBASE + _boot_stack_top;
    _boot_stack1_top_va = KERNEL_VBASE + _boot_stack1_top;

    /* High-half kernel: VMA = KERNEL_VBASE + PA */
    . = KERNEL_VBASE + _boot_end;
    _kernel_start = .;

    .text : AT(_boot_end) {
        *(.text .text.*)
    }

    . = ALIGN(4096);
    .rodata : AT(ADDR(.rodata) - KERNEL_VBASE) {
        *(.rodata .rodata.*)
        *(.srodata .srodata.*)
    }

    . = ALIGN(4096);
    .data : AT(ADDR(.data) - KERNEL_VBASE) {
        *(.data .data.*)
        *(.sdata .sdata.*)
    }

    . = ALIGN(4096);
    _bss_start = .;
    .bss : AT(ADDR(.bss) - KERNEL_VBASE) {
        *(.bss .bss.*)
        *(.sbss .sbss.*)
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
