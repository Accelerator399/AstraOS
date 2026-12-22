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

    /* Enable FPU (FS = Initial = 1 << 13) and persistent SUM (1 << 18) in sstatus */
    li      t0, (1 << 13) | (1 << 18)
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
    /* sp is now kernel_sp, sscratch holds user_sp.
     * Leaf-syscall fast path for getppid(173), getpid(172), gettid(178):
     * saves only t0 on miss; on hit avoids 31-reg trapframe, C dispatch, and sstatus write. */
    addi    sp, sp, -32
    sd      t0, 0(sp)
    addi    t0, a7, -173
    beqz    t0, _rv_fast_hit
    addi    t0, a7, -172
    beqz    t0, _rv_fast_hit
    addi    t0, a7, -178
    beqz    t0, _rv_fast_hit
    li      t0, 296
    bgeu    a7, t0, _rv_to_save_tf
    la      t0, g_fast_syscall_tbl
    add     t0, t0, a7
    lbu     t0, 0(t0)
    bnez    t0, _rv_fast_c
_rv_to_save_tf:
    ld      t0, 0(sp)
    addi    sp, sp, 32
    j       _save_tf

_rv_fast_c:
    sd      t1, 8(sp)
    sd      t2, 16(sp)
    /* Preserve fast-syscall tag (1 or 2) in t0 across checks */
    csrr    t1, scause
    addi    t1, t1, -8              /* scause == 8 (U-mode ecall, !irq) */
    bnez    t1, _rv_fast_bail
    la      t1, g_rt_timer_earliest_ns
    ld      t1, 0(t1)
    bnez    t1, _rv_fast_bail
    la      t1, g_current
    ld      t1, 0(t1)
    beqz    t1, _rv_fast_bail
    lwu     t2, 12(t1)              /* tracer_pid */
    bnez    t2, _rv_fast_bail
    ld      t2, 16(t1)              /* sig_pending */
    bnez    t2, _rv_fast_bail
    lwu     t2, 24(t1)              /* has_saved_sigmask | syscall_restart | need_resched | _hot_pad */
    bnez    t2, _rv_fast_bail

    li      t2, 2
    bne     t0, t2, _rv_fast_c_go
    /* Tag 2: fd0 vnode/pipe syscalls; bail cheaply if fd is socket/epoll/etc. */
    li      t2, 512                 /* MAX_FD */
    bgeu    a0, t2, _rv_fast_bail
    ld      t2, 64(t1)              /* cur->fdt */
    beqz    t2, _rv_fast_bail
    slli    t1, a0, 4               /* sizeof(fd_entry_t) == 16 */
    add     t2, t2, t1
    ld      t2, 0(t2)               /* fdt->entries[a0].file */
    beqz    t2, _rv_fast_bail
    lwu     t2, 0(t2)               /* file->type: FILE_TYPE_VNODE (0) or FILE_TYPE_PIPE (1) */
    li      t1, 2
    bgeu    t2, t1, _rv_fast_bail

_rv_fast_c_go:
    addi    sp, sp, -128            /* total 160B below kernel_sp; orig t0..t2 @ 128..144 */
    sd      ra,   0(sp)
    sd      a0,   8(sp)
    sd      a1,  16(sp)
    sd      a2,  24(sp)
    sd      a3,  32(sp)
    sd      a4,  40(sp)
    sd      a5,  48(sp)
    sd      a6,  56(sp)
    sd      a7,  64(sp)
    sd      t3,  72(sp)
    sd      t4,  80(sp)
    sd      t5,  88(sp)
    sd      t6,  96(sp)
    csrr    t0, sepc
    sd      t0, 104(sp)
    csrr    t0, sstatus
    sd      t0, 112(sp)
    /* Zero sscratch before entering C so nested page faults run as kernel traps */
    csrrw   t0, sscratch, zero
    sd      t0, 152(sp)             /* user_sp */

    call    fast_syscall_dispatch

    li      t0, -4
    srli    t0, t0, 1               /* FAST_SYSCALL_FALLBACK = 0x7FFFFFFFFFFFFFFE */
    beq     a0, t0, _rv_fast_c_fallback

    ld      t0, 104(sp)
    addi    t0, t0, 4
    csrw    sepc, t0
    /* Restore sstatus only if a nested kernel trap modified it (avoids QEMU TB exit) */
    ld      t0, 112(sp)
    csrr    t1, sstatus
    beq     t0, t1, 1f
    csrw    sstatus, t0
