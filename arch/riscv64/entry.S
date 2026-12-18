.section .text.boot, "ax"
.global _start
_start:
    /* First hart to arrive boots (OpenSBI v1.5+ HSM picks any boot hart); park any others */
    la      t0, _boot_claimed
    li      t1, 1
    amoswap.w.aq t2, t1, (t0)
    bnez    t2, _park_hart

    /* Save boot hartid (a0) and FDT pointer (a1) in s0, s1 */
    mv      s0, a0
    mv      s1, a1

    /* Clear boot_pgtbl (4096 bytes at physical _boot_pgtbl) */
    la      t0, _boot_pgtbl
    li      t1, 512
1:
    sd      zero, 0(t0)
    addi    t0, t0, 8
    addi    t1, t1, -1
    bnez    t1, 1b

    /* Populate 1 GiB Sv39 megapages in _boot_pgtbl:
     * PTE flags: V=1 R=2 W=4 X=8 A=64 D=128 => 0xCF
     */
    la      t0, _boot_pgtbl
    li      t2, 0xCF

    /* L2[2]   -> PA 0x80000000 (temporary identity map for boot transition) */
    li      t1, (0x80000000 >> 12) << 10
    or      t1, t1, t2
    sd      t1, (2 * 8)(t0)

    /* L2[256..259] at offset 2048 (t3 = _boot_pgtbl + 2048) */
    li      t3, 2048
    add     t3, t0, t3

    /* L2[256] -> PA 0x00000000 (MMIO: 0xFFFFFFC000000000..0xFFFFFFC03FFFFFFF, RW no-X: 0xC7) */
    li      t1, 0xC7
    sd      t1, 0(t3)

    /* L2[257] -> PA 0x40000000 (PCI MMIO window, RW: 0xC7) */
    li      t1, ((0x40000000 >> 12) << 10) | 0xC7
    sd      t1, 8(t3)

    /* L2[258] -> PA 0x80000000 (RAM 1 GiB: 0xFFFFFFC080000000..0xFFFFFFC0BFFFFFFF, RWX: 0xCF) */
    li      t1, (0x80000000 >> 12) << 10
    or      t1, t1, t2
    sd      t1, 16(t3)

    /* L2[259] -> PA 0xC0000000 (extra RAM if present, RWX: 0xCF) */
    li      t1, (0xC0000000 >> 12) << 10
    or      t1, t1, t2
    sd      t1, 24(t3)

    /* Enable Sv39 paging: satp = (8 << 60) | (_boot_pgtbl >> 12) */
    srli    t0, t0, 12
    li      t1, 8
    slli    t1, t1, 60
    or      t0, t0, t1
    csrw    satp, t0
    sfence.vma zero, zero

    /* Jump to high-half virtual address _start_high via 64-bit literal */
    ld      t0, _start_high_ptr
    jr      t0

.align 3
_start_high_ptr:
    .dword  _start_high

.align 2
_boot_claimed:
    .word   0

_park_hart:
    wfi
    j       _park_hart

.section .text
.global _start_high
_start_high:
    /* Set up high-half boot stack */
    la      sp, _boot_stack_top_va

    /* Clear identity mapping L2[2] now that we are in high-half */
    la      t1, _boot_pgtbl_va
    sd      zero, (2 * 8)(t1)
    sfence.vma zero, zero

    /* Zero BSS */
    la      t0, _bss_start
    la      t1, _bss_end
2:
    bgeu    t0, t1, 3f
    sd      zero, 0(t0)
    addi    t0, t0, 8
    j       2b
3:
    /* Clear sscratch (0 means currently in kernel mode) */
    csrw    sscratch, zero

    /* Enable FPU in sstatus (FS = Initial = 1 << 13) */
    li      t0, (1 << 13)
    csrs    sstatus, t0

    /* Call C entry kmain(hartid, fdt_pa) */
    mv      a0, s0
    mv      a1, s1
    call    kmain

    /* Should never return */
4:
    wfi
    j       4b

/*
 * Trap vector: handles both user-mode traps and kernel-mode traps.
 * Convention:
 *   When in U-mode, sscratch holds the top of the current task's kernel stack.
 *   When in S-mode, sscratch is 0.
 */
.align 4
.global rv_trap_vector
rv_trap_vector:
    csrrw   sp, sscratch, sp
    bnez    sp, _from_user
    /* Trap came from S-mode: restore kernel sp and leave sscratch = 0 */
    csrrw   sp, sscratch, sp
    j       _save_tf

_from_user:
    /* sp is now kernel_sp, sscratch holds user_sp */

