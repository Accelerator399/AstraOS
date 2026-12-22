.equ CSR_CRMD,      0x0
.equ CSR_PRMD,      0x1
.equ CSR_EUEN,      0x2
.equ CSR_ECFG,      0x4
.equ CSR_ESTAT,     0x5
.equ CSR_ERA,       0x6
.equ CSR_BADV,      0x7
.equ CSR_EENTRY,    0xc
.equ CSR_ASID,      0x18
.equ CSR_PGDL,      0x19
.equ CSR_PGDH,      0x1a
.equ CSR_PGD,       0x1b
.equ CSR_PWCL,      0x1c
.equ CSR_PWCH,      0x1d
.equ CSR_STLBPS,    0x1e
.equ CSR_SAVE0,     0x30
.equ CSR_TLBRENTRY, 0x88
.equ CSR_TLBRSAVE,  0x8b
.equ CSR_TLBREHI,   0x8e
.equ CSR_DMW0,      0x180
.equ CSR_DMW1,      0x181
.equ CSR_DMW2,      0x182

.section .text.boot, "ax"
.global _start
_start:
    /* Only CPU 0 boots; park other CPUs */
    csrrd   $t0, 0x20           /* CSR_CPUID */
    andi    $t0, $t0, 0x1ff
    bnez    $t0, _park_cpu

    /* Configure DMW0 (0x8000... uncached MMIO, PLV0) */
    li.d    $t0, 0x8000000000000001
    csrwr   $t0, CSR_DMW0

    /* Configure DMW1 (0x9000... cached RAM, PLV0) */
    li.d    $t0, 0x9000000000000011
    csrwr   $t0, CSR_DMW1

    /* Temporary DMW2 (0x0000... cached, PLV0) during DA->PG switch */
    li.d    $t0, 0x0000000000000011
    csrwr   $t0, CSR_DMW2

    /* Zero _zero_pt_pa page (4096 bytes) */
    la.local $t0, _zero_pt_pa
    li.d    $t1, 512
1:
    st.d    $zero, $t0, 0
    addi.d  $t0, $t0, 8
    addi.d  $t1, $t1, -1
    bnez    $t1, 1b

    /* Configure 3-level 4 KiB page walker (9+9+9+12 = 39-bit VA, 8-byte PTE):
     * PWCL = (12) | (9 << 5) | (21 << 10) | (9 << 15) | (30 << 20) | (9 << 25) = 0x13E4D52C
     */
    li.w    $t0, 0x13E4D52C
    csrwr   $t0, CSR_PWCL
    move    $t0, $zero
    csrwr   $t0, CSR_PWCH

    /* STLBPS = 12 (4 KiB), TLBREHI.PS = 12 */
    li.w    $t0, 12
    csrwr   $t0, CSR_STLBPS
    li.w    $t0, 12
    csrwr   $t0, CSR_TLBREHI

    /* ASID = 0, PGDL = _zero_pt_pa, PGDH = _zero_pt_pa */
    move    $t0, $zero
    csrwr   $t0, CSR_ASID
    la.local $t0, _zero_pt_pa
    csrwr   $t0, CSR_PGDL
    la.local $t0, _zero_pt_pa
    csrwr   $t0, CSR_PGDH

    /* Set TLBRENTRY to physical address of la_tlb_refill */
    la.local $t0, la_tlb_refill
    csrwr   $t0, CSR_TLBRENTRY

    /* Flush all TLB entries */
    invtlb  0x0, $zero, $zero

    /* Enable Paging in CRMD: PG=1 (bit 4), DA=0 (bit 3), IE=0, PLV=0, DATF=1, DATM=1 => 0xB0 */
    li.w    $t0, 0xb0
    csrwr   $t0, CSR_CRMD

    /* Jump to high-half DMW1 address _start_high */
    la.abs  $t0, _start_high
    jirl    $zero, $t0, 0

_park_cpu:
    idle    0
    b       _park_cpu

/*
 * Hardware-assisted 3-level TLB Refill Handler (executes in DA=1 physical mode!)
 * Must be 4 KiB aligned at physical _tlb_refill_pa.
 * Note: lddir/ldpte require TLB page-table pointers with clear low bits,
 * and csrwr $t0, CSR_TLBRSAVE saves $t0; also preserve $t1!
 */
.section .text.tlb_refill, "ax"
.balign 4096
.global la_tlb_refill
la_tlb_refill:
    csrwr   $t0, CSR_TLBRSAVE
    csrrd   $t0, CSR_PGD
    beqz    $t0, _tlb_empty
    lddir   $t0, $t0, 2         /* L2 -> L1 PA */
    beqz    $t0, _tlb_empty
    lddir   $t0, $t0, 1         /* L1 -> L0 (PT) PA */
    beqz    $t0, _tlb_empty
    ldpte   $t0, 0
    ldpte   $t0, 1
    tlbfill
    csrrd   $t0, CSR_TLBRSAVE
    ertn
_tlb_empty:
    la.local $t0, _zero_pt_pa
    ldpte   $t0, 0
    ldpte   $t0, 1
    tlbfill
    csrrd   $t0, CSR_TLBRSAVE
    ertn

.section .text
.global _start_high
_start_high:
    /* Clear temporary DMW2 so low VA [0..0x3FFFFFFFFF] uses PGDL paging! */
    move    $t0, $zero
    csrwr   $t0, CSR_DMW2
    invtlb  0x0, $zero, $zero

    /* Set up high-half boot stack */
    la.abs  $sp, _boot_stack_top
    li.d    $t0, 0x9000000000000000
    or      $sp, $sp, $t0

    /* Zero BSS */
    la.abs  $t0, _bss_start
    la.abs  $t1, _bss_end
2:
    bgeu    $t0, $t1, 3f
    st.d    $zero, $t0, 0
    addi.d  $t0, $t0, 8
    b       2b
3:
    /* Clear SAVE0 (0 means currently in kernel mode) */
    move    $t0, $zero
    csrwr   $t0, CSR_SAVE0

    /* Enable FPU (CSR_EUEN.FPE = 1) */
    li.w    $t0, 1
    csrwr   $t0, CSR_EUEN

    /* Call C entry kmain(0, 0) */
    move    $a0, $zero
    move    $a1, $zero
    bl      kmain

4:
    idle    0
    b       4b

/*
 * General Exception / Interrupt / Syscall Entry Vector (4 KiB aligned)
 * SAVE0 holds kernel_sp while in U-mode (PLV3), or 0 while in kernel mode (PLV0).
 */
.balign 4096
.global la_trap_vector
la_trap_vector:
    csrwr   $sp, CSR_SAVE0
    bnez    $sp, _la_from_user
    /* Trap from kernel mode: restore sp, leave SAVE0 = 0 */
    csrwr   $sp, CSR_SAVE0
    b       _la_save_tf

_la_from_user:
    /* $sp is now kernel_sp, SAVE0 holds user_sp.
     * Leaf-syscall fast path for getppid(173), getpid(172), gettid(178):
     * saves only $t0 on miss; on hit avoids 31-reg trapframe, C dispatch, and PRMD write. */
    addi.d  $sp, $sp, -32
    st.d    $t0, $sp, 0
    addi.d  $t0, $a7, -173
    beqz    $t0, _la_fast_hit
    addi.d  $t0, $a7, -172
    beqz    $t0, _la_fast_hit
    addi.d  $t0, $a7, -178
    beqz    $t0, _la_fast_hit
    li.w    $t0, 296
    bgeu    $a7, $t0, _la_to_save_tf
    la.local $t0, g_fast_syscall_tbl
    add.d   $t0, $t0, $a7
    ld.bu   $t0, $t0, 0
    bnez    $t0, _la_fast_c
_la_to_save_tf:
    ld.d    $t0, $sp, 0
    addi.d  $sp, $sp, 32
    b       _la_save_tf

_la_fast_c:
    st.d    $t1, $sp, 8
    st.d    $t2, $sp, 16
    /* Preserve fast-syscall tag (1 or 2) in $t0 across checks */
    csrrd   $t1, CSR_ESTAT
    srli.d  $t1, $t1, 16
    andi    $t1, $t1, 0x3f
    addi.d  $t1, $t1, -0xb          /* Ecode == 0xB (SYSCALL) */
    bnez    $t1, _la_fast_bail
    la.local $t1, g_rt_timer_earliest_ns
    ld.d    $t1, $t1, 0
    bnez    $t1, _la_fast_bail
    la.local $t1, g_current
    ld.d    $t1, $t1, 0
    beqz    $t1, _la_fast_bail
    ld.wu   $t2, $t1, 12            /* tracer_pid */
    bnez    $t2, _la_fast_bail
    ld.d    $t2, $t1, 16            /* sig_pending */
    bnez    $t2, _la_fast_bail
    ld.wu   $t2, $t1, 24            /* has_saved_sigmask | syscall_restart | need_resched | _hot_pad */
    bnez    $t2, _la_fast_bail

    li.w    $t2, 2
    bne     $t0, $t2, _la_fast_c_go
    /* Tag 2: fd0 vnode/pipe syscalls; bail cheaply if fd is socket/epoll/etc. */
    li.w    $t2, 512                /* MAX_FD */
    bgeu    $a0, $t2, _la_fast_bail
    ld.d    $t2, $t1, 64            /* cur->fdt */
    beqz    $t2, _la_fast_bail
    slli.d  $t1, $a0, 4             /* sizeof(fd_entry_t) == 16 */
    add.d   $t2, $t2, $t1
    ld.d    $t2, $t2, 0             /* fdt->entries[$a0].file */
    beqz    $t2, _la_fast_bail
    ld.wu   $t2, $t2, 0             /* file->type: FILE_TYPE_VNODE (0) or FILE_TYPE_PIPE (1) */
    li.w    $t1, 2
    bgeu    $t2, $t1, _la_fast_bail