1:
    addi    t0, sp, 160
    csrw    sscratch, t0            /* restore sscratch = kernel_sp */
    ld      ra,   0(sp)
    ld      a1,  16(sp)
    ld      a2,  24(sp)
    ld      a3,  32(sp)
    ld      a4,  40(sp)
    ld      a5,  48(sp)
    ld      a6,  56(sp)
    ld      a7,  64(sp)
    ld      t3,  72(sp)
    ld      t4,  80(sp)
    ld      t5,  88(sp)
    ld      t6,  96(sp)
    ld      t0, 128(sp)
    ld      t1, 136(sp)
    ld      t2, 144(sp)
    ld      sp, 152(sp)             /* sp = user_sp */
    sret

_rv_fast_c_fallback:
    /* Build complete trapframe_t directly from saved fast frame (do NOT re-read
     * hardware sepc/sstatus/scause, which a nested page fault may have overwritten). */
    mv      t0, sp
    addi    sp, sp, -304
    sd      x3,   (3*8)(sp)
    sd      x4,   (4*8)(sp)
    sd      x8,   (8*8)(sp)
    sd      x9,   (9*8)(sp)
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

    ld      t1,   0(t0)
    sd      t1,   (1*8)(sp)         /* ra */
    ld      t1, 152(t0)
    sd      t1,   (2*8)(sp)         /* user_sp */
    ld      t1, 128(t0)
    sd      t1,   (5*8)(sp)         /* orig t0 */
    ld      t1, 136(t0)
    sd      t1,   (6*8)(sp)         /* orig t1 */
    ld      t1, 144(t0)
    sd      t1,   (7*8)(sp)         /* orig t2 */
    ld      t1,   8(t0)
    sd      t1,  (10*8)(sp)         /* a0 */
    ld      t1,  16(t0)
    sd      t1,  (11*8)(sp)         /* a1 */
    ld      t1,  24(t0)
    sd      t1,  (12*8)(sp)         /* a2 */
    ld      t1,  32(t0)
    sd      t1,  (13*8)(sp)         /* a3 */
    ld      t1,  40(t0)
    sd      t1,  (14*8)(sp)         /* a4 */
    ld      t1,  48(t0)
    sd      t1,  (15*8)(sp)         /* a5 */
    ld      t1,  56(t0)
    sd      t1,  (16*8)(sp)         /* a6 */
    ld      t1,  64(t0)
    sd      t1,  (17*8)(sp)         /* a7 */
    ld      t1,  72(t0)
    sd      t1,  (28*8)(sp)         /* t3 */
    ld      t1,  80(t0)
    sd      t1,  (29*8)(sp)         /* t4 */
    ld      t1,  88(t0)
    sd      t1,  (30*8)(sp)         /* t5 */
    ld      t1,  96(t0)
    sd      t1,  (31*8)(sp)         /* t6 */
    ld      t1, 104(t0)
    sd      t1,  (32*8)(sp)         /* sepc */
    ld      t1, 112(t0)
    sd      t1,  (33*8)(sp)         /* sstatus */
    li      t1, 8
    sd      t1,  (34*8)(sp)         /* scause = U-mode ecall */
    sd      zero,(35*8)(sp)         /* stval = 0 */
    addi    t1, t0, 160
    sd      t1,  (36*8)(sp)         /* tf->kernel_sp */

    mv      a0, sp
    call    rv_trap_handler
    j       rv_trap_ret