_save_tf:
    /* Allocate trapframe_t (37 * 8 = 296 bytes, align to 16 => 304 bytes) */
    addi    sp, sp, -304

    sd      x1,   (1*8)(sp)
    /* x2 (sp) saved below */
    sd      x3,   (3*8)(sp)
    sd      x4,   (4*8)(sp)
    sd      x5,   (5*8)(sp)
    sd      x6,   (6*8)(sp)
    sd      x7,   (7*8)(sp)
    sd      x8,   (8*8)(sp)
    sd      x9,   (9*8)(sp)
    sd      x10, (10*8)(sp)
    sd      x11, (11*8)(sp)
    sd      x12, (12*8)(sp)
    sd      x13, (13*8)(sp)
    sd      x14, (14*8)(sp)
    sd      x15, (15*8)(sp)
    sd      x16, (16*8)(sp)
    sd      x17, (17*8)(sp)
    sd      x18, (18*8)(sp)
    sd      x19, (19*8)(sp)
    sd      x20, (20*8)(sp)
    sd      x21, (21*8)(sp)
    sd      x22, (22*8)(sp)
    sd      x23, (23*8)(sp)
    sd      x24, (24*8)(sp)
    sd      x25, (25*8)(sp)
    sd      x26, (26*8)(sp)
    sd      x27, (27*8)(sp)
    sd      x28, (28*8)(sp)
    sd      x29, (29*8)(sp)
    sd      x30, (30*8)(sp)
    sd      x31, (31*8)(sp)

    /* Determine original sp: if sscratch != 0, it's user_sp; else kernel sp + 304 */
    csrrw   t0, sscratch, zero   /* t0 = saved user_sp (or 0 if S-mode), sscratch = 0 */
    bnez    t0, 1f
    addi    t0, sp, 304
1:
    sd      t0, (2*8)(sp)        /* tf->regs[2] = original sp */

    csrr    t0, sepc
    sd      t0, (32*8)(sp)
    csrr    t0, sstatus
    sd      t0, (33*8)(sp)
    csrr    t0, scause
    sd      t0, (34*8)(sp)
    csrr    t0, stval
    sd      t0, (35*8)(sp)
    addi    t0, sp, 304
    sd      t0, (36*8)(sp)       /* tf->kernel_sp */

    mv      a0, sp
    call    rv_trap_handler

    /* Fall through to restore trapframe */
.global rv_trap_ret
rv_trap_ret:
    /* Restore CSRs */
    ld      t0, (32*8)(sp)
    csrw    sepc, t0
    ld      t0, (33*8)(sp)
    csrw    sstatus, t0

    /* If returning to U-mode (SPP == 0), set sscratch = tf->kernel_sp */
    andi    t1, t0, (1 << 8)
    bnez    t1, _ret_to_kernel
    ld      t0, (36*8)(sp)
    csrw    sscratch, t0
    j       _restore_regs

_ret_to_kernel:
    csrw    sscratch, zero

_restore_regs:
    ld      x1,   (1*8)(sp)
    ld      x3,   (3*8)(sp)
    ld      x4,   (4*8)(sp)
    ld      x5,   (5*8)(sp)
    ld      x6,   (6*8)(sp)
    ld      x7,   (7*8)(sp)
    ld      x8,   (8*8)(sp)
    ld      x9,   (9*8)(sp)
    ld      x10, (10*8)(sp)
    ld      x11, (11*8)(sp)
    ld      x12, (12*8)(sp)
    ld      x13, (13*8)(sp)
    ld      x14, (14*8)(sp)
    ld      x15, (15*8)(sp)
    ld      x16, (16*8)(sp)
    ld      x17, (17*8)(sp)
    ld      x18, (18*8)(sp)
    ld      x19, (19*8)(sp)
    ld      x20, (20*8)(sp)
    ld      x21, (21*8)(sp)
    ld      x22, (22*8)(sp)
    ld      x23, (23*8)(sp)
    ld      x24, (24*8)(sp)
    ld      x25, (25*8)(sp)
    ld      x26, (26*8)(sp)
    ld      x27, (27*8)(sp)
    ld      x28, (28*8)(sp)
    ld      x29, (29*8)(sp)
    ld      x30, (30*8)(sp)
    ld      x31, (31*8)(sp)
    ld      x2,   (2*8)(sp)
    sret

/* void arch_return_to_user(trapframe_t *tf) */
.global arch_return_to_user
arch_return_to_user:
    mv      sp, a0
    j       rv_trap_ret