_la_fast_c_go:
    addi.d  $sp, $sp, -144          /* total 176B below kernel_sp; orig $t0..$t2 @ 144..160 */
    st.d    $ra, $sp,   0
    st.d    $a0, $sp,   8
    st.d    $a1, $sp,  16
    st.d    $a2, $sp,  24
    st.d    $a3, $sp,  32
    st.d    $a4, $sp,  40
    st.d    $a5, $sp,  48
    st.d    $a6, $sp,  56
    st.d    $a7, $sp,  64
    st.d    $t3, $sp,  72
    st.d    $t4, $sp,  80
    st.d    $t5, $sp,  88
    st.d    $t6, $sp,  96
    st.d    $t7, $sp, 104
    st.d    $t8, $sp, 112
    csrrd   $t0, CSR_ERA
    st.d    $t0, $sp, 120
    csrrd   $t0, CSR_PRMD
    st.d    $t0, $sp, 128
    /* Zero SAVE0 before entering C so nested page faults run as kernel traps */
    move    $t0, $zero
    csrwr   $t0, CSR_SAVE0
    st.d    $t0, $sp, 168           /* user_sp */

    bl      fast_syscall_dispatch

    li.d    $t0, -4
    srli.d  $t0, $t0, 1             /* FAST_SYSCALL_FALLBACK = 0x7FFFFFFFFFFFFFFE */
    beq     $a0, $t0, _la_fast_c_fallback

    ld.d    $t0, $sp, 120
    addi.d  $t0, $t0, 4
    csrwr   $t0, CSR_ERA
    /* Restore PRMD only if a nested kernel trap modified it (avoids QEMU TB exit) */
    ld.d    $t0, $sp, 128
    csrrd   $t1, CSR_PRMD
    beq     $t0, $t1, 1f
    csrwr   $t0, CSR_PRMD
1:
    addi.d  $t0, $sp, 176
    csrwr   $t0, CSR_SAVE0          /* restore SAVE0 = kernel_sp */
    ld.d    $ra, $sp,   0
    ld.d    $a1, $sp,  16
    ld.d    $a2, $sp,  24
    ld.d    $a3, $sp,  32
    ld.d    $a4, $sp,  40
    ld.d    $a5, $sp,  48
    ld.d    $a6, $sp,  56
    ld.d    $a7, $sp,  64
    ld.d    $t3, $sp,  72
    ld.d    $t4, $sp,  80
    ld.d    $t5, $sp,  88
    ld.d    $t6, $sp,  96
    ld.d    $t7, $sp, 104
    ld.d    $t8, $sp, 112
    ld.d    $t0, $sp, 144
    ld.d    $t1, $sp, 152
    ld.d    $t2, $sp, 160
    ld.d    $sp, $sp, 168           /* $sp = user_sp */
    ertn

_la_fast_c_fallback:
    /* Build complete trapframe_t directly from saved fast frame (do NOT re-read
     * hardware ERA/PRMD/ESTAT, which a nested page fault may have overwritten). */
    move    $t0, $sp
    addi.d  $sp, $sp, -304
    st.d    $r2,  $sp,  (2*8)
    st.d    $r21, $sp, (21*8)
    st.d    $r22, $sp, (22*8)
    st.d    $r23, $sp, (23*8)
    st.d    $r24, $sp, (24*8)
    st.d    $r25, $sp, (25*8)
    st.d    $r26, $sp, (26*8)
    st.d    $r27, $sp, (27*8)
    st.d    $r28, $sp, (28*8)
    st.d    $r29, $sp, (29*8)
    st.d    $r30, $sp, (30*8)
    st.d    $r31, $sp, (31*8)

    ld.d    $t1, $t0,   0
    st.d    $t1, $sp,  (1*8)        /* ra */
    ld.d    $t1, $t0, 168
    st.d    $t1, $sp,  (3*8)        /* user_sp */
    ld.d    $t1, $t0,   8
    st.d    $t1, $sp,  (4*8)        /* a0 */
    ld.d    $t1, $t0,  16
    st.d    $t1, $sp,  (5*8)        /* a1 */
    ld.d    $t1, $t0,  24
    st.d    $t1, $sp,  (6*8)        /* a2 */
    ld.d    $t1, $t0,  32
    st.d    $t1, $sp,  (7*8)        /* a3 */
    ld.d    $t1, $t0,  40
    st.d    $t1, $sp,  (8*8)        /* a4 */
    ld.d    $t1, $t0,  48
    st.d    $t1, $sp,  (9*8)        /* a5 */
    ld.d    $t1, $t0,  56
    st.d    $t1, $sp, (10*8)        /* a6 */
    ld.d    $t1, $t0,  64
    st.d    $t1, $sp, (11*8)        /* a7 */
    ld.d    $t1, $t0, 144
    st.d    $t1, $sp, (12*8)        /* orig t0 */
    ld.d    $t1, $t0, 152
    st.d    $t1, $sp, (13*8)        /* orig t1 */
    ld.d    $t1, $t0, 160
    st.d    $t1, $sp, (14*8)        /* orig t2 */
    ld.d    $t1, $t0,  72
    st.d    $t1, $sp, (15*8)        /* t3 */
    ld.d    $t1, $t0,  80
    st.d    $t1, $sp, (16*8)        /* t4 */
    ld.d    $t1, $t0,  88
    st.d    $t1, $sp, (17*8)        /* t5 */
    ld.d    $t1, $t0,  96
    st.d    $t1, $sp, (18*8)        /* t6 */
    ld.d    $t1, $t0, 104
    st.d    $t1, $sp, (19*8)        /* t7 */
    ld.d    $t1, $t0, 112
    st.d    $t1, $sp, (20*8)        /* t8 */
    ld.d    $t1, $t0, 120
    st.d    $t1, $sp, (32*8)        /* era */
    ld.d    $t1, $t0, 128
    st.d    $t1, $sp, (33*8)        /* prmd */
    li.d    $t1, (0xb << 16)
    st.d    $t1, $sp, (34*8)        /* estat: Ecode = 0xB (SYSCALL) */
    st.d    $zero, $sp, (35*8)      /* badv = 0 */
    addi.d  $t1, $t0, 176
    st.d    $t1, $sp, (36*8)        /* tf->kernel_sp */

    move    $a0, $sp
    bl      la_trap_handler
    b       la_trap_ret

_la_fast_hit:
    st.d    $t1, $sp, 8
    st.d    $t2, $sp, 16
    csrrd   $t0, CSR_ESTAT
    srli.d  $t0, $t0, 16
    andi    $t0, $t0, 0x3f
    addi.d  $t0, $t0, -0xb          /* Ecode == 0xB (SYSCALL) */
    bnez    $t0, _la_fast_bail
    la.local $t0, g_rt_timer_earliest_ns
    ld.d    $t0, $t0, 0
    bnez    $t0, _la_fast_bail
    la.local $t0, g_current
    ld.d    $t1, $t0, 0
    beqz    $t1, _la_fast_bail
    ld.wu   $t2, $t1, 12            /* tracer_pid */
    bnez    $t2, _la_fast_bail
    ld.d    $t2, $t1, 16            /* sig_pending */
    bnez    $t2, _la_fast_bail
    ld.wu   $t2, $t1, 24            /* has_saved_sigmask | syscall_restart | need_resched | _hot_pad */
    bnez    $t2, _la_fast_bail

    addi.d  $t0, $a7, -173
    beqz    $t0, 1f
    addi.d  $t0, $a7, -172
    beqz    $t0, 2f
    ld.w    $a0, $t1, 0             /* SYS_gettid -> pid (+0) */
    b       3f
1:
    ld.w    $a0, $t1, 8             /* SYS_getppid -> ppid (+8) */
    b       3f
2:
    ld.w    $a0, $t1, 4             /* SYS_getpid -> tgid (+4) */
3:
    csrrd   $t0, CSR_ERA
    addi.d  $t0, $t0, 4
    csrwr   $t0, CSR_ERA

    ld.d    $t0, $sp, 0
    ld.d    $t1, $sp, 8
    ld.d    $t2, $sp, 16
    addi.d  $sp, $sp, 32
    csrwr   $sp, CSR_SAVE0          /* $sp = user_sp, SAVE0 = kernel_sp */
    ertn

_la_fast_bail:
    ld.d    $t0, $sp, 0
    ld.d    $t1, $sp, 8
    ld.d    $t2, $sp, 16
    addi.d  $sp, $sp, 32