_rv_fast_hit:
    sd      t1, 8(sp)
    sd      t2, 16(sp)
    csrr    t0, scause
    addi    t0, t0, -8              /* scause == 8 (U-mode ecall, !irq) */
    bnez    t0, _rv_fast_bail
    la      t0, g_rt_timer_earliest_ns
    ld      t0, 0(t0)
    bnez    t0, _rv_fast_bail
    la      t0, g_current
    ld      t1, 0(t0)
    beqz    t1, _rv_fast_bail
    lwu     t2, 12(t1)              /* tracer_pid */
    bnez    t2, _rv_fast_bail
    ld      t2, 16(t1)              /* sig_pending */
    bnez    t2, _rv_fast_bail
    lwu     t2, 24(t1)              /* has_saved_sigmask | syscall_restart | need_resched | _hot_pad */
    bnez    t2, _rv_fast_bail

    addi    t0, a7, -173
    beqz    t0, 1f
    addi    t0, a7, -172
    beqz    t0, 2f
    lw      a0, 0(t1)               /* SYS_gettid -> pid (+0) */
    j       3f
1:
    lw      a0, 8(t1)               /* SYS_getppid -> ppid (+8) */
    j       3f
2:
    lw      a0, 4(t1)               /* SYS_getpid -> tgid (+4) */
3:
    csrr    t0, sepc
    addi    t0, t0, 4
    csrw    sepc, t0

    ld      t0, 0(sp)
    ld      t1, 8(sp)
    ld      t2, 16(sp)
    addi    sp, sp, 32
    csrrw   sp, sscratch, sp        /* sp = user_sp, sscratch = kernel_sp */
    sret

_rv_fast_bail:
    ld      t0, 0(sp)
    ld      t1, 8(sp)
    ld      t2, 16(sp)
    addi    sp, sp, 32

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
    /* Restore CSRs (skip sstatus write when unchanged to avoid QEMU write_mstatus TB exit) */
    ld      t0, (32*8)(sp)
    csrw    sepc, t0
    ld      t0, (33*8)(sp)
    csrr    t1, sstatus
    beq     t0, t1, 1f
    csrw    sstatus, t0
1:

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

/*
 * int arch_uaccess_copy(void *dst, const void *src, size_t len)
 * Pure leaf assembly user-memory copy with exception fixup (zero PT pre-walk!).
 * Uses only caller-saved registers (a0..a7, t0..t6) and strictly aligned 8B accesses.
 * Returns 0 on success, -14 (-EFAULT) on unrecoverable user page fault.
 */
.balign 1024
.global arch_uaccess_copy
arch_uaccess_copy:
    beqz    a2, .L_uac_zero
    la      t0, .L_uac_fault
    la      t1, g_uaccess_fixup_pc
    sd      t0, 0(t1)

    li      t2, 32
    bltu    a2, t2, .L_uac_small

    /* Align dst (a0) to 8 bytes */
    andi    t2, a0, 7
    beqz    t2, .L_uac_dst_aligned
    li      t3, 8
    sub     t2, t3, t2
    sub     a2, a2, t2
.L_uac_align_dst:
    lbu     t3, 0(a1)
    sb      t3, 0(a0)
    addi    a1, a1, 1
    addi    a0, a0, 1
    addi    t2, t2, -1
    bnez    t2, .L_uac_align_dst

.L_uac_dst_aligned:
    andi    t2, a1, 7
    bnez    t2, .L_uac_unaligned

    /* Both dst and src are 8-byte aligned */
    andi    t3, a2, -256
    beqz    t3, .L_uac_aligned_128_chk
    add     t5, a0, t3
    andi    a2, a2, 255