/* void arch_context_switch(context_t *old_ctx, context_t *new_ctx) */
.global arch_context_switch
arch_context_switch:
    sd      ra,  (0*8)(a0)
    sd      sp,  (1*8)(a0)
    sd      s0,  (2*8)(a0)
    sd      s1,  (3*8)(a0)
    sd      s2,  (4*8)(a0)
    sd      s3,  (5*8)(a0)
    sd      s4,  (6*8)(a0)
    sd      s5,  (7*8)(a0)
    sd      s6,  (8*8)(a0)
    sd      s7,  (9*8)(a0)
    sd      s8,  (10*8)(a0)
    sd      s9,  (11*8)(a0)
    sd      s10, (12*8)(a0)
    sd      s11, (13*8)(a0)

    ld      ra,  (0*8)(a1)
    ld      sp,  (1*8)(a1)
    ld      s0,  (2*8)(a1)
    ld      s1,  (3*8)(a1)
    ld      s2,  (4*8)(a1)
    ld      s3,  (5*8)(a1)
    ld      s4,  (6*8)(a1)
    ld      s5,  (7*8)(a1)
    ld      s6,  (8*8)(a1)
    ld      s7,  (9*8)(a1)
    ld      s8,  (10*8)(a1)
    ld      s9,  (11*8)(a1)
    ld      s10, (12*8)(a1)
    ld      s11, (13*8)(a1)
    ret

/* void arch_fpu_save(uint64_t state[34]) */
.global arch_fpu_save
arch_fpu_save:
    li      t0, (1 << 13)
    csrs    sstatus, t0
    fsd     f0,   (0*8)(a0)
    fsd     f1,   (1*8)(a0)
    fsd     f2,   (2*8)(a0)
    fsd     f3,   (3*8)(a0)
    fsd     f4,   (4*8)(a0)
    fsd     f5,   (5*8)(a0)
    fsd     f6,   (6*8)(a0)
    fsd     f7,   (7*8)(a0)
    fsd     f8,   (8*8)(a0)
    fsd     f9,   (9*8)(a0)
    fsd     f10, (10*8)(a0)
    fsd     f11, (11*8)(a0)
    fsd     f12, (12*8)(a0)
    fsd     f13, (13*8)(a0)
    fsd     f14, (14*8)(a0)
    fsd     f15, (15*8)(a0)
    fsd     f16, (16*8)(a0)
    fsd     f17, (17*8)(a0)
    fsd     f18, (18*8)(a0)
    fsd     f19, (19*8)(a0)
    fsd     f20, (20*8)(a0)
    fsd     f21, (21*8)(a0)
    fsd     f22, (22*8)(a0)
    fsd     f23, (23*8)(a0)
    fsd     f24, (24*8)(a0)
    fsd     f25, (25*8)(a0)
    fsd     f26, (26*8)(a0)
    fsd     f27, (27*8)(a0)
    fsd     f28, (28*8)(a0)
    fsd     f29, (29*8)(a0)
    fsd     f30, (30*8)(a0)
    fsd     f31, (31*8)(a0)
    frcsr   t0
    sd      t0,  (32*8)(a0)
    ret

/* void arch_fpu_restore(const uint64_t state[34]) */
.global arch_fpu_restore
arch_fpu_restore:
    li      t0, (1 << 13)
    csrs    sstatus, t0
    fld     f0,   (0*8)(a0)
    fld     f1,   (1*8)(a0)
    fld     f2,   (2*8)(a0)
    fld     f3,   (3*8)(a0)
    fld     f4,   (4*8)(a0)
    fld     f5,   (5*8)(a0)
    fld     f6,   (6*8)(a0)
    fld     f7,   (7*8)(a0)
    fld     f8,   (8*8)(a0)
    fld     f9,   (9*8)(a0)
    fld     f10, (10*8)(a0)
    fld     f11, (11*8)(a0)
    fld     f12, (12*8)(a0)
    fld     f13, (13*8)(a0)
    fld     f14, (14*8)(a0)
    fld     f15, (15*8)(a0)
    fld     f16, (16*8)(a0)
    fld     f17, (17*8)(a0)
    fld     f18, (18*8)(a0)
    fld     f19, (19*8)(a0)
    fld     f20, (20*8)(a0)
    fld     f21, (21*8)(a0)
    fld     f22, (22*8)(a0)
    fld     f23, (23*8)(a0)
    fld     f24, (24*8)(a0)
    fld     f25, (25*8)(a0)
    fld     f26, (26*8)(a0)
    fld     f27, (27*8)(a0)
    fld     f28, (28*8)(a0)
    fld     f29, (29*8)(a0)
    fld     f30, (30*8)(a0)
    fld     f31, (31*8)(a0)
    ld      t0,  (32*8)(a0)
    fscsr   t0
    ret