_la_save_tf:
    /* Allocate trapframe_t: 37 * 8 = 296 -> 304 bytes (16-byte aligned) */
    addi.d  $sp, $sp, -304

    st.d    $r1,  $sp, (1*8)
    st.d    $r2,  $sp, (2*8)
    /* $r3 ($sp) saved below */
    st.d    $r4,  $sp, (4*8)
    st.d    $r5,  $sp, (5*8)
    st.d    $r6,  $sp, (6*8)
    st.d    $r7,  $sp, (7*8)
    st.d    $r8,  $sp, (8*8)
    st.d    $r9,  $sp, (9*8)
    st.d    $r10, $sp, (10*8)
    st.d    $r11, $sp, (11*8)
    st.d    $r12, $sp, (12*8)
    st.d    $r13, $sp, (13*8)
    st.d    $r14, $sp, (14*8)
    st.d    $r15, $sp, (15*8)
    st.d    $r16, $sp, (16*8)
    st.d    $r17, $sp, (17*8)
    st.d    $r18, $sp, (18*8)
    st.d    $r19, $sp, (19*8)
    st.d    $r20, $sp, (20*8)
    st.d    $r21, $sp, (21*8)
    st.d    $r22, $sp, (22*8)
    st.d    $r23, $sp, (23*8)
    st.d    $r24, $sp, (24*8)
    st.d    $r25, $sp, (25*8)
    st.d    $r26, $sp, (26*8)
    st.d    $r27, $sp, (27*8)
    st.d    $r28, $sp, (28*8)
    st.d    $r29, $sp, (29*8)
    st.d    $r30, $sp, (30*8)
    st.d    $r31, $sp, (31*8)

    /* Check if SAVE0 was non-zero (came from user); zero SAVE0 in the same swap */
    move    $t0, $zero
    csrwr   $t0, CSR_SAVE0
    bnez    $t0, 1f
    addi.d  $t0, $sp, 304
1:
    st.d    $t0, $sp, (3*8)

    csrrd   $t0, CSR_ERA
    st.d    $t0, $sp, (32*8)
    csrrd   $t0, CSR_PRMD
    st.d    $t0, $sp, (33*8)
    csrrd   $t0, CSR_ESTAT
    st.d    $t0, $sp, (34*8)
    csrrd   $t0, CSR_BADV
    st.d    $t0, $sp, (35*8)
    addi.d  $t0, $sp, 304
    st.d    $t0, $sp, (36*8)    /* tf->kernel_sp */

    move    $a0, $sp
    bl      la_trap_handler

.global la_trap_ret
la_trap_ret:
    /* Restore PRMD & ERA (skip PRMD write when unchanged) */
    ld.d    $t0, $sp, (32*8)
    csrwr   $t0, CSR_ERA
    ld.d    $t0, $sp, (33*8)
    /* Check PPLV (bits [1:0] of PRMD) BEFORE csrwr overwrites $t0! */
    andi    $t1, $t0, 0x3
    csrrd   $t2, CSR_PRMD
    beq     $t0, $t2, 1f
    csrwr   $t0, CSR_PRMD
1:

    beqz    $t1, _la_ret_to_kernel
    ld.d    $t0, $sp, (36*8)
    csrwr   $t0, CSR_SAVE0
    b       _la_restore_regs

_la_ret_to_kernel:
    move    $t0, $zero
    csrwr   $t0, CSR_SAVE0

_la_restore_regs:
    ld.d    $r1,  $sp, (1*8)
    ld.d    $r2,  $sp, (2*8)
    ld.d    $r4,  $sp, (4*8)
    ld.d    $r5,  $sp, (5*8)
    ld.d    $r6,  $sp, (6*8)
    ld.d    $r7,  $sp, (7*8)
    ld.d    $r8,  $sp, (8*8)
    ld.d    $r9,  $sp, (9*8)
    ld.d    $r10, $sp, (10*8)
    ld.d    $r11, $sp, (11*8)
    ld.d    $r12, $sp, (12*8)
    ld.d    $r13, $sp, (13*8)
    ld.d    $r14, $sp, (14*8)
    ld.d    $r15, $sp, (15*8)
    ld.d    $r16, $sp, (16*8)
    ld.d    $r17, $sp, (17*8)
    ld.d    $r18, $sp, (18*8)
    ld.d    $r19, $sp, (19*8)
    ld.d    $r20, $sp, (20*8)
    ld.d    $r21, $sp, (21*8)
    ld.d    $r22, $sp, (22*8)
    ld.d    $r23, $sp, (23*8)
    ld.d    $r24, $sp, (24*8)
    ld.d    $r25, $sp, (25*8)
    ld.d    $r26, $sp, (26*8)
    ld.d    $r27, $sp, (27*8)
    ld.d    $r28, $sp, (28*8)
    ld.d    $r29, $sp, (29*8)
    ld.d    $r30, $sp, (30*8)
    ld.d    $r31, $sp, (31*8)
    ld.d    $r3,  $sp, (3*8)
    ertn

/* void arch_return_to_user(trapframe_t *tf) */
.global arch_return_to_user
arch_return_to_user:
    move    $sp, $a0
    b       la_trap_ret

/* void arch_context_switch(context_t *old_ctx, context_t *new_ctx) */
.global arch_context_switch
arch_context_switch:
    st.d    $ra,  $a0, (0*8)
    st.d    $sp,  $a0, (1*8)
    st.d    $fp,  $a0, (2*8)
    st.d    $s0,  $a0, (3*8)
    st.d    $s1,  $a0, (4*8)
    st.d    $s2,  $a0, (5*8)
    st.d    $s3,  $a0, (6*8)
    st.d    $s4,  $a0, (7*8)
    st.d    $s5,  $a0, (8*8)
    st.d    $s6,  $a0, (9*8)
    st.d    $s7,  $a0, (10*8)
    st.d    $s8,  $a0, (11*8)

    ld.d    $ra,  $a1, (0*8)
    ld.d    $sp,  $a1, (1*8)
    ld.d    $fp,  $a1, (2*8)
    ld.d    $s0,  $a1, (3*8)
    ld.d    $s1,  $a1, (4*8)
    ld.d    $s2,  $a1, (5*8)
    ld.d    $s3,  $a1, (6*8)
    ld.d    $s4,  $a1, (7*8)
    ld.d    $s5,  $a1, (8*8)
    ld.d    $s6,  $a1, (9*8)
    ld.d    $s7,  $a1, (10*8)
    ld.d    $s8,  $a1, (11*8)
    jr      $ra

/* void arch_fpu_save(uint64_t state[34]) */
.global arch_fpu_save
arch_fpu_save:
    li.w    $t0, 1
    csrwr   $t0, CSR_EUEN
    fst.d   $f0,  $a0, (0*8)
    fst.d   $f1,  $a0, (1*8)
    fst.d   $f2,  $a0, (2*8)
    fst.d   $f3,  $a0, (3*8)
    fst.d   $f4,  $a0, (4*8)
    fst.d   $f5,  $a0, (5*8)
    fst.d   $f6,  $a0, (6*8)
    fst.d   $f7,  $a0, (7*8)
    fst.d   $f8,  $a0, (8*8)
    fst.d   $f9,  $a0, (9*8)
    fst.d   $f10, $a0, (10*8)
    fst.d   $f11, $a0, (11*8)
    fst.d   $f12, $a0, (12*8)
    fst.d   $f13, $a0, (13*8)
    fst.d   $f14, $a0, (14*8)
    fst.d   $f15, $a0, (15*8)
    fst.d   $f16, $a0, (16*8)
    fst.d   $f17, $a0, (17*8)
    fst.d   $f18, $a0, (18*8)
    fst.d   $f19, $a0, (19*8)
    fst.d   $f20, $a0, (20*8)
    fst.d   $f21, $a0, (21*8)
    fst.d   $f22, $a0, (22*8)
    fst.d   $f23, $a0, (23*8)
    fst.d   $f24, $a0, (24*8)
    fst.d   $f25, $a0, (25*8)
    fst.d   $f26, $a0, (26*8)
    fst.d   $f27, $a0, (27*8)
    fst.d   $f28, $a0, (28*8)
    fst.d   $f29, $a0, (29*8)
    fst.d   $f30, $a0, (30*8)
    fst.d   $f31, $a0, (31*8)
    movfcsr2gr $t0, $fcsr0
    st.d    $t0,  $a0, (32*8)
    jr      $ra