.L_uac_aligned_256:
    ld      t4,   0(a1)
    sd      t4,   0(a0)
    ld      t4,   8(a1)
    sd      t4,   8(a0)
    ld      t4,  16(a1)
    sd      t4,  16(a0)
    ld      t4,  24(a1)
    sd      t4,  24(a0)
    ld      t4,  32(a1)
    sd      t4,  32(a0)
    ld      t4,  40(a1)
    sd      t4,  40(a0)
    ld      t4,  48(a1)
    sd      t4,  48(a0)
    ld      t4,  56(a1)
    sd      t4,  56(a0)
    ld      t4,  64(a1)
    sd      t4,  64(a0)
    ld      t4,  72(a1)
    sd      t4,  72(a0)
    ld      t4,  80(a1)
    sd      t4,  80(a0)
    ld      t4,  88(a1)
    sd      t4,  88(a0)
    ld      t4,  96(a1)
    sd      t4,  96(a0)
    ld      t4, 104(a1)
    sd      t4, 104(a0)
    ld      t4, 112(a1)
    sd      t4, 112(a0)
    ld      t4, 120(a1)
    sd      t4, 120(a0)
    ld      t4, 128(a1)
    sd      t4, 128(a0)
    ld      t4, 136(a1)
    sd      t4, 136(a0)
    ld      t4, 144(a1)
    sd      t4, 144(a0)
    ld      t4, 152(a1)
    sd      t4, 152(a0)
    ld      t4, 160(a1)
    sd      t4, 160(a0)
    ld      t4, 168(a1)
    sd      t4, 168(a0)
    ld      t4, 176(a1)
    sd      t4, 176(a0)
    ld      t4, 184(a1)
    sd      t4, 184(a0)
    ld      t4, 192(a1)
    sd      t4, 192(a0)
    ld      t4, 200(a1)
    sd      t4, 200(a0)
    ld      t4, 208(a1)
    sd      t4, 208(a0)
    ld      t4, 216(a1)
    sd      t4, 216(a0)
    ld      t4, 224(a1)
    sd      t4, 224(a0)
    ld      t4, 232(a1)
    sd      t4, 232(a0)
    ld      t4, 240(a1)
    sd      t4, 240(a0)
    ld      t4, 248(a1)
    sd      t4, 248(a0)
    addi    a1, a1, 256
    addi    a0, a0, 256
    bne     a0, t5, .L_uac_aligned_256
    beqz    a2, .L_uac_ok

.L_uac_aligned_128_chk:
    andi    t3, a2, -128
    beqz    t3, .L_uac_aligned_8
    add     t5, a0, t3
    andi    a2, a2, 127
.L_uac_aligned_128:
    ld      t4,   0(a1)
    sd      t4,   0(a0)
    ld      t4,   8(a1)
    sd      t4,   8(a0)
    ld      t4,  16(a1)
    sd      t4,  16(a0)
    ld      t4,  24(a1)
    sd      t4,  24(a0)
    ld      t4,  32(a1)
    sd      t4,  32(a0)
    ld      t4,  40(a1)
    sd      t4,  40(a0)
    ld      t4,  48(a1)
    sd      t4,  48(a0)
    ld      t4,  56(a1)
    sd      t4,  56(a0)
    ld      t4,  64(a1)
    sd      t4,  64(a0)
    ld      t4,  72(a1)
    sd      t4,  72(a0)
    ld      t4,  80(a1)
    sd      t4,  80(a0)
    ld      t4,  88(a1)
    sd      t4,  88(a0)
    ld      t4,  96(a1)
    sd      t4,  96(a0)
    ld      t4, 104(a1)
    sd      t4, 104(a0)
    ld      t4, 112(a1)
    sd      t4, 112(a0)
    ld      t4, 120(a1)
    sd      t4, 120(a0)
    addi    a1, a1, 128
    addi    a0, a0, 128
    bne     a0, t5, .L_uac_aligned_128
    beqz    a2, .L_uac_ok

.L_uac_aligned_8:
    andi    t3, a2, -8
    beqz    t3, .L_uac_tail
    add     t5, a0, t3
    andi    a2, a2, 7
.L_uac_aligned_8_loop:
    ld      t4, 0(a1)
    sd      t4, 0(a0)
    addi    a1, a1, 8
    addi    a0, a0, 8
    bne     a0, t5, .L_uac_aligned_8_loop
    beqz    a2, .L_uac_ok
    j       .L_uac_tail

.L_uac_unaligned:
    /* dst is 8-byte aligned, mis = t2 in 1..7, a2 >= 25.
     * Load strictly aligned 8-byte words from s8 = a1 - mis.
     * Invariant: unread src == a5 - 8 + mis; lookahead never crosses src + a2. */
    slli    a3, t2, 3           /* shr = mis * 8 */
    li      t3, 64
    sub     a4, t3, a3          /* shl = 64 - mis * 8 */
    sub     a5, a1, t2          /* s8 (aligned) */
    ld      t4, 0(a5)           /* w0 */
    addi    a5, a5, 8

    li      t6, 40
    bltu    a2, t6, .L_uac_unaligned_8_chk
