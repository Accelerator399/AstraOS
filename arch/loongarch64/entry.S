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
    /* $sp is now kernel_sp, SAVE0 holds user_sp */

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
    /* Restore PRMD & ERA */
    ld.d    $t0, $sp, (32*8)
    csrwr   $t0, CSR_ERA
    ld.d    $t0, $sp, (33*8)
    /* Check PPLV (bits [1:0] of PRMD) BEFORE csrwr overwrites $t0! */
    andi    $t1, $t0, 0x3
    csrwr   $t0, CSR_PRMD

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