/* void arch_fpu_restore(const uint64_t state[34]) */
.global arch_fpu_restore
arch_fpu_restore:
    li.w    $t0, 1
    csrwr   $t0, CSR_EUEN
    fld.d   $f0,  $a0, (0*8)
    fld.d   $f1,  $a0, (1*8)
    fld.d   $f2,  $a0, (2*8)
    fld.d   $f3,  $a0, (3*8)
    fld.d   $f4,  $a0, (4*8)
    fld.d   $f5,  $a0, (5*8)
    fld.d   $f6,  $a0, (6*8)
    fld.d   $f7,  $a0, (7*8)
    fld.d   $f8,  $a0, (8*8)
    fld.d   $f9,  $a0, (9*8)
    fld.d   $f10, $a0, (10*8)
    fld.d   $f11, $a0, (11*8)
    fld.d   $f12, $a0, (12*8)
    fld.d   $f13, $a0, (13*8)
    fld.d   $f14, $a0, (14*8)
    fld.d   $f15, $a0, (15*8)
    fld.d   $f16, $a0, (16*8)
    fld.d   $f17, $a0, (17*8)
    fld.d   $f18, $a0, (18*8)
    fld.d   $f19, $a0, (19*8)
    fld.d   $f20, $a0, (20*8)
    fld.d   $f21, $a0, (21*8)
    fld.d   $f22, $a0, (22*8)
    fld.d   $f23, $a0, (23*8)
    fld.d   $f24, $a0, (24*8)
    fld.d   $f25, $a0, (25*8)
    fld.d   $f26, $a0, (26*8)
    fld.d   $f27, $a0, (27*8)
    fld.d   $f28, $a0, (28*8)
    fld.d   $f29, $a0, (29*8)
    fld.d   $f30, $a0, (30*8)
    fld.d   $f31, $a0, (31*8)
    ld.d    $t0,  $a0, (32*8)
    movgr2fcsr $fcsr0, $t0
    jr      $ra

/*
 * int arch_uaccess_copy(void *dst, const void *src, size_t len)
 * Pure leaf assembly user-memory copy with exception fixup (zero PT pre-walk!).
 * Uses only caller-saved registers ($a0..$a7, $t0..$t8) and strictly aligned 8B accesses.
 * Returns 0 on success, -14 (-EFAULT) on unrecoverable user page fault.
 */
.balign 1024
.global arch_uaccess_copy
arch_uaccess_copy:
    beqz    $a2, .L_uac_zero
    la.local $t8, g_uaccess_fixup_pc
    li.d    $t2, 256
    bltu    $a2, $t2, .L_uac_scalar_setup
    la.local $t0, g_la_has_lasx
    ld.wu   $t0, $t0, 0
    beqz    $t0, .L_uac_scalar_setup

    /* 256-bit LASX fault-safe bulk user copy (saves/restores $xr0 + CSR_EUEN) */
    addi.d  $sp, $sp, -48
    csrrd   $t6, CSR_EUEN
    st.d    $t6, $sp, 32
    ori     $t7, $t6, 0x7
    csrwr   $t7, CSR_EUEN
    xvst    $xr0, $sp, 0
    la.local $t0, .L_uac_lasx_fault
    st.d    $t0, $t8, 0

    srli.d  $t3, $a2, 8
    slli.d  $t3, $t3, 8
    add.d   $t5, $a0, $t3
    andi    $a2, $a2, 255
.L_uac_lasx_256:
    xvld    $xr0, $a1,   0
    xvst    $xr0, $a0,   0
    xvld    $xr0, $a1,  32
    xvst    $xr0, $a0,  32
    xvld    $xr0, $a1,  64
    xvst    $xr0, $a0,  64
    xvld    $xr0, $a1,  96
    xvst    $xr0, $a0,  96
    xvld    $xr0, $a1, 128
    xvst    $xr0, $a0, 128
    xvld    $xr0, $a1, 160
    xvst    $xr0, $a0, 160
    xvld    $xr0, $a1, 192
    xvst    $xr0, $a0, 192
    xvld    $xr0, $a1, 224
    xvst    $xr0, $a0, 224
    addi.d  $a1, $a1, 256
    addi.d  $a0, $a0, 256
    bne     $a0, $t5, .L_uac_lasx_256

    srli.d  $t3, $a2, 5
    beqz    $t3, .L_uac_lasx_done
    slli.d  $t3, $t3, 5
    add.d   $t5, $a0, $t3
    andi    $a2, $a2, 31
.L_uac_lasx_32:
    xvld    $xr0, $a1, 0
    xvst    $xr0, $a0, 0
    addi.d  $a1, $a1, 32
    addi.d  $a0, $a0, 32
    bne     $a0, $t5, .L_uac_lasx_32

.L_uac_lasx_done:
    st.d    $zero, $t8, 0
    xvld    $xr0, $sp, 0
    ld.d    $t6, $sp, 32
    csrwr   $t6, CSR_EUEN
    addi.d  $sp, $sp, 48
    beqz    $a2, .L_uac_zero
    la.local $t0, .L_uac_fault
    st.d    $t0, $t8, 0
    b       .L_uac_small

.L_uac_lasx_fault:
    xvld    $xr0, $sp, 0
    ld.d    $t6, $sp, 32
    csrwr   $t6, CSR_EUEN
    addi.d  $sp, $sp, 48
    la.local $t8, g_uaccess_fixup_pc
    st.d    $zero, $t8, 0
    li.d    $a0, -14
    jr      $ra

.L_uac_scalar_setup:
    la.local $t0, .L_uac_fault
    st.d    $t0, $t8, 0

    li.d    $t2, 32
    bltu    $a2, $t2, .L_uac_small

    /* Align dst ($a0) to 8 bytes */
    andi    $t2, $a0, 7
    beqz    $t2, .L_uac_dst_aligned
    li.d    $t3, 8
    sub.d   $t2, $t3, $t2
    sub.d   $a2, $a2, $t2
.L_uac_align_dst:
    ld.bu   $t3, $a1, 0
    st.b    $t3, $a0, 0
    addi.d  $a1, $a1, 1
    addi.d  $a0, $a0, 1
    addi.d  $t2, $t2, -1
    bnez    $t2, .L_uac_align_dst

.L_uac_dst_aligned:
    andi    $t2, $a1, 7
    bnez    $t2, .L_uac_unaligned

    /* Both dst and src are 8-byte aligned */
    srli.d  $t3, $a2, 7
    beqz    $t3, .L_uac_aligned_8
    slli.d  $t3, $t3, 7
    add.d   $t5, $a0, $t3
    andi    $a2, $a2, 127
.L_uac_aligned_128:
    ld.d    $t4, $a1,   0
    st.d    $t4, $a0,   0
    ld.d    $t4, $a1,   8
    st.d    $t4, $a0,   8
    ld.d    $t4, $a1,  16
    st.d    $t4, $a0,  16
    ld.d    $t4, $a1,  24
    st.d    $t4, $a0,  24
    ld.d    $t4, $a1,  32
    st.d    $t4, $a0,  32
    ld.d    $t4, $a1,  40
    st.d    $t4, $a0,  40
    ld.d    $t4, $a1,  48
    st.d    $t4, $a0,  48
    ld.d    $t4, $a1,  56
    st.d    $t4, $a0,  56
    ld.d    $t4, $a1,  64
    st.d    $t4, $a0,  64
    ld.d    $t4, $a1,  72
    st.d    $t4, $a0,  72
    ld.d    $t4, $a1,  80
    st.d    $t4, $a0,  80
    ld.d    $t4, $a1,  88
    st.d    $t4, $a0,  88
    ld.d    $t4, $a1,  96
    st.d    $t4, $a0,  96
    ld.d    $t4, $a1, 104
    st.d    $t4, $a0, 104
    ld.d    $t4, $a1, 112
    st.d    $t4, $a0, 112
    ld.d    $t4, $a1, 120
    st.d    $t4, $a0, 120
    addi.d  $a1, $a1, 128
    addi.d  $a0, $a0, 128
    bne     $a0, $t5, .L_uac_aligned_128
    beqz    $a2, .L_uac_ok

.L_uac_aligned_8:
    srli.d  $t3, $a2, 3
    beqz    $t3, .L_uac_tail
    slli.d  $t3, $t3, 3
    add.d   $t5, $a0, $t3
    andi    $a2, $a2, 7
.L_uac_aligned_8_loop:
    ld.d    $t4, $a1, 0
    st.d    $t4, $a0, 0
    addi.d  $a1, $a1, 8
    addi.d  $a0, $a0, 8
    bne     $a0, $t5, .L_uac_aligned_8_loop
    beqz    $a2, .L_uac_ok
    b       .L_uac_tail

.L_uac_unaligned:
    /* dst is 8-byte aligned, mis = $t2 in 1..7, $a2 >= 25.
     * Invariant: unread src == $a5 - 8 + mis; lookahead never crosses src + $a2. */
    slli.d  $a3, $t2, 3         /* shr = mis * 8 */
    li.d    $t3, 64
    sub.d   $a4, $t3, $a3       /* shl = 64 - mis * 8 */
    sub.d   $a5, $a1, $t2       /* s8 (aligned) */
    ld.d    $t4, $a5, 0         /* w0 */
    addi.d  $a5, $a5, 8

    li.d    $t1, 40
    bltu    $a2, $t1, .L_uac_unaligned_8_chk