.L_uac_unaligned_32:
    ld      t5,  0(a5)
    srl     t0, t4, a3
    sll     t3, t5, a4
    or      t0, t0, t3
    sd      t0,  0(a0)
    ld      t4,  8(a5)
    srl     t0, t5, a3
    sll     t3, t4, a4
    or      t0, t0, t3
    sd      t0,  8(a0)
    ld      t5, 16(a5)
    srl     t0, t4, a3
    sll     t3, t5, a4
    or      t0, t0, t3
    sd      t0, 16(a0)
    ld      t4, 24(a5)
    srl     t0, t5, a3
    sll     t3, t4, a4
    or      t0, t0, t3
    sd      t0, 24(a0)
    addi    a5, a5, 32
    addi    a0, a0, 32
    addi    a2, a2, -32
    bgeu    a2, t6, .L_uac_unaligned_32

.L_uac_unaligned_8_chk:
    li      t6, 16
    bltu    a2, t6, .L_uac_unaligned_done
.L_uac_unaligned_8:
    ld      t5, 0(a5)
    srl     t0, t4, a3
    sll     t3, t5, a4
    or      t0, t0, t3
    sd      t0, 0(a0)
    mv      t4, t5
    addi    a5, a5, 8
    addi    a0, a0, 8
    addi    a2, a2, -8
    bgeu    a2, t6, .L_uac_unaligned_8

.L_uac_unaligned_done:
    add     a1, a5, t2
    addi    a1, a1, -8
    j       .L_uac_tail

.L_uac_small:
    li      t3, 4
    beq     a2, t3, .L_uac_4
    li      t3, 1
    beq     a2, t3, .L_uac_1
    or      t2, a0, a1
    andi    t2, t2, 7
    bnez    t2, .L_uac_tail
    li      t3, 8
    bltu    a2, t3, .L_uac_tail
.L_uac_small_8:
    ld      t4, 0(a1)
    sd      t4, 0(a0)
    addi    a1, a1, 8
    addi    a0, a0, 8
    addi    a2, a2, -8
    bgeu    a2, t3, .L_uac_small_8
    j       .L_uac_tail

.L_uac_1:
    lbu     t4, 0(a1)
    sb      t4, 0(a0)
    sd      zero, 0(t1)
    li      a0, 0
    ret

.L_uac_4:
    or      t2, a0, a1
    andi    t2, t2, 3
    bnez    t2, .L_uac_tail_loop
    lw      t4, 0(a1)
    sw      t4, 0(a0)
    sd      zero, 0(t1)
    li      a0, 0
    ret

.L_uac_tail:
    beqz    a2, .L_uac_ok
.L_uac_tail_loop:
    lbu     t4, 0(a1)
    sb      t4, 0(a0)
    addi    a1, a1, 1
    addi    a0, a0, 1
    addi    a2, a2, -1
    bnez    a2, .L_uac_tail_loop

.L_uac_ok:
    sd      zero, 0(t1)
.L_uac_zero:
    li      a0, 0
    ret

.L_uac_fault:
    la      t1, g_uaccess_fixup_pc
    sd      zero, 0(t1)
    li      a0, -14
    ret

/*
 * ssize_t arch_uaccess_strncpy(char *kdst, const char *usrc, size_t limit)
 * Copies bytes from user string until '\0' or limit bytes copied.
 * Returns length (>= 0) if '\0' found, -1 if limit reached without '\0', -14 (-EFAULT) on fault.
 */
.balign 128
.global arch_uaccess_strncpy
arch_uaccess_strncpy:
    beqz    a2, .L_uas_full
    la      t0, .L_uas_fault
    la      t1, g_uaccess_fixup_pc
    sd      t0, 0(t1)
    li      a3, 0
    li      t3, 0x0101010101010101
    slli    t4, t3, 7