.L_uac_unaligned_32:
    ld.d    $t5, $a5,  0
    srl.d   $t0, $t4, $a3
    sll.d   $t3, $t5, $a4
    or      $t0, $t0, $t3
    st.d    $t0, $a0,  0
    ld.d    $t4, $a5,  8
    srl.d   $t0, $t5, $a3
    sll.d   $t3, $t4, $a4
    or      $t0, $t0, $t3
    st.d    $t0, $a0,  8
    ld.d    $t5, $a5, 16
    srl.d   $t0, $t4, $a3
    sll.d   $t3, $t5, $a4
    or      $t0, $t0, $t3
    st.d    $t0, $a0, 16
    ld.d    $t4, $a5, 24
    srl.d   $t0, $t5, $a3
    sll.d   $t3, $t4, $a4
    or      $t0, $t0, $t3
    st.d    $t0, $a0, 24
    addi.d  $a5, $a5, 32
    addi.d  $a0, $a0, 32
    addi.d  $a2, $a2, -32
    bgeu    $a2, $t1, .L_uac_unaligned_32

.L_uac_unaligned_8_chk:
    li.d    $t1, 16
    bltu    $a2, $t1, .L_uac_unaligned_done
.L_uac_unaligned_8:
    ld.d    $t5, $a5, 0
    srl.d   $t0, $t4, $a3
    sll.d   $t3, $t5, $a4
    or      $t0, $t0, $t3
    st.d    $t0, $a0, 0
    move    $t4, $t5
    addi.d  $a5, $a5, 8
    addi.d  $a0, $a0, 8
    addi.d  $a2, $a2, -8
    bgeu    $a2, $t1, .L_uac_unaligned_8

.L_uac_unaligned_done:
    add.d   $a1, $a5, $t2
    addi.d  $a1, $a1, -8
    b       .L_uac_tail

.L_uac_small:
    li.d    $t3, 4
    beq     $a2, $t3, .L_uac_4
    li.d    $t3, 1
    beq     $a2, $t3, .L_uac_1
    or      $t2, $a0, $a1
    andi    $t2, $t2, 7
    bnez    $t2, .L_uac_tail
    li.d    $t3, 8
    bltu    $a2, $t3, .L_uac_tail
.L_uac_small_8:
    ld.d    $t4, $a1, 0
    st.d    $t4, $a0, 0
    addi.d  $a1, $a1, 8
    addi.d  $a0, $a0, 8
    addi.d  $a2, $a2, -8
    bgeu    $a2, $t3, .L_uac_small_8
    b       .L_uac_tail

.L_uac_1:
    ld.bu   $t4, $a1, 0
    st.b    $t4, $a0, 0
    st.d    $zero, $t8, 0
    move    $a0, $zero
    jr      $ra

.L_uac_4:
    or      $t2, $a0, $a1
    andi    $t2, $t2, 3
    bnez    $t2, .L_uac_tail_loop
    ld.w    $t4, $a1, 0
    st.w    $t4, $a0, 0
    st.d    $zero, $t8, 0
    move    $a0, $zero
    jr      $ra

.L_uac_tail:
    beqz    $a2, .L_uac_ok
.L_uac_tail_loop:
    ld.bu   $t4, $a1, 0
    st.b    $t4, $a0, 0
    addi.d  $a1, $a1, 1
    addi.d  $a0, $a0, 1
    addi.d  $a2, $a2, -1
    bnez    $a2, .L_uac_tail_loop

.L_uac_ok:
    st.d    $zero, $t8, 0
.L_uac_zero:
    move    $a0, $zero
    jr      $ra

.L_uac_fault:
    la.local $t8, g_uaccess_fixup_pc
    st.d    $zero, $t8, 0
    li.d    $a0, -14
    jr      $ra

/*
 * ssize_t arch_uaccess_strncpy(char *kdst, const char *usrc, size_t limit)
 * Copies bytes from user string until '\0' or limit bytes copied.
 * Returns length (>= 0) if '\0' found, -1 if limit reached without '\0', -14 (-EFAULT) on fault.
 */
.balign 128
.global arch_uaccess_strncpy
arch_uaccess_strncpy:
    beqz    $a2, .L_uas_full
    la.local $t0, .L_uas_fault
    la.local $t8, g_uaccess_fixup_pc
    st.d    $t0, $t8, 0
    move    $a3, $zero
    li.d    $t3, 0x0101010101010101
    slli.d  $t4, $t3, 7
.L_uas_swar:
    addi.d  $t2, $a3, 8
    bltu    $a2, $t2, .L_uas_tail_chk
    andi    $t2, $a1, 4095
    li.w    $t5, 4088
    bltu    $t5, $t2, .L_uas_tail_chk
    ld.d    $t2, $a1, 0
    sub.d   $t5, $t2, $t3
    nor     $t6, $t2, $zero
    and     $t5, $t5, $t6
    and     $t5, $t5, $t4
    bnez    $t5, .L_uas_loop
    st.d    $t2, $a0, 0
    addi.d  $a1, $a1, 8
    addi.d  $a0, $a0, 8
    addi.d  $a3, $a3, 8
    b       .L_uas_swar
.L_uas_tail_chk:
    bgeu    $a3, $a2, .L_uas_clr_full
.L_uas_loop:
    ld.bu   $t2, $a1, 0
    st.b    $t2, $a0, 0
    beqz    $t2, .L_uas_nul
    addi.d  $a1, $a1, 1
    addi.d  $a0, $a0, 1
    addi.d  $a3, $a3, 1
    bltu    $a3, $a2, .L_uas_loop
.L_uas_clr_full:
    st.d    $zero, $t8, 0
.L_uas_full:
    li.d    $a0, -1
    jr      $ra
.L_uas_nul:
    st.d    $zero, $t8, 0
    move    $a0, $a3
    jr      $ra
.L_uas_fault:
    la.local $t8, g_uaccess_fixup_pc
    st.d    $zero, $t8, 0
    li.d    $a0, -14
    jr      $ra

/* Boot-time LASX + unaligned probe: tests 256-bit xvxor.v/xvst/xvld at offset +1 */
.balign 64
.global la_probe_lasx
la_probe_lasx:
    addi.d  $sp, $sp, -48
    csrrd   $t6, CSR_EUEN
    st.d    $t6, $sp, 32
    la.local $t8, g_uaccess_fixup_pc
    la.local $t0, .L_la_probe_fail
    st.d    $t0, $t8, 0
    ori     $t7, $t6, 0x7
    csrwr   $t7, CSR_EUEN
    xvst    $xr0, $sp, 0
    xvxor.v $xr0, $xr0, $xr0
    xvst    $xr0, $a0, 1            /* Unaligned 32B store to buf+1..32 */
    xvld    $xr0, $a0, 1
    xvld    $xr0, $sp, 0
    st.d    $zero, $t8, 0
    ld.d    $t6, $sp, 32
    csrwr   $t6, CSR_EUEN
    addi.d  $sp, $sp, 48
    li.d    $a0, 1
    jr      $ra
.L_la_probe_fail:
    ld.d    $t6, $sp, 32
    csrwr   $t6, CSR_EUEN
    addi.d  $sp, $sp, 48
    li.d    $a0, 0
    jr      $ra

/* Fast 4 KiB page zeroing: 256-bit LASX xvst when supported, else 128B st.d loop */
.balign 256
.global arch_zero_page
arch_zero_page:
    la.local $t0, g_la_has_lasx
    ld.wu   $t0, $t0, 0
    beqz    $t0, .L_la_zp_scalar
    addi.d  $sp, $sp, -48
    csrrd   $t6, CSR_EUEN
    st.d    $t6, $sp, 32
    ori     $t7, $t6, 0x7
    csrwr   $t7, CSR_EUEN
    xvst    $xr0, $sp, 0
    xvxor.v $xr0, $xr0, $xr0
    li.d    $t2, 4096
    add.d   $t2, $a0, $t2
.L_la_zp_lasx:
    xvst    $xr0, $a0,   0
    xvst    $xr0, $a0,  32
    xvst    $xr0, $a0,  64
    xvst    $xr0, $a0,  96
    xvst    $xr0, $a0, 128
    xvst    $xr0, $a0, 160
    xvst    $xr0, $a0, 192
    xvst    $xr0, $a0, 224
    addi.d  $a0, $a0, 256
    bne     $a0, $t2, .L_la_zp_lasx
    xvld    $xr0, $sp, 0
    ld.d    $t6, $sp, 32
    csrwr   $t6, CSR_EUEN
    addi.d  $sp, $sp, 48
    jr      $ra

.L_la_zp_scalar:
    li.d    $t2, 4096
    add.d   $t2, $a0, $t2
.L_la_zp_sd128:
    st.d    $zero, $a0,   0
    st.d    $zero, $a0,   8
    st.d    $zero, $a0,  16
    st.d    $zero, $a0,  24
    st.d    $zero, $a0,  32
    st.d    $zero, $a0,  40
    st.d    $zero, $a0,  48
    st.d    $zero, $a0,  56
    st.d    $zero, $a0,  64
    st.d    $zero, $a0,  72
    st.d    $zero, $a0,  80
    st.d    $zero, $a0,  88
    st.d    $zero, $a0,  96
    st.d    $zero, $a0, 104
    st.d    $zero, $a0, 112
    st.d    $zero, $a0, 120
    addi.d  $a0, $a0, 128
    bne     $a0, $t2, .L_la_zp_sd128
    jr      $ra