.L_uas_swar:
    addi    t2, a3, 8
    bgtu    t2, a2, .L_uas_tail_chk
    slli    t2, a1, 52
    srli    t2, t2, 52
    li      t5, 4088
    bgtu    t2, t5, .L_uas_tail_chk
    ld      t2, 0(a1)
    sub     t5, t2, t3
    not     t6, t2
    and     t5, t5, t6
    and     t5, t5, t4
    bnez    t5, .L_uas_loop
    sd      t2, 0(a0)
    addi    a1, a1, 8
    addi    a0, a0, 8
    addi    a3, a3, 8
    j       .L_uas_swar
.L_uas_tail_chk:
    bgeu    a3, a2, .L_uas_clr_full
.L_uas_loop:
    lbu     t2, 0(a1)
    sb      t2, 0(a0)
    beqz    t2, .L_uas_nul
    addi    a1, a1, 1
    addi    a0, a0, 1
    addi    a3, a3, 1
    bltu    a3, a2, .L_uas_loop
.L_uas_clr_full:
    sd      zero, 0(t1)
.L_uas_full:
    li      a0, -1
    ret
.L_uas_nul:
    sd      zero, 0(t1)
    mv      a0, a3
    ret
.L_uas_fault:
    la      t1, g_uaccess_fixup_pc
    sd      zero, 0(t1)
    li      a0, -14
    ret

/* Boot-time Zicboz (cbo.zero 0(a0)) probe: returns 1 if supported, 0 on illegal insn */
.balign 64
.global rv_probe_cboz
rv_probe_cboz:
    la      t0, .L_probe_cboz_fail
    la      t1, g_uaccess_fixup_pc
    sd      t0, 0(t1)
    .word   0x0045200f              /* cbo.zero 0(a0) */
    sd      zero, 0(t1)
    li      a0, 1
    ret
.L_probe_cboz_fail:
    li      a0, 0
    ret

/* Boot-time Sstc (stimecmp CSR 0x14D) probe: returns 1 if readable/writable, 0 otherwise */
.balign 64
.global rv_probe_sstc
rv_probe_sstc:
    la      t0, .L_probe_sstc_fail
    la      t1, g_uaccess_fixup_pc
    sd      t0, 0(t1)
    csrw    0x14d, a0               /* stimecmp */
    csrr    t2, 0x14d
    sd      zero, 0(t1)
    xor     t2, t2, a0
    seqz    a0, t2
    ret
.L_probe_sstc_fail:
    li      a0, 0
    ret

/* Fast 4 KiB page zeroing: 64-byte cbo.zero when Zicboz is present, else 128B sd loop */
.balign 256
.global arch_zero_page
arch_zero_page:
    la      t0, g_rv_has_cboz
    lwu     t0, 0(t0)
    beqz    t0, .L_rv_zp_scalar
    li      t1, 4096
    add     t1, a0, t1
.L_rv_zp_cboz:
    .word   0x0045200f              /* cbo.zero 0(a0) */
    addi    a0, a0, 64
    .word   0x0045200f
    addi    a0, a0, 64
    .word   0x0045200f
    addi    a0, a0, 64
    .word   0x0045200f
    addi    a0, a0, 64
    .word   0x0045200f
    addi    a0, a0, 64
    .word   0x0045200f
    addi    a0, a0, 64
    .word   0x0045200f
    addi    a0, a0, 64
    .word   0x0045200f
    addi    a0, a0, 64
    bne     a0, t1, .L_rv_zp_cboz
    ret

.L_rv_zp_scalar:
    li      t1, 4096
    add     t1, a0, t1
.L_rv_zp_sd128:
    sd      zero,   0(a0)
    sd      zero,   8(a0)
    sd      zero,  16(a0)
    sd      zero,  24(a0)
    sd      zero,  32(a0)
    sd      zero,  40(a0)
    sd      zero,  48(a0)
    sd      zero,  56(a0)
    sd      zero,  64(a0)
    sd      zero,  72(a0)
    sd      zero,  80(a0)
    sd      zero,  88(a0)
    sd      zero,  96(a0)
    sd      zero, 104(a0)
    sd      zero, 112(a0)
    sd      zero, 120(a0)
    addi    a0, a0, 128
    bne     a0, t1, .L_rv_zp_sd128
    ret