/* Fast kernel memcpy for n >= 256 using 256-bit LASX xvld/xvst (scalar fallback) */
.balign 256
.global arch_fast_memcpy
arch_fast_memcpy:
    move    $a3, $a0                /* Save original dst for return */
    la.local $t0, g_la_has_lasx
    ld.wu   $t0, $t0, 0
    beqz    $t0, .L_fmc_scalar
    addi.d  $sp, $sp, -48
    csrrd   $t6, CSR_EUEN
    st.d    $t6, $sp, 32
    ori     $t7, $t6, 0x7
    csrwr   $t7, CSR_EUEN
    xvst    $xr0, $sp, 0

    srli.d  $t3, $a2, 8
    beqz    $t3, .L_fmc_lasx_32_chk
    slli.d  $t3, $t3, 8
    add.d   $t5, $a0, $t3
    andi    $a2, $a2, 255
.L_fmc_lasx_256:
    xvld    $xr0, $a1,   0
    xvst    $xr0, $a0,   0
    xvld    $xr0, $a1,  32
    xvst    $xr0, $a0,  32
    xvld    $xr0, $a1,  64
    xvst    $xr0, $a0,  64
    xvld    $xr0, $a1,  96
    xvst    $xr0, $a0,  96
    xvld    $xr0, $a1, 128
    xvst    $xr0, $a0, 128
    xvld    $xr0, $a1, 160
    xvst    $xr0, $a0, 160
    xvld    $xr0, $a1, 192
    xvst    $xr0, $a0, 192
    xvld    $xr0, $a1, 224
    xvst    $xr0, $a0, 224
    addi.d  $a1, $a1, 256
    addi.d  $a0, $a0, 256
    bne     $a0, $t5, .L_fmc_lasx_256

.L_fmc_lasx_32_chk:
    srli.d  $t3, $a2, 5
    beqz    $t3, .L_fmc_lasx_done
    slli.d  $t3, $t3, 5
    add.d   $t5, $a0, $t3
    andi    $a2, $a2, 31
.L_fmc_lasx_32:
    xvld    $xr0, $a1, 0
    xvst    $xr0, $a0, 0
    addi.d  $a1, $a1, 32
    addi.d  $a0, $a0, 32
    bne     $a0, $t5, .L_fmc_lasx_32

.L_fmc_lasx_done:
    xvld    $xr0, $sp, 0
    ld.d    $t6, $sp, 32
    csrwr   $t6, CSR_EUEN
    addi.d  $sp, $sp, 48
    beqz    $a2, .L_fmc_ret
.L_fmc_tail_8:
    li.d    $t3, 8
    bltu    $a2, $t3, .L_fmc_tail_1
    ld.d    $t4, $a1, 0
    st.d    $t4, $a0, 0
    addi.d  $a1, $a1, 8
    addi.d  $a0, $a0, 8
    addi.d  $a2, $a2, -8
    b       .L_fmc_tail_8
.L_fmc_tail_1:
    beqz    $a2, .L_fmc_ret
    ld.bu   $t4, $a1, 0
    st.b    $t4, $a0, 0
    addi.d  $a1, $a1, 1
    addi.d  $a0, $a0, 1
    addi.d  $a2, $a2, -1
    bnez    $a2, .L_fmc_tail_1
.L_fmc_ret:
    move    $a0, $a3
    jr      $ra

.L_fmc_scalar:
    /* Scalar fallback (8-byte aligned or byte loop) */
    or      $t2, $a0, $a1
    andi    $t2, $t2, 7
    bnez    $t2, .L_fmc_tail_1
    srli.d  $t3, $a2, 3
    beqz    $t3, .L_fmc_tail_1
    slli.d  $t3, $t3, 3
    add.d   $t5, $a0, $t3
    andi    $a2, $a2, 7
.L_fmc_sc8:
    ld.d    $t4, $a1, 0
    st.d    $t4, $a0, 0
    addi.d  $a1, $a1, 8
    addi.d  $a0, $a0, 8
    bne     $a0, $t5, .L_fmc_sc8
    b       .L_fmc_tail_1

.balign 64
.global arch_copy_page
arch_copy_page:
    li.d    $a2, 4096
    b       arch_fast_memcpy

/*
 * int arch_uaccess_is_zero(const void *src, size_t len)
 * Returns: 1 if [src, src+len) is all zero, 0 if any non-zero byte, -1 on fault.
 */
.balign 64
.global arch_uaccess_is_zero
arch_uaccess_is_zero:
    beqz    $a1, .L_uaz_true_nofix
    la.local $t8, g_uaccess_fixup_pc
    li.d    $t2, 128
    bltu    $a1, $t2, .L_uaz_scalar
    la.local $t0, g_la_has_lasx
    ld.wu   $t0, $t0, 0
    beqz    $t0, .L_uaz_scalar

    /* Quick 1st-word / 1st-byte early exit for non-zero buffers before touching LASX */
    la.local $t0, .L_uaz_fault
    st.d    $t0, $t8, 0
    andi    $t2, $a0, 7
    bnez    $t2, .L_uaz_chk_b0
    ld.d    $t0, $a0, 0
    bnez    $t0, .L_uaz_false
    b       .L_uaz_lasx_enter
.L_uaz_chk_b0:
    ld.bu   $t0, $a0, 0
    bnez    $t0, .L_uaz_false

.L_uaz_lasx_enter:
    /* 256-bit LASX fault-safe zero scan (accumulates into $xr0, single check at end) */
    addi.d  $sp, $sp, -112
    csrrd   $t6, CSR_EUEN
    st.d    $t6, $sp, 96
    ori     $t7, $t6, 0x7
    csrwr   $t7, CSR_EUEN
    xvst    $xr0, $sp, 0
    xvst    $xr1, $sp, 32
    la.local $t0, .L_uaz_lasx_fault
    st.d    $t0, $t8, 0

    srli.d  $t3, $a1, 7
    slli.d  $t3, $t3, 7
    add.d   $t5, $a0, $t3
    andi    $a1, $a1, 127

    /* First 128B seeds $xr0 */
    xvld    $xr0, $a0,  0
    xvld    $xr1, $a0, 32
    xvor.v  $xr0, $xr0, $xr1
    xvld    $xr1, $a0, 64
    xvor.v  $xr0, $xr0, $xr1
    xvld    $xr1, $a0, 96
    xvor.v  $xr0, $xr0, $xr1
    addi.d  $a0, $a0, 128
    beq     $a0, $t5, .L_uaz_lasx_chk

    /* Unrolled 256B accumulation loop */
    addi.d  $t4, $t5, -128
    bgeu    $a0, $t4, .L_uaz_lasx_rem128
.L_uaz_lasx_256:
    xvld    $xr1, $a0,   0
    xvor.v  $xr0, $xr0, $xr1
    xvld    $xr1, $a0,  32
    xvor.v  $xr0, $xr0, $xr1
    xvld    $xr1, $a0,  64
    xvor.v  $xr0, $xr0, $xr1
    xvld    $xr1, $a0,  96
    xvor.v  $xr0, $xr0, $xr1
    xvld    $xr1, $a0, 128
    xvor.v  $xr0, $xr0, $xr1
    xvld    $xr1, $a0, 160
    xvor.v  $xr0, $xr0, $xr1
    xvld    $xr1, $a0, 192
    xvor.v  $xr0, $xr0, $xr1
    xvld    $xr1, $a0, 224
    xvor.v  $xr0, $xr0, $xr1
    addi.d  $a0, $a0, 256
    bltu    $a0, $t4, .L_uaz_lasx_256
    beq     $a0, $t5, .L_uaz_lasx_chk

.L_uaz_lasx_rem128:
    xvld    $xr1, $a0,  0
    xvor.v  $xr0, $xr0, $xr1
    xvld    $xr1, $a0, 32
    xvor.v  $xr0, $xr0, $xr1
    xvld    $xr1, $a0, 64
    xvor.v  $xr0, $xr0, $xr1
    xvld    $xr1, $a0, 96
    xvor.v  $xr0, $xr0, $xr1
    addi.d  $a0, $a0, 128

.L_uaz_lasx_chk:
    xvst    $xr0, $sp, 64
    ld.d    $t0, $sp, 64
    ld.d    $t2, $sp, 72
    or      $t0, $t0, $t2
    ld.d    $t2, $sp, 80
    or      $t0, $t0, $t2
    ld.d    $t2, $sp, 88
    or      $t0, $t0, $t2
    bnez    $t0, .L_uaz_lasx_false

    /* Restore LASX state before scalar tail */
    st.d    $zero, $t8, 0
    xvld    $xr0, $sp, 0
    xvld    $xr1, $sp, 32
    ld.d    $t6, $sp, 96
    csrwr   $t6, CSR_EUEN
    addi.d  $sp, $sp, 112
    beqz    $a1, .L_uaz_true_nofix

.L_uaz_scalar:
    la.local $t0, .L_uaz_fault
    st.d    $t0, $t8, 0
    andi    $t2, $a0, 7
    beqz    $t2, .L_uaz_aligned
    li.d    $t3, 8
    sub.d   $t2, $t3, $t2
    bltu    $a1, $t2, .L_uaz_tail1
    sub.d   $a1, $a1, $t2
.L_uaz_align:
    ld.bu   $t3, $a0, 0
    bnez    $t3, .L_uaz_false
    addi.d  $a0, $a0, 1
    addi.d  $t2, $t2, -1
    bnez    $t2, .L_uaz_align

.L_uaz_aligned:
    li.d    $t2, 64
    bltu    $a1, $t2, .L_uaz_tail8
    srli.d  $t3, $a1, 6
    slli.d  $t3, $t3, 6
    add.d   $t5, $a0, $t3
    andi    $a1, $a1, 63
.L_uaz_loop64:
    ld.d    $t0, $a0,  0
    ld.d    $t2, $a0,  8
    or      $t0, $t0, $t2
    ld.d    $t2, $a0, 16
    or      $t0, $t0, $t2
    ld.d    $t2, $a0, 24
    or      $t0, $t0, $t2
    ld.d    $t2, $a0, 32
    or      $t0, $t0, $t2
    ld.d    $t2, $a0, 40
    or      $t0, $t0, $t2
    ld.d    $t2, $a0, 48
    or      $t0, $t0, $t2
    ld.d    $t2, $a0, 56
    or      $t0, $t0, $t2
    bnez    $t0, .L_uaz_false
    addi.d  $a0, $a0, 64
    bne     $a0, $t5, .L_uaz_loop64

.L_uaz_tail8:
    li.d    $t2, 8
    bltu    $a1, $t2, .L_uaz_tail1
    ld.d    $t0, $a0, 0
    bnez    $t0, .L_uaz_false
    addi.d  $a0, $a0, 8
    addi.d  $a1, $a1, -8
    b       .L_uaz_tail8

.L_uaz_tail1:
    beqz    $a1, .L_uaz_true
    ld.bu   $t0, $a0, 0
    bnez    $t0, .L_uaz_false
    addi.d  $a0, $a0, 1
    addi.d  $a1, $a1, -1
    bnez    $a1, .L_uaz_tail1

.L_uaz_true:
    st.d    $zero, $t8, 0
.L_uaz_true_nofix:
    li.d    $a0, 1
    jr      $ra
.L_uaz_false:
    st.d    $zero, $t8, 0
    li.d    $a0, 0
    jr      $ra
.L_uaz_lasx_false:
    st.d    $zero, $t8, 0
    xvld    $xr0, $sp, 0
    xvld    $xr1, $sp, 32
    ld.d    $t6, $sp, 96
    csrwr   $t6, CSR_EUEN
    addi.d  $sp, $sp, 112
    li.d    $a0, 0
    jr      $ra
.L_uaz_lasx_fault:
    xvld    $xr0, $sp, 0
    xvld    $xr1, $sp, 32
    ld.d    $t6, $sp, 96
    csrwr   $t6, CSR_EUEN
    addi.d  $sp, $sp, 112
.L_uaz_fault:
    li.d    $a0, -1
    jr      $ra

/*
 * ssize_t arch_uaccess_match_dir_leaf(const char *usrc, const char *dir_path,
 *                                     size_t dir_len, char *leaf_out, uint32_t *hash_out)
 * Single-pass user path prefix match + leaf copy + FNV1a hash with one fixup setup.
 * Pre-zeroes leaf_out[0..7] so leaf_out can be compared as a single uint64_t when len <= 8.
 * Returns leaf_len (1..30) on match, -1 on mismatch/fallback, -14 (-EFAULT) on fault.
 */
.balign 64
.global arch_uaccess_match_dir_leaf
arch_uaccess_match_dir_leaf:
    /* Ensure [usrc, usrc + dir_len] (dir_len + 1 bytes) stays within one 4 KiB page */
    andi    $t2, $a0, 4095
    add.d   $t2, $t2, $a2
    li.w    $t3, 4095
    bltu    $t3, $t2, .L_umdl_miss_nofix

    la.local $t0, .L_umdl_fault
    la.local $t8, g_uaccess_fixup_pc
    st.d    $t0, $t8, 0

    li.d    $t6, 8
.L_umdl_cmp8:
    bltu    $a2, $t6, .L_umdl_cmp4
    ld.d    $t2, $a0, 0
    ld.d    $t3, $a1, 0
    bne     $t2, $t3, .L_umdl_miss
    addi.d  $a0, $a0, 8
    addi.d  $a1, $a1, 8
    addi.d  $a2, $a2, -8
    b       .L_umdl_cmp8

.L_umdl_cmp4:
    li.d    $t6, 4
    bltu    $a2, $t6, .L_umdl_cmp1
    ld.wu   $t2, $a0, 0
    ld.wu   $t3, $a1, 0
    bne     $t2, $t3, .L_umdl_miss
    addi.d  $a0, $a0, 4
    addi.d  $a1, $a1, 4
    addi.d  $a2, $a2, -4

.L_umdl_cmp1:
    beqz    $a2, .L_umdl_slash
.L_umdl_cmp1_loop:
    ld.bu   $t2, $a0, 0
    ld.bu   $t3, $a1, 0
    bne     $t2, $t3, .L_umdl_miss
    addi.d  $a0, $a0, 1
    addi.d  $a1, $a1, 1
    addi.d  $a2, $a2, -1
    bnez    $a2, .L_umdl_cmp1_loop

.L_umdl_slash:
    ld.bu   $t2, $a0, 0
    li.w    $t3, 47                 /* '/' */
    bne     $t2, $t3, .L_umdl_miss
    addi.d  $a0, $a0, 1

    st.d    $zero, $a3, 0           /* Pre-zero leaf_out[0..7] for name_w0 fast compare */
    li.w    $t4, 0x811c9dc5         /* FNV1a offset basis */
    li.w    $t5, 0x01000193         /* FNV1a prime */
    move    $a5, $zero
    li.d    $t6, 31
.L_umdl_leaf:
    ld.bu   $t2, $a0, 0
    beqz    $t2, .L_umdl_leaf_end
    beq     $t2, $t3, .L_umdl_miss  /* '/' in leaf -> nested subdir, fallback */
    st.b    $t2, $a3, 0
    xor     $t4, $t4, $t2
    mul.w   $t4, $t4, $t5
    addi.d  $a0, $a0, 1
    addi.d  $a3, $a3, 1
    addi.d  $a5, $a5, 1
    bltu    $a5, $t6, .L_umdl_leaf
    b       .L_umdl_miss

.L_umdl_leaf_end:
    beqz    $a5, .L_umdl_miss
    st.b    $zero, $a3, 0
    st.w    $t4, $a4, 0
    st.d    $zero, $t8, 0
    move    $a0, $a5
    jr      $ra

.L_umdl_miss:
    st.d    $zero, $t8, 0
.L_umdl_miss_nofix:
    li.d    $a0, -1
    jr      $ra

.L_umdl_fault:
    la.local $t8, g_uaccess_fixup_pc
    st.d    $zero, $t8, 0
    li.d    $a0, -14
    jr      $ra

/*
 * int arch_sigframe_write(void *usp, const trapframe_t *tf, const uint64_t meta[9])
 * Directly writes Linux LA64 rt_sigframe + kernel metadata to user stack in one pass.
 * meta[0..3] = info words 0..3; meta[4..7] = uc_stack_{sp,flags,size}, uc_sigmask[0];
 * meta[8]    = SIGFRAME_MAGIC.
 * Returns 0 on success, -14 (-EFAULT) on user page fault.
 */