.balign 64
.global arch_copy_page
arch_copy_page:
    li      a2, 4096
    j       memcpy

/*
 * int arch_uaccess_is_zero(const void *src, size_t len)
 * Returns: 1 if [src, src+len) is all zero, 0 if any non-zero byte, -1 on fault.
 */
.balign 64
.global arch_uaccess_is_zero
arch_uaccess_is_zero:
    beqz    a1, .L_uaz_true_nofix
    la      t0, .L_uaz_fault
    la      t1, g_uaccess_fixup_pc
    sd      t0, 0(t1)

    /* Align src to 8 bytes */
    andi    t2, a0, 7
    beqz    t2, .L_uaz_aligned
    li      t3, 8
    sub     t2, t3, t2
    bltu    a1, t2, .L_uaz_tail1
    sub     a1, a1, t2
.L_uaz_align:
    lbu     t3, 0(a0)
    bnez    t3, .L_uaz_false
    addi    a0, a0, 1
    addi    t2, t2, -1
    bnez    t2, .L_uaz_align

.L_uaz_aligned:
    li      t2, 128
    bltu    a1, t2, .L_uaz_loop64_chk
    /* Quick 1st-word early exit for non-zero buffers */
    ld      t0, 0(a0)
    bnez    t0, .L_uaz_false
    andi    t3, a1, -128
    add     t5, a0, t3
    andi    a1, a1, 127
.L_uaz_loop128:
    ld      t0,   0(a0)
    ld      t2,   8(a0)
    or      t0, t0, t2
    ld      t2,  16(a0)
    or      t0, t0, t2
    ld      t2,  24(a0)
    or      t0, t0, t2
    ld      t2,  32(a0)
    or      t0, t0, t2
    ld      t2,  40(a0)
    or      t0, t0, t2
    ld      t2,  48(a0)
    or      t0, t0, t2
    ld      t2,  56(a0)
    or      t0, t0, t2
    ld      t2,  64(a0)
    or      t0, t0, t2
    ld      t2,  72(a0)
    or      t0, t0, t2
    ld      t2,  80(a0)
    or      t0, t0, t2
    ld      t2,  88(a0)
    or      t0, t0, t2
    ld      t2,  96(a0)
    or      t0, t0, t2
    ld      t2, 104(a0)
    or      t0, t0, t2
    ld      t2, 112(a0)
    or      t0, t0, t2
    ld      t2, 120(a0)
    or      t0, t0, t2
    bnez    t0, .L_uaz_false
    addi    a0, a0, 128
    bne     a0, t5, .L_uaz_loop128

.L_uaz_loop64_chk:
    li      t2, 64
    bltu    a1, t2, .L_uaz_tail8
    ld      t0,  0(a0)
    ld      t2,  8(a0)
    or      t0, t0, t2
    ld      t2, 16(a0)
    or      t0, t0, t2
    ld      t2, 24(a0)
    or      t0, t0, t2
    ld      t2, 32(a0)
    or      t0, t0, t2
    ld      t2, 40(a0)
    or      t0, t0, t2
    ld      t2, 48(a0)
    or      t0, t0, t2
    ld      t2, 56(a0)
    or      t0, t0, t2
    bnez    t0, .L_uaz_false
    addi    a0, a0, 64
    addi    a1, a1, -64

.L_uaz_tail8:
    li      t2, 8
    bltu    a1, t2, .L_uaz_tail1
    ld      t0, 0(a0)
    bnez    t0, .L_uaz_false
    addi    a0, a0, 8
    addi    a1, a1, -8
    j       .L_uaz_tail8

.L_uaz_tail1:
    beqz    a1, .L_uaz_true
    lbu     t0, 0(a0)
    bnez    t0, .L_uaz_false
    addi    a0, a0, 1
    addi    a1, a1, -1
    bnez    a1, .L_uaz_tail1

.L_uaz_true:
    sd      zero, 0(t1)
.L_uaz_true_nofix:
    li      a0, 1
    ret
.L_uaz_false:
    sd      zero, 0(t1)
    li      a0, 0
    ret
.L_uaz_fault:
    li      a0, -1
    ret