.balign 64
.global arch_sigframe_write
arch_sigframe_write:
    la.local $t0, .L_sfw_fault
    la.local $t8, g_uaccess_fixup_pc
    st.d    $t0, $t8, 0

    /* linux_siginfo_t @ +0..+127 */
    ld.d    $t2, $a2,  0
    st.d    $t2, $a0,  0
    ld.d    $t2, $a2,  8
    st.d    $t2, $a0,  8
    ld.d    $t2, $a2, 16
    st.d    $t2, $a0, 16
    ld.d    $t2, $a2, 24
    st.d    $t2, $a0, 24
    st.d    $zero, $a0,  32
    st.d    $zero, $a0,  40
    st.d    $zero, $a0,  48
    st.d    $zero, $a0,  56
    st.d    $zero, $a0,  64
    st.d    $zero, $a0,  72
    st.d    $zero, $a0,  80
    st.d    $zero, $a0,  88
    st.d    $zero, $a0,  96
    st.d    $zero, $a0, 104
    st.d    $zero, $a0, 112
    st.d    $zero, $a0, 120

    /* linux_ucontext_t header @ +128..+303 */
    st.d    $zero, $a0, 128         /* uc_flags */
    st.d    $zero, $a0, 136         /* uc_link */
    ld.d    $t2, $a2, 32
    st.d    $t2, $a0, 144           /* uc_stack_sp */
    ld.d    $t2, $a2, 40
    st.d    $t2, $a0, 152           /* uc_stack_flags | _stack_pad */
    ld.d    $t2, $a2, 48
    st.d    $t2, $a0, 160           /* uc_stack_size */
    ld.d    $t2, $a2, 56
    st.d    $t2, $a0, 168           /* uc_sigmask[0] */
    st.d    $zero, $a0, 176
    st.d    $zero, $a0, 184
    st.d    $zero, $a0, 192
    st.d    $zero, $a0, 200
    st.d    $zero, $a0, 208
    st.d    $zero, $a0, 216
    st.d    $zero, $a0, 224
    st.d    $zero, $a0, 232
    st.d    $zero, $a0, 240
    st.d    $zero, $a0, 248
    st.d    $zero, $a0, 256
    st.d    $zero, $a0, 264
    st.d    $zero, $a0, 272
    st.d    $zero, $a0, 280
    st.d    $zero, $a0, 288
    st.d    $zero, $a0, 296         /* _mcontext_pad */

    /* uc.mc_pc @ +304, uc.mc_gregs[0..31] @ +312..+567, mc_flags/_mc_pad @ +568 */
    ld.d    $t2, $a1, (32*8)        /* tf->era */
    st.d    $t2, $a0, 304
    st.d    $zero, $a0, 312         /* mc_gregs[0] = 0 */
    ld.d    $t2, $a1,  (1*8)
    st.d    $t2, $a0, 320
    ld.d    $t2, $a1,  (2*8)
    st.d    $t2, $a0, 328
    ld.d    $t2, $a1,  (3*8)
    st.d    $t2, $a0, 336
    ld.d    $t2, $a1,  (4*8)
    st.d    $t2, $a0, 344
    ld.d    $t2, $a1,  (5*8)
    st.d    $t2, $a0, 352
    ld.d    $t2, $a1,  (6*8)
    st.d    $t2, $a0, 360
    ld.d    $t2, $a1,  (7*8)
    st.d    $t2, $a0, 368
    ld.d    $t2, $a1,  (8*8)
    st.d    $t2, $a0, 376
    ld.d    $t2, $a1,  (9*8)
    st.d    $t2, $a0, 384
    ld.d    $t2, $a1, (10*8)
    st.d    $t2, $a0, 392
    ld.d    $t2, $a1, (11*8)
    st.d    $t2, $a0, 400
    ld.d    $t2, $a1, (12*8)
    st.d    $t2, $a0, 408
    ld.d    $t2, $a1, (13*8)
    st.d    $t2, $a0, 416
    ld.d    $t2, $a1, (14*8)
    st.d    $t2, $a0, 424
    ld.d    $t2, $a1, (15*8)
    st.d    $t2, $a0, 432
    ld.d    $t2, $a1, (16*8)
    st.d    $t2, $a0, 440
    ld.d    $t2, $a1, (17*8)
    st.d    $t2, $a0, 448
    ld.d    $t2, $a1, (18*8)
    st.d    $t2, $a0, 456
    ld.d    $t2, $a1, (19*8)
    st.d    $t2, $a0, 464
    ld.d    $t2, $a1, (20*8)
    st.d    $t2, $a0, 472
    ld.d    $t2, $a1, (21*8)
    st.d    $t2, $a0, 480
    ld.d    $t2, $a1, (22*8)
    st.d    $t2, $a0, 488
    ld.d    $t2, $a1, (23*8)
    st.d    $t2, $a0, 496
    ld.d    $t2, $a1, (24*8)
    st.d    $t2, $a0, 504
    ld.d    $t2, $a1, (25*8)
    st.d    $t2, $a0, 512
    ld.d    $t2, $a1, (26*8)
    st.d    $t2, $a0, 520
    ld.d    $t2, $a1, (27*8)
    st.d    $t2, $a0, 528
    ld.d    $t2, $a1, (28*8)
    st.d    $t2, $a0, 536
    ld.d    $t2, $a1, (29*8)
    st.d    $t2, $a0, 544
    ld.d    $t2, $a1, (30*8)
    st.d    $t2, $a0, 552
    ld.d    $t2, $a1, (31*8)
    st.d    $t2, $a0, 560
    st.d    $zero, $a0, 568         /* mc_flags | _mc_pad */

    /* magic @ +576, saved_status @ +584 */
    ld.d    $t2, $a2, 64
    st.d    $t2, $a0, 576
    ld.d    $t2, $a1, (33*8)        /* tf->prmd */
    st.d    $t2, $a0, 584

    st.d    $zero, $t8, 0
    move    $a0, $zero
    jr      $ra

.L_sfw_fault:
    la.local $t8, g_uaccess_fixup_pc
    st.d    $zero, $t8, 0
    li.d    $a0, -14
    jr      $ra

/*
 * int arch_sigframe_read(const void *usp, trapframe_t *tf, uint64_t out_hdr[5])
 * On entry: out_hdr[0] holds expected SIGFRAME_MAGIC.
 * On success: restores tf->era and tf->regs[0..31], fills out_hdr[0..4] =
 *   {uc_stack_sp, uc_stack_flags, uc_stack_size, uc_sigmask[0], saved_status}, returns 0.
 * Returns -14 (-EFAULT) on fault or bad magic.
 */
.balign 64
.global arch_sigframe_read
arch_sigframe_read:
    la.local $t0, .L_sfr_fault
    la.local $t8, g_uaccess_fixup_pc
    st.d    $t0, $t8, 0

    ld.d    $t2, $a0, 576
    ld.d    $t3, $a2, 0
    bne     $t2, $t3, .L_sfr_bad
    ld.d    $t2, $a0, 584
    st.d    $t2, $a2, 32            /* out_hdr[4] = saved_status */

    ld.d    $t2, $a0, 144
    st.d    $t2, $a2,  0            /* out_hdr[0] = uc_stack_sp */
    ld.d    $t2, $a0, 152
    st.d    $t2, $a2,  8            /* out_hdr[1] = uc_stack_flags */
    ld.d    $t2, $a0, 160
    st.d    $t2, $a2, 16            /* out_hdr[2] = uc_stack_size */
    ld.d    $t2, $a0, 168
    st.d    $t2, $a2, 24            /* out_hdr[3] = uc_sigmask[0] */

    ld.d    $t2, $a0, 304
    st.d    $t2, $a1, (32*8)        /* tf->era */
    st.d    $zero, $a1, 0           /* tf->regs[0] = 0 */
    ld.d    $t2, $a0, 320
    st.d    $t2, $a1,  (1*8)
    ld.d    $t2, $a0, 328
    st.d    $t2, $a1,  (2*8)
    ld.d    $t2, $a0, 336
    st.d    $t2, $a1,  (3*8)
    ld.d    $t2, $a0, 344
    st.d    $t2, $a1,  (4*8)
    ld.d    $t2, $a0, 352
    st.d    $t2, $a1,  (5*8)
    ld.d    $t2, $a0, 360
    st.d    $t2, $a1,  (6*8)
    ld.d    $t2, $a0, 368
    st.d    $t2, $a1,  (7*8)
    ld.d    $t2, $a0, 376
    st.d    $t2, $a1,  (8*8)
    ld.d    $t2, $a0, 384
    st.d    $t2, $a1,  (9*8)
    ld.d    $t2, $a0, 392
    st.d    $t2, $a1, (10*8)
    ld.d    $t2, $a0, 400
    st.d    $t2, $a1, (11*8)
    ld.d    $t2, $a0, 408
    st.d    $t2, $a1, (12*8)
    ld.d    $t2, $a0, 416
    st.d    $t2, $a1, (13*8)
    ld.d    $t2, $a0, 424
    st.d    $t2, $a1, (14*8)
    ld.d    $t2, $a0, 432
    st.d    $t2, $a1, (15*8)
    ld.d    $t2, $a0, 440
    st.d    $t2, $a1, (16*8)
    ld.d    $t2, $a0, 448
    st.d    $t2, $a1, (17*8)
    ld.d    $t2, $a0, 456
    st.d    $t2, $a1, (18*8)
    ld.d    $t2, $a0, 464
    st.d    $t2, $a1, (19*8)
    ld.d    $t2, $a0, 472
    st.d    $t2, $a1, (20*8)
    ld.d    $t2, $a0, 480
    st.d    $t2, $a1, (21*8)
    ld.d    $t2, $a0, 488
    st.d    $t2, $a1, (22*8)
    ld.d    $t2, $a0, 496
    st.d    $t2, $a1, (23*8)
    ld.d    $t2, $a0, 504
    st.d    $t2, $a1, (24*8)
    ld.d    $t2, $a0, 512
    st.d    $t2, $a1, (25*8)
    ld.d    $t2, $a0, 520
    st.d    $t2, $a1, (26*8)
    ld.d    $t2, $a0, 528
    st.d    $t2, $a1, (27*8)
    ld.d    $t2, $a0, 536
    st.d    $t2, $a1, (28*8)
    ld.d    $t2, $a0, 544
    st.d    $t2, $a1, (29*8)
    ld.d    $t2, $a0, 552
    st.d    $t2, $a1, (30*8)
    ld.d    $t2, $a0, 560
    st.d    $t2, $a1, (31*8)

    st.d    $zero, $t8, 0
    move    $a0, $zero
    jr      $ra

.L_sfr_bad:
    st.d    $zero, $t8, 0
    li.d    $a0, -14
    jr      $ra

.L_sfr_fault:
    la.local $t8, g_uaccess_fixup_pc
    st.d    $zero, $t8, 0
    li.d    $a0, -14
    jr      $ra
