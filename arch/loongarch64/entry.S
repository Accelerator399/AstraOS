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
    lddir   $t0, $t0, 2         /* L2 -> L1 PA (PGDL/PGDH always non-zero) */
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

    addi.d  $t2, $t0, -2
    blt     $zero, $t2, _la_fast_tag3plus /* tag 3..8 (sigaction, sigprocmask, unlinkat, openat, sigreturn, kill) */
    bnez    $t2, _la_fast_c_go            /* tag 1 -> C fast path */
    /* Tag 2: fd0 vnode/pipe syscalls; bail cheaply if fd is socket/epoll/etc. */
    li.w    $t2, 512                /* MAX_FD */
    bgeu    $a0, $t2, _la_fast_bail
    ld.d    $t2, $t1, 64            /* cur->fdt */
    beqz    $t2, _la_fast_bail
    slli.d  $t0, $a0, 4             /* sizeof(fd_entry_t) == 16; keep $t1 = cur */
    add.d   $t2, $t2, $t0
    ld.d    $t2, $t2, 0             /* fdt->entries[$a0].file */
    beqz    $t2, _la_fast_bail
    ld.wu   $t0, $t2, 0             /* file->type: FILE_TYPE_VNODE (0) or FILE_TYPE_PIPE (1) */
    beqz    $t0, 1f
    addi.d  $t0, $t0, -1
    bnez    $t0, _la_fast_bail
    b       _la_fast_pipe           /* PIPE -> direct pipe_read_fast / pipe_write_fast */
1:
    ld.d    $t0, $t2, 24            /* file->vn */
    beqz    $t0, _la_fast_c_go
    addi.d  $t1, $a7, -57           /* SYS_close */
    beqz    $t1, _la_leaf_close
    addi.d  $t1, $a7, -80           /* SYS_fstat */
    bnez    $t1, 2f
    b       _la_leaf_fstat
2:
    ld.bu   $t1, $t0, 76            /* vn->fast_dev: 0=normal, 1=/dev/null, 2=/dev/zero */
    bnez    $t1, _la_leaf_fastdev
    addi.d  $t1, $a7, -62           /* SYS_lseek */
    beqz    $t1, _la_leaf_lseek
    addi.d  $t1, $a7, -63           /* SYS_read */
    beqz    $t1, _la_leaf_ext4_rw
    addi.d  $t1, $a7, -64           /* SYS_write */
    beqz    $t1, _la_leaf_ext4_or_tmpfs_write
    addi.d  $t1, $a7, -67           /* SYS_pread64 */
    beqz    $t1, _la_leaf_ext4_rw
    addi.d  $t1, $a7, -68           /* SYS_pwrite64 */
    beqz    $t1, _la_leaf_ext4_rw
    b       _la_fast_c_go

/* Pure-asm leaf fast path for SYS_lseek(fd, off, whence) on regular files (SEEK_SET / SEEK_CUR) */
_la_leaf_lseek:
    ld.wu   $t1, $t0, 8             /* vn->mode */
    srli.d  $t1, $t1, 12
    addi.d  $t1, $t1, -8            /* S_ISREG */
    bnez    $t1, _la_fast_c_go
    beqz    $a2, 1f                 /* SEEK_SET (0) */
    addi.d  $t1, $a2, -1            /* SEEK_CUR (1) */
    bnez    $t1, _la_fast_c_go
    ld.d    $t1, $t2, 16            /* f->offset */
    add.d   $t1, $t1, $a1
    blt     $t1, $zero, _la_fast_c_go
    st.d    $t1, $t2, 16
    move    $a0, $t1
    b       _la_leaf_ret_fast
1:
    blt     $a1, $zero, _la_fast_c_go
    st.d    $a1, $t2, 16
    move    $a0, $a1
    b       _la_leaf_ret_fast

_la_leaf_ext4_or_tmpfs_write:
    ld.d    $t1, $t0, 80            /* vn->ops */
    st.d    $t3, $sp, 24            /* borrow spare slot in 32B frame */
    la.local $t3, g_ext4_vnode_ops
    beq     $t1, $t3, 1f
    ld.d    $t3, $sp, 24
    b       _la_leaf_tmpfs_write
1:
    ld.d    $t3, $sp, 24
    /* fall through to _la_leaf_ext4_rw */

/* Pure-asm lean inline-copy leaf fast path for cached single-block Ext4 read/write/pread64/pwrite64.
 * Covers 64B-multiple, 8B-aligned transfers (all iozone 1 KiB / 4 KiB records) with LASX 256B copy,
 * minimal 128B frame, and zero arch_uaccess_copy call overhead.
 * Inputs: $t2 = file_t *f, $t0 = vnode_t *vn, $a7 in {63, 64, 67, 68}. */
.balign 16
_la_leaf_ext4_rw:
    ld.d    $t1, $t0, 80            /* vn->ops == &g_ext4_vnode_ops */
    la.local $t0, g_ext4_vnode_ops
    bne     $t1, $t0, _la_fast_c_go
    ld.d    $t0, $t2, 24            /* reload vn */
    ld.wu   $t1, $t0, 8             /* vn->mode: S_ISREG */
    srli.d  $t1, $t1, 12
    addi.d  $t1, $t1, -8
    bnez    $t1, _la_fast_c_go
    ld.wu   $t1, $t0, 116           /* vn->shared_map_pages == 0 */
    bnez    $t1, _la_fast_c_go
    ld.bu   $t1, $t0, 121           /* vn->ro_cached == 0 */
    bnez    $t1, _la_fast_c_go
    la.local $t1, g_inotify_active
    ld.wu   $t1, $t1, 0
    bnez    $t1, _la_fast_c_go
    /* Validate len: 64 <= $a2 <= 4096 and ($a2 & 63) == 0 */
    beqz    $a2, _la_fast_c_go
    andi    $t1, $a2, 63
    bnez    $t1, _la_fast_c_go
    li.w    $t1, 4096
    bltu    $t1, $a2, _la_fast_c_go
    /* Validate ubuf: 8B-aligned and 4096 <= $a1 < 0x3FFFFFE000 */
    andi    $t1, $a1, 7
    bnez    $t1, _la_fast_c_go
    li.w    $t1, 4096
    bltu    $a1, $t1, _la_fast_c_go
    srli.d  $t1, $a1, 13
    addi.d  $t1, $t1, 1
    srli.d  $t1, $t1, 25
    bnez    $t1, _la_fast_c_go
    /* Check f->flags according to read/write */
    ld.wu   $t1, $t2, 4             /* f->flags */
    addi.d  $t0, $a7, -64
    beqz    $t0, .Lla_e4_chk_wr
    addi.d  $t0, $a7, -68
    beqz    $t0, .Lla_e4_chk_wr
    /* read / pread64: (flags & 3) != 1 && !(flags & O_PATH) */
    andi    $t0, $t1, 3
    addi.d  $t0, $t0, -1
    beqz    $t0, _la_fast_c_go
    li.w    $t0, 0x200000
    and     $t0, $t1, $t0
    bnez    $t0, _la_fast_c_go
    b       .Lla_e4_flags_ok
.Lla_e4_chk_wr:
    /* write / pwrite64: (flags & 3) != 0 && !(flags & (O_PATH | O_APPEND)) */
    andi    $t0, $t1, 3
    beqz    $t0, _la_fast_c_go
    li.w    $t0, 0x200400
    and     $t0, $t1, $t0
    bnez    $t0, _la_fast_c_go
.Lla_e4_flags_ok:
    la.local $t0, g_rt_sec_valid
    ld.bu   $t0, $t0, 0
    beqz    $t0, _la_fast_c_go

    /* Allocate 128B frame (total 160B below kernel_sp; orig $t0..$t2 @ 128..144;
     * 80 = saved CSR_EUEN, 96..127 = saved $xr0 when saved_euen & 1). */
    addi.d  $sp, $sp, -128
    st.d    $t3, $sp, 24
    st.d    $t4, $sp, 32
    st.d    $t5, $sp, 40
    st.d    $t6, $sp, 48
    st.d    $s0, $sp, 56
    st.d    $s1, $sp, 64
    st.d    $s2, $sp, 72

    move    $s0, $t2                /* $s0 = f */
    ld.d    $s1, $s0, 24            /* $s1 = vn */
    ld.d    $t2, $s1, 96            /* $t2 = ed = vn->fs_data */
    beqz    $t2, .Lla_e4_bail

    /* Compute off into $t1 */
    addi.d  $t0, $a7, -67
    beqz    $t0, .Lla_e4_use_a3
    addi.d  $t0, $a7, -68
    beqz    $t0, .Lla_e4_use_a3
    ld.d    $t1, $s0, 16            /* f->offset */
    b       .Lla_e4_off_ok
.Lla_e4_use_a3:
    move    $t1, $a3
.Lla_e4_off_ok:
    blt     $t1, $zero, .Lla_e4_bail
    /* boff = $t1 & 4095; require (boff & 7) == 0 && boff + len <= 4096 */
    andi    $t0, $t1, 4095
    andi    $t3, $t0, 7
    bnez    $t3, .Lla_e4_bail
    add.d   $t3, $t0, $a2
    li.w    $t4, 4096
    bltu    $t4, $t3, .Lla_e4_bail

    /* For read/pread64: require off < vn->size && off + len <= vn->size */
    addi.d  $t3, $a7, -63
    beqz    $t3, .Lla_e4_chk_sz
    addi.d  $t3, $a7, -67
    beqz    $t3, .Lla_e4_chk_sz
    b       .Lla_e4_sz_ok
.Lla_e4_chk_sz:
    ld.d    $t3, $s1, 40            /* vn->size */
    bge     $t1, $t3, .Lla_e4_bail
    add.d   $t4, $t1, $a2
    blt     $t3, $t4, .Lla_e4_bail
.Lla_e4_sz_ok:
    /* Check ed->bc_gen == g_bcache_evict_gen and lookup b = ed->bc_ptrs[lblk] */
    la.local $t3, g_bcache_evict_gen
    ld.d    $t3, $t3, 0
    ld.d    $t4, $t2, 160           /* ed->bc_gen */
    bne     $t3, $t4, .Lla_e4_bail
    srli.d  $t3, $t1, 12            /* lblk */
    ld.wu   $t4, $t2, 168           /* ed->bc_cap */
    bgeu    $t3, $t4, .Lla_e4_bail
    ld.d    $t4, $t2, 176           /* ed->bc_ptrs */
    beqz    $t4, .Lla_e4_bail
    slli.d  $t3, $t3, 3
    add.d   $t4, $t4, $t3
    ld.d    $s2, $t4, 0             /* $s2 = b */
    beqz    $s2, .Lla_e4_bail

    /* Check cached realtime second is still valid */
    rdtime.d $t3, $zero
    la.local $t4, g_rt_next_sec_ticks
    ld.d    $t4, $t4, 0
    sub.d   $t4, $t4, $t3
    bge     $zero, $t4, .Lla_e4_bail

    /* Compute kernel buffer pointer kptr = b->data + boff */
    ld.d    $t4, $s2, 16            /* b->data */
    add.d   $t4, $t4, $t0           /* $t4 = kptr */

    /* Save CSR_ERA, CSR_PRMD, CSR_SAVE0 and zero CSR_SAVE0 so nested faults run as kernel traps */
    csrrd   $t3, CSR_ERA
    st.d    $t3, $sp, 0
    csrrd   $t3, CSR_PRMD
    st.d    $t3, $sp, 8
    move    $t3, $zero
    csrwr   $t3, CSR_SAVE0
    st.d    $t3, $sp, 16            /* user_sp */

    /* Select copy direction: $t3 = dst, $t4 = src */
    addi.d  $t5, $a7, -63
    beqz    $t5, .Lla_e4_dir_rd
    addi.d  $t5, $a7, -67
    beqz    $t5, .Lla_e4_dir_rd
    move    $t3, $t4                /* dst = kptr */
    move    $t4, $a1                /* src = ubuf */
    b       .Lla_e4_copy_sel
.Lla_e4_dir_rd:
    move    $t3, $a1                /* dst = ubuf */
    /* $t4 already = kptr (src) */
.Lla_e4_copy_sel:
    la.local $t0, g_la_has_lasx
    ld.wu   $t0, $t0, 0
    beqz    $t0, .Lla_e4_sc_start

    /* LASX 256-byte/64-byte inline copy */
    csrrd   $t5, CSR_EUEN
    st.d    $t5, $sp, 80            /* saved CSR_EUEN */
    ori     $t6, $t5, 0x7
    csrwr   $t6, CSR_EUEN
    andi    $t6, $t5, 1             /* CSR_EUEN.FPE set => preserve $xr0 */
    beqz    $t6, 1f
    xvst    $xr0, $sp, 96
1:
    la.local $t5, .Lla_e4_lasx_fault
    la.local $t0, g_uaccess_fixup_pc
    st.d    $t5, $t0, 0

    move    $t6, $a2                /* remaining bytes (multiple of 64) */
    srli.d  $t5, $t6, 8             /* count of 256B blocks */
    beqz    $t5, .Lla_e4_lasx_64_chk
    slli.d  $t5, $t5, 8
    add.d   $t5, $t3, $t5
    andi    $t6, $t6, 255
.Lla_e4_lasx_256:
    xvld    $xr0, $t4,   0
    xvst    $xr0, $t3,   0
    xvld    $xr0, $t4,  32
    xvst    $xr0, $t3,  32
    xvld    $xr0, $t4,  64
    xvst    $xr0, $t3,  64
    xvld    $xr0, $t4,  96
    xvst    $xr0, $t3,  96
    xvld    $xr0, $t4, 128
    xvst    $xr0, $t3, 128
    xvld    $xr0, $t4, 160
    xvst    $xr0, $t3, 160
    xvld    $xr0, $t4, 192
    xvst    $xr0, $t3, 192
    xvld    $xr0, $t4, 224
    xvst    $xr0, $t3, 224
    addi.d  $t4, $t4, 256
    addi.d  $t3, $t3, 256
    bne     $t3, $t5, .Lla_e4_lasx_256
.Lla_e4_lasx_64_chk:
    beqz    $t6, .Lla_e4_lasx_ok
    add.d   $t5, $t3, $t6
.Lla_e4_lasx_64:
    xvld    $xr0, $t4,  0
    xvst    $xr0, $t3,  0
    xvld    $xr0, $t4, 32
    xvst    $xr0, $t3, 32
    addi.d  $t4, $t4, 64
    addi.d  $t3, $t3, 64
    bne     $t3, $t5, .Lla_e4_lasx_64
.Lla_e4_lasx_ok:
    st.d    $zero, $t0, 0           /* disarm g_uaccess_fixup_pc */
    ld.d    $t5, $sp, 80            /* restore $xr0 if saved, then CSR_EUEN */
    andi    $t6, $t5, 1
    beqz    $t6, 2f
    xvld    $xr0, $sp, 96
2:
    csrwr   $t5, CSR_EUEN
    b       .Lla_e4_commit

.Lla_e4_sc_start:
    la.local $t5, .Lla_e4_sc_fault
    la.local $t0, g_uaccess_fixup_pc
    st.d    $t5, $t0, 0
    add.d   $t5, $t3, $a2
.Lla_e4_sc_64:
    ld.d    $t6, $t4,  0
    st.d    $t6, $t3,  0
    ld.d    $t6, $t4,  8
    st.d    $t6, $t3,  8
    ld.d    $t6, $t4, 16
    st.d    $t6, $t3, 16
    ld.d    $t6, $t4, 24
    st.d    $t6, $t3, 24
    ld.d    $t6, $t4, 32
    st.d    $t6, $t3, 32
    ld.d    $t6, $t4, 40
    st.d    $t6, $t3, 40
    ld.d    $t6, $t4, 48
    st.d    $t6, $t3, 48
    ld.d    $t6, $t4, 56
    st.d    $t6, $t3, 56
    addi.d  $t4, $t4, 64
    addi.d  $t3, $t3, 64
    bne     $t3, $t5, .Lla_e4_sc_64
    st.d    $zero, $t0, 0           /* disarm g_uaccess_fixup_pc */

.Lla_e4_commit:
    /* Copy succeeded! Commit metadata ($t1 = off, $t2 = ed, $s0 = f, $s1 = vn, $s2 = b) */
    la.local $t4, g_rt_sec_cached
    ld.d    $t4, $t4, 0

    addi.d  $t0, $a7, -63
    beqz    $t0, .Lla_e4_commit_rd
    addi.d  $t0, $a7, -67
    beqz    $t0, .Lla_e4_commit_prd
    /* Write / pwrite64 commit */
    ld.bu   $t0, $s2, 24            /* b->dirty */
    bnez    $t0, 1f
    li.w    $t0, 1
    st.b    $t0, $s2, 24
1:
    add.d   $t3, $t1, $a2           /* end = off + len */
    ld.d    $t0, $s1, 40            /* vn->size */
    bge     $t0, $t3, 2f
    st.d    $t3, $s1, 40
2:
    st.d    $t4, $s1, 56            /* vn->mtime */
    st.d    $t4, $s1, 64            /* vn->ctime */
    li.w    $t0, 1
    st.b    $t0, $t2, 132           /* ed->dirty = true */
    addi.d  $t0, $a7, -64
    bnez    $t0, .Lla_e4_done
    st.d    $t3, $s0, 16
    b       .Lla_e4_done

.Lla_e4_commit_rd:
    add.d   $t3, $t1, $a2
    st.d    $t3, $s0, 16            /* f->offset += len */
.Lla_e4_commit_prd:
    ld.wu   $t0, $s0, 4             /* f->flags */
    li.w    $t3, 0x40000            /* O_NOATIME */
    and     $t0, $t0, $t3
    bnez    $t0, .Lla_e4_done
    ld.d    $t0, $s1, 48            /* vn->atime */
    ld.d    $t3, $s1, 56            /* vn->mtime */
    bge     $t3, $t0, 1f
    ld.d    $t3, $s1, 64            /* vn->ctime */
    blt     $t3, $t0, .Lla_e4_done
1:
    st.d    $t4, $s1, 48
.Lla_e4_done:
    move    $a0, $a2                /* return len */
    ld.d    $t0, $sp, 0
    addi.d  $t0, $t0, 4
    csrwr   $t0, CSR_ERA
    ld.d    $t0, $sp, 8
    csrrd   $t1, CSR_PRMD
    beq     $t0, $t1, 1f
    csrwr   $t0, CSR_PRMD
1:
    addi.d  $t0, $sp, 160
    csrwr   $t0, CSR_SAVE0          /* restore SAVE0 = kernel_sp */
    ld.d    $t3, $sp, 24
    ld.d    $t4, $sp, 32
    ld.d    $t5, $sp, 40
    ld.d    $t6, $sp, 48
    ld.d    $s0, $sp, 56
    ld.d    $s1, $sp, 64
    ld.d    $s2, $sp, 72
    ld.d    $t0, $sp, 128
    ld.d    $t1, $sp, 136
    ld.d    $t2, $sp, 144
    ld.d    $sp, $sp, 16            /* $sp = user_sp */
    ertn

.Lla_e4_lasx_fault:
    ld.d    $t5, $sp, 80
    andi    $t6, $t5, 1
    beqz    $t6, 1f
    xvld    $xr0, $sp, 96
1:
    csrwr   $t5, CSR_EUEN
.Lla_e4_sc_fault:
    la.local $t0, g_uaccess_fixup_pc
    st.d    $zero, $t0, 0
    ld.d    $t0, $sp, 0
    csrrd   $t1, CSR_ERA
    beq     $t0, $t1, 1f
    csrwr   $t0, CSR_ERA
1:
    ld.d    $t0, $sp, 8
    csrrd   $t1, CSR_PRMD
    beq     $t0, $t1, 2f
    csrwr   $t0, CSR_PRMD
2:
    ld.d    $t0, $sp, 16
    csrwr   $t0, CSR_SAVE0
.Lla_e4_bail:
    ld.d    $t3, $sp, 24
    ld.d    $t4, $sp, 32
    ld.d    $t5, $sp, 40
    ld.d    $t6, $sp, 48
    ld.d    $s0, $sp, 56
    ld.d    $s1, $sp, 64
    ld.d    $s2, $sp, 72
    addi.d  $sp, $sp, 128
    b       _la_fast_c_go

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

    /* Save/restore $r2 (tp) & $r21 (per-cpu/reserved) across C call in case a blocking
     * fast syscall context-switches to another user process (arch_context_switch skips them). */
    addi.d  $sp, $sp, -16
    st.d    $r2, $sp, 0
    st.d    $r21, $sp, 8
    bl      fast_syscall_dispatch
    ld.d    $r2, $sp, 0
    ld.d    $r21, $sp, 8
    addi.d  $sp, $sp, 16

_la_fast_c_after_call:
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
    b       _la_leaf_ret_fast
1:
    ld.w    $a0, $t1, 8             /* SYS_getppid -> ppid (+8) */
    b       _la_leaf_ret_fast
2:
    ld.w    $a0, $t1, 4             /* SYS_getpid -> tgid (+4) */
_la_leaf_ret_fast:
    csrrd   $t0, CSR_ERA
    addi.d  $t0, $t0, 4
    csrwr   $t0, CSR_ERA

    ld.d    $t0, $sp, 0
    ld.d    $t1, $sp, 8
    ld.d    $t2, $sp, 16
    addi.d  $sp, $sp, 32
    csrwr   $sp, CSR_SAVE0          /* $sp = user_sp, SAVE0 = kernel_sp */
    ertn

/* Pure-asm leaf fast path for SYS_close(fd) on clean regular vnode files */
_la_leaf_close:
    /* $a0 = fd (< 512), $t0 = vn (!= NULL), $t2 = file_t *f (FILE_TYPE_VNODE) */
    ld.hu   $t1, $t2, 12            /* is_memfd | pm_qos_dma_zero */
    bnez    $t1, _la_fast_c_go
    ld.wu   $t1, $t2, 8             /* f->refcount */
    addi.d  $t1, $t1, -1
    bnez    $t1, _la_fast_c_go
    ld.d    $t1, $t0, 104           /* vn->lease_file */
    beq     $t1, $t2, _la_fast_c_go
    la.local $t1, g_flock_count
    ld.wu   $t1, $t1, 0
    bnez    $t1, _la_fast_c_go
    la.local $t1, g_inotify_active
    ld.wu   $t1, $t1, 0
    bnez    $t1, _la_fast_c_go
    ld.wu   $t1, $t0, 72            /* vn->refcount */
    addi.d  $t1, $t1, -1
    bge     $zero, $t1, _la_fast_c_go /* refcount <= 1 -> C vnode_unref */

    /* Commit point: decrement vn->refcount and recycle file_t onto g_file_free */
    st.w    $t1, $t0, 72
    la.local $t1, g_file_free
    ld.d    $t0, $t1, 0
    st.d    $t0, $t2, 24            /* f->vn = (vnode_t *)g_file_free */
    st.d    $t2, $t1, 0             /* g_file_free = f */

    st.d    $t3, $sp, 24            /* borrow unused slot in 32B frame */
    la.local $t0, g_current
    ld.d    $t0, $t0, 0
    ld.d    $t0, $t0, 64            /* $t0 = cur->fdt */
    slli.d  $t1, $a0, 4
    add.d   $t3, $t0, $t1           /* $t3 = &fdt->entries[fd] */
    st.d    $zero, $t3, 0           /* entries[fd].file = NULL */
    st.w    $zero, $t3, 8           /* entries[fd].fd_flags = 0 */
    li.w    $t1, 8192
    add.d   $t1, $t0, $t1           /* $t1 = &fdt->vnode_mask[0] */
    ld.w    $t2, $t1, 72            /* fdt->first_free_fd */
    bge     $a0, $t2, 1f
    st.w    $a0, $t1, 72
1:
    ld.w    $t2, $t1, 68            /* fdt->max_fd */
    addi.d  $t0, $a0, 1
    bne     $t0, $t2, 3f
    move    $t2, $a0                /* m = fd */
2:
    beqz    $t2, 4f
    addi.d  $t3, $t3, -16           /* &entries[m - 1] */
    ld.d    $t0, $t3, 0
    bnez    $t0, 4f
    addi.d  $t2, $t2, -1
    b       2b
4:
    st.w    $t2, $t1, 68            /* fdt->max_fd = m */
3:
    srli.d  $t2, $a0, 6
    slli.d  $t2, $t2, 3
    add.d   $t2, $t1, $t2           /* &vnode_mask[fd >> 6] */
    ld.d    $t3, $t2, 0
    li.w    $t0, 1
    sll.d   $t0, $t0, $a0           /* 1ULL << (fd & 63) */
    nor     $t0, $t0, $zero
    and     $t3, $t3, $t0
    st.d    $t3, $t2, 0
    ld.d    $t3, $sp, 24
    move    $a0, $zero
    b       _la_leaf_ret_fast

/* Pure-asm leaf fast paths for /dev/null & /dev/zero read/write, unlinkat, sigaction, sigprocmask */
_la_leaf_fastdev:
    /* $t2 = file_t *f, $t1 = vn->fast_dev (1=/dev/null, 2=/dev/zero) */
    addi.d  $t0, $a7, -64           /* SYS_write */
    beqz    $t0, _la_leaf_dev_write
    addi.d  $t0, $a7, -63           /* SYS_read */
    bnez    $t0, _la_fast_c_go
    la.local $t0, g_inotify_active
    ld.wu   $t0, $t0, 0
    bnez    $t0, _la_fast_c_go
    ld.wu   $t0, $t2, 4             /* f->flags */
    li.w    $t2, 0x200001           /* O_PATH | O_WRONLY */
    and     $t2, $t0, $t2
    bnez    $t2, _la_fast_c_go
    beqz    $a2, _la_fast_c_go
    li.w    $t0, 4096
    bltu    $a1, $t0, _la_fast_c_go
    li.d    $t0, -1
    srli.d  $t0, $t0, 38
    slli.d  $t0, $t0, 12            /* USER_VA_MAX = 0x3FFFFFF000 */
    bgeu    $a1, $t0, _la_fast_c_go
    addi.d  $t2, $t1, -2            /* fast_dev == 2 (/dev/zero)? */
    beqz    $t2, _la_leaf_zero_read
    sub.d   $t0, $t0, $a1
    bltu    $t0, $a2, _la_fast_c_go
    move    $a0, $zero
    b       _la_leaf_ret_fast
_la_leaf_zero_read:
    addi.d  $t2, $a2, -1            /* 1-byte read from /dev/zero */
    bnez    $t2, _la_fast_c_go
    addi.d  $sp, $sp, -32           /* total 64B below kernel_sp */
    csrrd   $t0, CSR_ERA
    st.d    $t0, $sp, 0
    csrrd   $t0, CSR_PRMD
    st.d    $t0, $sp, 8
    move    $t0, $zero
    csrwr   $t0, CSR_SAVE0
    st.d    $t0, $sp, 16            /* user_sp */
    la.local $t0, _la_leaf_uac_efault
    la.local $t1, g_uaccess_fixup_pc
    st.d    $t0, $t1, 0
    st.b    $zero, $a1, 0
    st.d    $zero, $t1, 0
    li.w    $a0, 1
    b       _la_leaf_uac_ret

_la_leaf_dev_write:
    la.local $t0, g_inotify_active
    ld.wu   $t0, $t0, 0
    bnez    $t0, _la_fast_c_go
    ld.wu   $t0, $t2, 4             /* f->flags */
    li.w    $t2, 0x200000           /* O_PATH */
    and     $t2, $t0, $t2
    bnez    $t2, _la_fast_c_go
    andi    $t0, $t0, 3             /* O_ACCMODE */
    beqz    $t0, _la_fast_c_go      /* O_RDONLY -> C (-EBADF) */
    beqz    $a2, _la_fast_c_go
    li.w    $t0, 4096
    bltu    $a1, $t0, _la_fast_c_go
    li.d    $t0, -1
    srli.d  $t0, $t0, 38
    slli.d  $t0, $t0, 12            /* USER_VA_MAX */
    bgeu    $a1, $t0, _la_fast_c_go
    sub.d   $t0, $t0, $a1
    bltu    $t0, $a2, _la_fast_c_go
    move    $a0, $a2
    b       _la_leaf_ret_fast

/* Pure-asm leaf fast path for SYS_write($a0=fd, $a1=ubuf, $a2=len) on clean sparse tmpfs vnodes
 * when 129 <= len <= 65536 and buffer is all-zero (O(pages) zero-page PTE check + inline scalar/LASX scan).
 * Inputs: $t2 = file_t *f, $t0 = vnode_t *vn (vn->fast_dev == 0), $a7 == 64. */
.balign 16
_la_leaf_tmpfs_write:
    ld.d    $t1, $t0, 80            /* vn->ops */
    la.local $t0, g_tmpfs_ops
    bne     $t1, $t0, _la_fast_c_go
    ld.bu   $t1, $t2, 12            /* f->is_memfd */
    bnez    $t1, _la_fast_c_go
    ld.wu   $t1, $t2, 4             /* f->flags */
    andi    $t0, $t1, 3             /* O_ACCMODE */
    beqz    $t0, _la_fast_c_go      /* O_RDONLY -> C (-EBADF) */
    li.w    $t0, 0x200400           /* O_PATH | O_APPEND */
    and     $t0, $t1, $t0
    bnez    $t0, _la_fast_c_go
    ld.d    $t1, $t2, 176           /* f->mount_flags */
    andi    $t1, $t1, 1             /* MS_RDONLY */
    bnez    $t1, _la_fast_c_go
    addi.d  $t1, $a2, -129
    li.w    $t0, 65408              /* 129 <= len <= 65536 */
    bgeu    $t1, $t0, _la_fast_c_go
    li.w    $t0, 4096
    bltu    $a1, $t0, _la_fast_c_go
    li.d    $t0, -1
    srli.d  $t0, $t0, 38
    slli.d  $t0, $t0, 12            /* USER_VA_MAX = 0x3FFFFFF000 */
    bgeu    $a1, $t0, _la_fast_c_go
    sub.d   $t0, $t0, $a1
    bltu    $t0, $a2, _la_fast_c_go
    ld.d    $t1, $t2, 16            /* off = f->offset */
    blt     $t1, $zero, _la_fast_c_go
    add.d   $t0, $t1, $a2           /* end = off + len */
    srli.d  $t0, $t0, 36            /* end < 64 GiB (TMPFS_MAX_SIZE) */
    bnez    $t0, _la_fast_c_go
    ld.d    $t0, $t2, 24            /* vn = f->vn */
    ld.wu   $t1, $t0, 8             /* vn->mode */
    srli.d  $t1, $t1, 12
    addi.d  $t1, $t1, -8            /* S_IFREG */
    bnez    $t1, _la_fast_c_go
    ld.d    $t1, $t0, 112           /* vn->fs_flags | vn->shared_map_pages */
    bnez    $t1, _la_fast_c_go
    ld.bu   $t1, $t0, 121           /* vn->ro_cached */
    bnez    $t1, _la_fast_c_go
    ld.d    $t1, $t0, 96            /* tn = vn->fs_data */
    beqz    $t1, _la_fast_c_go
    ld.d    $t1, $t1, 8             /* tn->alloc_pages */
    bnez    $t1, _la_fast_c_go
    ld.d    $t1, $t0, 96
    ld.bu   $t1, $t1, 44            /* tn->uses_pages */
    bnez    $t1, 1f
    ld.d    $t1, $t0, 40            /* vn->size == 0 allows zero-cost promotion */
    bnez    $t1, _la_fast_c_go
1:
    la.local $t1, g_inotify_active
    ld.wu   $t1, $t1, 0
    bnez    $t1, _la_fast_c_go
    la.local $t1, g_rt_sec_valid
    ld.bu   $t1, $t1, 0
    beqz    $t1, _la_fast_c_go

    /* Allocate 80B frame (total 112B below kernel_sp; orig $t0..$t2 @ 80..96($sp)) */
    addi.d  $sp, $sp, -80
    st.d    $t3, $sp, 24
    st.d    $t4, $sp, 32
    st.d    $t5, $sp, 40
    st.d    $t6, $sp, 48
    st.d    $s0, $sp, 56
    st.d    $s1, $sp, 64
    st.d    $s2, $sp, 72
    csrrd   $t3, CSR_ERA
    st.d    $t3, $sp, 0
    csrrd   $t3, CSR_PRMD
    st.d    $t3, $sp, 8
    move    $t3, $zero
    csrwr   $t3, CSR_SAVE0
    st.d    $t3, $sp, 16            /* user_sp */
    move    $s0, $t2                /* $s0 = f */

    rdtime.d $t3, $zero
    la.local $t4, g_rt_next_sec_ticks
    ld.d    $t4, $t4, 0
    sub.d   $t4, $t4, $t3
    bge     $zero, $t4, .Lla_tw_c_fb

    /* Per-page hybrid zero check within a single 2 MiB L0 PT:
     * - Pages mapped to g_zero_page_pa are skipped in O(1).
     * - Private readable pages are scanned inline via LASX (>= 256B) or scalar.
     * - Unmapped pages / 2 MiB boundary crossings bail cleanly to C so
     *   mm_uaccess_is_zero_fast faults in g_zero_page_pa once. */
    la.local $s2, g_zero_page_pa
    ld.d    $s2, $s2, 0
    beqz    $s2, .Lla_tw_c_fb
    add.d   $s1, $a1, $a2           /* $s1 = end_va */
    addi.d  $t4, $s1, -1            /* last_byte */
    srli.d  $t3, $a1, 21
    srli.d  $t6, $t4, 21
    bne     $t3, $t6, .Lla_tw_c_fb
    la.local $t3, g_current
    ld.d    $t3, $t3, 0
    ld.d    $t3, $t3, 56            /* cur->mm */
    beqz    $t3, .Lla_tw_c_fb
    ld.d    $t3, $t3, 0             /* mm->pgtbl_pa */
    beqz    $t3, .Lla_tw_c_fb
    li.d    $t6, 9
    slli.d  $t6, $t6, 60            /* KERNEL_VBASE = 0x9000000000000000 */
    or      $t3, $t3, $t6           /* pt2 */
    srli.d  $t1, $a1, 30
    andi    $t1, $t1, 511
    slli.d  $t1, $t1, 3
    add.d   $t3, $t3, $t1
    ld.d    $t3, $t3, 0             /* e2 = pa of pt1 */
    beqz    $t3, .Lla_tw_c_fb
    or      $t3, $t3, $t6           /* pt1 */
    srli.d  $t1, $a1, 21
    andi    $t1, $t1, 511
    slli.d  $t1, $t1, 3
    add.d   $t3, $t3, $t1
    ld.d    $t3, $t3, 0             /* e1 = pa of pt0 */
    beqz    $t3, .Lla_tw_c_fb
    or      $t3, $t3, $t6           /* pt0 */
    srli.d  $t1, $a1, 12
    andi    $t1, $t1, 511
    slli.d  $t1, $t1, 3
    add.d   $t2, $t3, $t1           /* $t2 = &pt0[i0] */
    move    $t0, $a1                /* $t0 = cur_va */

.Lla_tw_page_loop:
    ld.d    $t3, $t2, 0
    andi    $t6, $t3, 0x8D          /* V(1) | PLV3(0xC) | P(0x80) */
    addi.d  $t6, $t6, -0x8D
    bnez    $t6, .Lla_tw_c_fb
    srli.d  $t6, $t3, 61            /* LA_PTE_NR (bit 61) */
    andi    $t6, $t6, 1
    bnez    $t6, .Lla_tw_c_fb
    slli.d  $t3, $t3, 16
    srli.d  $t3, $t3, 28
    slli.d  $t3, $t3, 12            /* pa = e0 & 0x0000FFFFFFFFF000 */
    srli.d  $t4, $t0, 12
    addi.d  $t4, $t4, 1
    slli.d  $t4, $t4, 12            /* pg_end = (cur_va & ~4095) + 4096 */
    bltu    $t4, $s1, 1f
    move    $t4, $s1                /* chunk_end = min(pg_end, end_va) */
1:
    beq     $t3, $s2, .Lla_tw_pg_next

    /* Private readable user page: fault-safe inline LASX / scalar scan of [$t0, $t4) */
    sub.d   $t1, $t4, $t0
    la.local $t3, .Lla_tw_fault
    la.local $t5, g_uaccess_fixup_pc
    st.d    $t3, $t5, 0
    li.w    $t4, 8
    bltu    $t1, $t4, .Lla_tw_tail1
    andi    $t3, $t0, 7
    beqz    $t3, .Lla_tw_lasx_try
.Lla_tw_align:
    ld.bu   $t3, $t0, 0
    bnez    $t3, .Lla_tw_c_fb_disarm
    addi.d  $t0, $t0, 1
    addi.d  $t1, $t1, -1
    andi    $t3, $t0, 7
    bnez    $t3, .Lla_tw_align
.Lla_tw_lasx_try:
    li.w    $t3, 256
    bltu    $t1, $t3, .Lla_tw_loop64_chk
    la.local $t3, g_la_has_lasx
    ld.wu   $t3, $t3, 0
    beqz    $t3, .Lla_tw_loop64_chk

    /* 256-bit LASX zero scan (preserves $t5 = &g_uaccess_fixup_pc, $s0..$s2, saves $t2 @ 104($sp)) */
    addi.d  $sp, $sp, -112
    csrrd   $t6, CSR_EUEN
    st.d    $t6, $sp, 96
    st.d    $t2, $sp, 104           /* preserve pt0_ptr */
    ori     $t6, $t6, 0x7
    csrwr   $t6, CSR_EUEN
    xvst    $xr0, $sp, 0
    xvst    $xr1, $sp, 32
    la.local $t2, .Lla_tw_lasx_fault
    st.d    $t2, $t5, 0

    srli.d  $t3, $t1, 7
    slli.d  $t3, $t3, 7
    add.d   $t4, $t0, $t3           /* $t4 = end128 */
    andi    $t1, $t1, 127           /* remaining < 128B */

    xvld    $xr0, $t0,  0
    xvld    $xr1, $t0, 32
    xvor.v  $xr0, $xr0, $xr1
    xvld    $xr1, $t0, 64
    xvor.v  $xr0, $xr0, $xr1
    xvld    $xr1, $t0, 96
    xvor.v  $xr0, $xr0, $xr1
    addi.d  $t0, $t0, 128
    beq     $t0, $t4, .Lla_tw_lasx_chk
    addi.d  $t2, $t4, -128
    bgeu    $t0, $t2, .Lla_tw_lasx_rem128
.Lla_tw_lasx_256:
    xvld    $xr1, $t0,   0
    xvor.v  $xr0, $xr0, $xr1
    xvld    $xr1, $t0,  32
    xvor.v  $xr0, $xr0, $xr1
    xvld    $xr1, $t0,  64
    xvor.v  $xr0, $xr0, $xr1
    xvld    $xr1, $t0,  96
    xvor.v  $xr0, $xr0, $xr1
    xvld    $xr1, $t0, 128
    xvor.v  $xr0, $xr0, $xr1
    xvld    $xr1, $t0, 160
    xvor.v  $xr0, $xr0, $xr1
    xvld    $xr1, $t0, 192
    xvor.v  $xr0, $xr0, $xr1
    xvld    $xr1, $t0, 224
    xvor.v  $xr0, $xr0, $xr1
    addi.d  $t0, $t0, 256
    bltu    $t0, $t2, .Lla_tw_lasx_256
    beq     $t0, $t4, .Lla_tw_lasx_chk
.Lla_tw_lasx_rem128:
    xvld    $xr1, $t0,  0
    xvor.v  $xr0, $xr0, $xr1
    xvld    $xr1, $t0, 32
    xvor.v  $xr0, $xr0, $xr1
    xvld    $xr1, $t0, 64
    xvor.v  $xr0, $xr0, $xr1
    xvld    $xr1, $t0, 96
    xvor.v  $xr0, $xr0, $xr1
    addi.d  $t0, $t0, 128
.Lla_tw_lasx_chk:
    xvst    $xr0, $sp, 64
    ld.d    $t3, $sp, 64
    ld.d    $t4, $sp, 72
    or      $t3, $t3, $t4
    ld.d    $t4, $sp, 80
    or      $t3, $t3, $t4
    ld.d    $t4, $sp, 88
    or      $t3, $t3, $t4
    xvld    $xr0, $sp, 0
    xvld    $xr1, $sp, 32
    ld.d    $t6, $sp, 96
    ld.d    $t2, $sp, 104           /* restore pt0_ptr */
    csrwr   $t6, CSR_EUEN
    addi.d  $sp, $sp, 112
    bnez    $t3, .Lla_tw_c_fb_disarm
    la.local $t3, .Lla_tw_fault
    st.d    $t3, $t5, 0

.Lla_tw_loop64_chk:
    srli.d  $t3, $t1, 6
    slli.d  $t3, $t3, 6
    beqz    $t3, .Lla_tw_tail8_chk
    add.d   $t4, $t0, $t3
    andi    $t1, $t1, 63
.Lla_tw_loop64:
    ld.d    $t3, $t0,  0
    ld.d    $t6, $t0,  8
    or      $t3, $t3, $t6
    ld.d    $t6, $t0, 16
    or      $t3, $t3, $t6
    ld.d    $t6, $t0, 24
    or      $t3, $t3, $t6
    ld.d    $t6, $t0, 32
    or      $t3, $t3, $t6
    ld.d    $t6, $t0, 40
    or      $t3, $t3, $t6
    ld.d    $t6, $t0, 48
    or      $t3, $t3, $t6
    ld.d    $t6, $t0, 56
    or      $t3, $t3, $t6
    bnez    $t3, .Lla_tw_c_fb_disarm
    addi.d  $t0, $t0, 64
    bltu    $t0, $t4, .Lla_tw_loop64
.Lla_tw_tail8_chk:
    li.w    $t4, 8
    bltu    $t1, $t4, .Lla_tw_tail1
.Lla_tw_tail8:
    ld.d    $t3, $t0, 0
    bnez    $t3, .Lla_tw_c_fb_disarm
    addi.d  $t0, $t0, 8
    addi.d  $t1, $t1, -8
    bgeu    $t1, $t4, .Lla_tw_tail8
.Lla_tw_tail1:
    beqz    $t1, .Lla_tw_pg_scan_ok
.Lla_tw_tail1_loop:
    ld.bu   $t3, $t0, 0
    bnez    $t3, .Lla_tw_c_fb_disarm
    addi.d  $t0, $t0, 1
    addi.d  $t1, $t1, -1
    bnez    $t1, .Lla_tw_tail1_loop
.Lla_tw_pg_scan_ok:
    st.d    $zero, $t5, 0           /* disarm g_uaccess_fixup_pc */
    addi.d  $t2, $t2, 8
    bltu    $t0, $s1, .Lla_tw_page_loop
    b       .Lla_tw_commit

.Lla_tw_pg_next:
    move    $t0, $t4
    addi.d  $t2, $t2, 8
    bltu    $t0, $s1, .Lla_tw_page_loop

.Lla_tw_commit:
    ld.d    $t0, $s0, 24            /* vn = f->vn */
    ld.d    $t1, $t0, 96            /* tn = vn->fs_data */
    li.w    $t3, 1
    st.b    $t3, $t1, 44            /* tn->uses_pages = true */
    ld.d    $t3, $s0, 16            /* off = f->offset */
    add.d   $t3, $t3, $a2           /* end = off + len */
    st.d    $t3, $s0, 16            /* f->offset = end */
    ld.d    $t4, $t0, 40            /* vn->size */
    bge     $t4, $t3, 1f
    st.d    $t3, $t0, 40            /* vn->size = end */
1:
    la.local $t4, g_rt_sec_cached
    ld.d    $t4, $t4, 0
    st.d    $t4, $t0, 56            /* vn->mtime = now */
    st.d    $t4, $t0, 64            /* vn->ctime = now */
    move    $a0, $a2
    b       .Lla_tw_ret

.Lla_tw_lasx_fault:
    xvld    $xr0, $sp, 0
    xvld    $xr1, $sp, 32
    ld.d    $t6, $sp, 96
    csrwr   $t6, CSR_EUEN
    addi.d  $sp, $sp, 112
.Lla_tw_fault:
    la.local $t5, g_uaccess_fixup_pc
    st.d    $zero, $t5, 0
    li.d    $a0, -14
.Lla_tw_ret:
    ld.d    $t0, $sp, 0
    addi.d  $t0, $t0, 4
    csrwr   $t0, CSR_ERA
    ld.d    $t0, $sp, 8
    csrrd   $t1, CSR_PRMD
    beq     $t0, $t1, 1f
    csrwr   $t0, CSR_PRMD
1:
    addi.d  $t0, $sp, 112
    csrwr   $t0, CSR_SAVE0
    ld.d    $t3, $sp, 24
    ld.d    $t4, $sp, 32
    ld.d    $t5, $sp, 40
    ld.d    $t6, $sp, 48
    ld.d    $s0, $sp, 56
    ld.d    $s1, $sp, 64
    ld.d    $s2, $sp, 72
    ld.d    $t0, $sp, 80
    ld.d    $t1, $sp, 88
    ld.d    $t2, $sp, 96
    ld.d    $sp, $sp, 16
    ertn

.Lla_tw_c_fb_disarm:
    st.d    $zero, $t5, 0
.Lla_tw_c_fb:
    ld.d    $t0, $sp, 0
    csrrd   $t1, CSR_ERA
    beq     $t0, $t1, 1f
    csrwr   $t0, CSR_ERA
1:
    ld.d    $t0, $sp, 8
    csrrd   $t1, CSR_PRMD
    beq     $t0, $t1, 2f
    csrwr   $t0, CSR_PRMD
2:
    ld.d    $t0, $sp, 16
    csrwr   $t0, CSR_SAVE0
    ld.d    $t3, $sp, 24
    ld.d    $t4, $sp, 32
    ld.d    $t5, $sp, 40
    ld.d    $t6, $sp, 48
    ld.d    $s0, $sp, 56
    ld.d    $s1, $sp, 64
    ld.d    $s2, $sp, 72
    addi.d  $sp, $sp, 80
    b       _la_fast_c_go

_la_fast_tag3plus:
    /* $t1 = cur, $t0 = tag (3=sigaction, 4=sigprocmask, 5=unlinkat, 6=openat,
     * 7=rt_sigreturn, 8=kill, 9=fstatat, 10=statx, 11=pselect6) */
    addi.d  $t2, $t0, -5
    blt     $t2, $zero, _la_fast_tag34
    beqz    $t2, _la_leaf_unlinkat
    addi.d  $t2, $t2, -1
    bnez    $t2, 1f
    b       _la_leaf_openat
1:
    addi.d  $t2, $t2, -1
    bnez    $t2, 2f
    b       _la_leaf_rt_sigreturn
2:
    addi.d  $t2, $t2, -1
    bnez    $t2, 3f
    b       _la_leaf_kill_self
3:
    addi.d  $t2, $t2, -1
    bnez    $t2, 4f
    b       _la_leaf_fstatat
4:
    addi.d  $t2, $t2, -1
    bnez    $t2, 5f
    b       _la_leaf_statx
5:
    b       _la_leaf_pselect6

_la_leaf_unlinkat:
    /* Tag 5: SYS_unlinkat($a0=dirfd, $a1=pathname, $a2=flags) pure-asm tmpfs fast path */
    bnez    $a2, _la_fast_c_go      /* flags != 0 (e.g. AT_REMOVEDIR) */
    ld.wu   $t0, $t1, 28            /* cur->fsuid == 0 */
    bnez    $t0, _la_fast_c_go
    li.w    $t0, 4096
    bltu    $a1, $t0, _la_fast_c_go
    srli.d  $t0, $a1, 13
    addi.d  $t0, $t0, 1
    srli.d  $t0, $t0, 25
    bnez    $t0, _la_fast_c_go      /* $a1 >= 0x3FFFFFE000 */
    la.local $t1, g_last_dir
    ld.d    $t0, $t1, 152           /* dir_tn = g_last_dir.fast_dir_tn (tmpfs_rw, !fs_flags, !inotify, !xattr) */
    beqz    $t0, _la_fast_c_go
    ld.hu   $t2, $t1, 184           /* prefix_len = path_len + 1 (>= 3) */
    st.d    $t3, $sp, 24            /* temporarily stash $t3 */
    andi    $t3, $a1, 4095
    add.d   $t3, $t3, $t2
    addi.d  $t3, $t3, 8
    srli.d  $t3, $t3, 12            /* ($a1 & 4095) + prefix_len + 8 <= 4095 */
    bnez    $t3, .Lla_ul_pre_bail
    ld.d    $t3, $sp, 24

    /* Allocate 64B frame (total 96B below kernel_sp; orig $t0..$t2 @ 64..80) */
    addi.d  $sp, $sp, -64
    st.d    $t3, $sp, 24
    st.d    $t4, $sp, 32
    st.d    $t5, $sp, 40
    st.d    $t6, $sp, 48
    st.d    $t0, $sp, 56            /* save dir_tn */
    csrrd   $t3, CSR_ERA
    st.d    $t3, $sp, 0
    csrrd   $t3, CSR_PRMD
    st.d    $t3, $sp, 8
    move    $t3, $zero
    csrwr   $t3, CSR_SAVE0
    st.d    $t3, $sp, 16            /* user_sp */

    la.local $t3, _la_leaf_unlink_fault
    la.local $t5, g_uaccess_fixup_pc
    st.d    $t3, $t5, 0

    /* Fast overlapping-8B prefix match for prefix_len <= 16 ($t2 already holds plen!) */
    li.w    $t6, 8
    bltu    $t2, $t6, .Lla_ul_pfx_lt8
    li.w    $t6, 16
    bltu    $t6, $t2, .Lla_ul_pfx_long
    ld.d    $t3, $a1, 0
    ld.d    $t4, $t1, 160           /* prefix_w0 */
    bne     $t3, $t4, _la_leaf_unlink_c_fallback_disarm
    ld.hu   $t6, $t1, 186           /* prefix_tail_off = plen - 8 */
    add.d   $t0, $a1, $t6
    ld.d    $t3, $t0, 0
    ld.d    $t4, $t1, 168           /* prefix_tail */
    bne     $t3, $t4, _la_leaf_unlink_c_fallback_disarm
    addi.d  $t0, $t0, 8             /* $t0 = $a1 + plen */
    b       4f
.Lla_ul_pfx_lt8:
    ld.d    $t3, $a1, 0
    ld.d    $t4, $t1, 176           /* prefix_mask */
    and     $t3, $t3, $t4
    ld.d    $t4, $t1, 160           /* prefix_w0 */
    bne     $t3, $t4, _la_leaf_unlink_c_fallback_disarm
    add.d   $t0, $a1, $t2           /* $t0 = $a1 + plen */
    b       4f
.Lla_ul_pfx_long:
    move    $t0, $a1                /* $t0 = usrc (preserve $a1!) */
    move    $t3, $t2                /* rem = plen */
    addi.d  $t2, $t1, 24            /* &g_last_dir.path[0] */
    move    $t1, $t3                /* $t1 = rem */
    li.w    $t6, 8
1:
    bltu    $t1, $t6, 2f
    ld.d    $t3, $t0, 0
    ld.d    $t4, $t2, 0
    bne     $t3, $t4, _la_leaf_unlink_c_fallback_disarm
    addi.d  $t0, $t0, 8
    addi.d  $t2, $t2, 8
    addi.d  $t1, $t1, -8
    b       1b
2:
    li.w    $t6, 4
    bltu    $t1, $t6, 3f
    ld.wu   $t3, $t0, 0
    ld.wu   $t4, $t2, 0
    bne     $t3, $t4, _la_leaf_unlink_c_fallback_disarm
    addi.d  $t0, $t0, 4
    addi.d  $t2, $t2, 4
    addi.d  $t1, $t1, -4
3:
    beqz    $t1, 4f
    ld.bu   $t3, $t0, 0
    ld.bu   $t4, $t2, 0
    bne     $t3, $t4, _la_leaf_unlink_c_fallback_disarm
    addi.d  $t0, $t0, 1
    addi.d  $t2, $t2, 1
    addi.d  $t1, $t1, -1
    bnez    $t1, 3b
4:
    /* SWAR 1..8B leaf extract (guaranteed in-page: ($t0 & 4095) <= 4087) */
    ld.d    $t1, $t0, 0
    li.w    $t2, 0x01010101
    slli.d  $t3, $t2, 32
    or      $t2, $t2, $t3           /* 0x0101010101010101 */
    slli.d  $t3, $t2, 7             /* 0x8080808080808080 */
    sub.d   $t4, $t1, $t2
    nor     $t6, $t1, $zero
    and     $t4, $t4, $t6
    and     $t4, $t4, $t3           /* zero_mask */
    bnez    $t4, 5f
    ld.bu   $t6, $t0, 8             /* byte 8 == '\0' iff nlen == 8 */
    st.d    $zero, $t5, 0           /* disarm g_uaccess_fixup_pc */
    bnez    $t6, _la_leaf_unlink_c_fallback
    b       6f
5:
    st.d    $zero, $t5, 0           /* disarm g_uaccess_fixup_pc */
    sub.d   $t6, $zero, $t4
    and     $t6, $t4, $t6           /* lsb = zero_mask & -zero_mask */
    srli.d  $t6, $t6, 7
    addi.d  $t6, $t6, -1            /* mask = (lsb >> 7) - 1 */
    beqz    $t6, _la_leaf_unlink_c_fallback
    and     $t1, $t1, $t6           /* w0 = raw8 & mask (non-zero, zero-padded) */
6:
    /* Lookup w0 in dir_tn->dir_ht (or linear scan dir_tn->children when dir_ht == NULL).
     * No valid dirent contains '/', '.', or '..', and unique non-zero w0 + len<=8 implies exact match. */
    ld.d    $t2, $sp, 56            /* dir_tn */
    ld.d    $t3, $t2, 24            /* dir_tn->dir_ht */
    li.w    $t4, 8
    beqz    $t3, 70f
    srli.d  $t0, $t1, 32
    xor     $t0, $t1, $t0
    li.w    $t5, 0x27D4EB2D
    mul.d   $t0, $t0, $t5
    srli.d  $t0, $t0, 20
    srli.d  $t5, $t0, 8
    xor     $t0, $t0, $t5
    andi    $t0, $t0, 4095
    slli.d  $t0, $t0, 3             /* (h & 4095) * 8 */
    add.d   $t3, $t3, $t0           /* hp = &dir_ht[bucket] */
7:
    ld.d    $t0, $t3, 0             /* de = *hp */
    beqz    $t0, _la_leaf_unlink_c_fallback
    ld.d    $t5, $t0, 8             /* de->name_w0 */
    bne     $t5, $t1, 8f
    ld.hu   $t5, $t0, 4             /* de->name_len */
    bgeu    $t4, $t5, 9f            /* de->name_len <= 8 */
8:
    addi.d  $t3, $t0, 40            /* hp = &de->hnext */
    b       7b
70:
    ld.d    $t0, $t2, 16            /* de = dir_tn->children ($t3 == 0 signals no dir_ht) */
71:
    beqz    $t0, _la_leaf_unlink_c_fallback
    ld.d    $t5, $t0, 8             /* de->name_w0 */
    bne     $t5, $t1, 72f
    ld.hu   $t5, $t0, 4             /* de->name_len */
    bgeu    $t4, $t5, 9f
72:
    ld.d    $t0, $t0, 24            /* de = de->next */
    b       71b
9:
    /* Single 8B check: 72(vn) packs refcount(u32)|fast_dev(u8)|unlink_dirty(u8)|_vn_pad0(u16).
     * Value == 1 guarantees clean unshared empty S_IFREG tmpfs vn with ctn == vn + 128. */
    ld.d    $t1, $t0, 16            /* vn = de->vn */
    beqz    $t1, _la_leaf_unlink_c_fallback
    ld.d    $t5, $t1, 72
    addi.d  $t5, $t5, -1
    bnez    $t5, _la_leaf_unlink_c_fallback
    addi.d  $t4, $t1, 128           /* ctn = &((tmpfs_obj_t *)vn)->tn */

    /* Commit point: unlink de from hash chain (if dir_ht != NULL) and dir_tn->children, recycle de & vn */
    beqz    $t3, 90f
    ld.d    $t5, $t0, 40            /* de->hnext */
    st.d    $t5, $t3, 0             /* *hp = de->hnext */
    st.d    $zero, $t0, 40          /* de->hnext = NULL */
90:
    ld.d    $t5, $t0, 32            /* prev = de->prev */
    ld.d    $t6, $t0, 24            /* next = de->next */
    beqz    $t5, 10f
    st.d    $t6, $t5, 24            /* prev->next = next */
    b       11f
10:
    st.d    $t6, $t2, 16            /* dir_tn->children = next */
11:
    beqz    $t6, 12f
    st.d    $t5, $t6, 32            /* next->prev = prev */
12:
    st.d    $zero, $t0, 32          /* de->prev = NULL */
    ld.wu   $t5, $t2, 40            /* dir_tn->dir_cnt */
    beqz    $t5, 13f
    addi.d  $t5, $t5, -1
    st.w    $t5, $t2, 40
13:
    la.local $t5, g_tmpfs_de_free
    ld.d    $t6, $t5, 0
    st.d    $t6, $t0, 24            /* de->next = g_tmpfs_de_free */
    st.d    $t0, $t5, 0             /* g_tmpfs_de_free = de */
    st.b    $zero, $t4, 44          /* ctn->uses_pages = false */
    la.local $t5, g_tmpfs_obj_free
    ld.d    $t6, $t5, 0
    st.d    $t6, $t4, 16            /* ctn->children = (tmpfs_dirent_t *)g_tmpfs_obj_free */
    st.d    $t1, $t5, 0             /* g_tmpfs_obj_free = (tmpfs_obj_t *)vn */
    move    $a0, $zero
    b       _la_leaf_unlink_ret

.Lla_ul_pre_bail:
    ld.d    $t3, $sp, 24
    b       _la_fast_c_go
_la_leaf_unlink_fault:
    la.local $t5, g_uaccess_fixup_pc
    st.d    $zero, $t5, 0
    li.d    $a0, -14
_la_leaf_unlink_ret:
    ld.d    $t0, $sp, 0
    addi.d  $t0, $t0, 4
    csrwr   $t0, CSR_ERA
    ld.d    $t0, $sp, 8
    csrrd   $t1, CSR_PRMD
    beq     $t0, $t1, 1f
    csrwr   $t0, CSR_PRMD
1:
    addi.d  $t0, $sp, 96
    csrwr   $t0, CSR_SAVE0
    ld.d    $t3, $sp, 24
    ld.d    $t4, $sp, 32
    ld.d    $t5, $sp, 40
    ld.d    $t6, $sp, 48
    ld.d    $t0, $sp, 64
    ld.d    $t1, $sp, 72
    ld.d    $t2, $sp, 80
    ld.d    $sp, $sp, 16
    ertn

_la_leaf_unlink_c_fallback_disarm:
    st.d    $zero, $t5, 0
_la_leaf_unlink_c_fallback:
    ld.d    $t0, $sp, 0
    csrrd   $t1, CSR_ERA
    beq     $t0, $t1, 1f
    csrwr   $t0, CSR_ERA
1:
    ld.d    $t0, $sp, 8
    csrrd   $t1, CSR_PRMD
    beq     $t0, $t1, 2f
    csrwr   $t0, CSR_PRMD
2:
    ld.d    $t0, $sp, 16
    csrwr   $t0, CSR_SAVE0
    ld.d    $t3, $sp, 24
    ld.d    $t4, $sp, 32
    ld.d    $t5, $sp, 40
    ld.d    $t6, $sp, 48
    addi.d  $sp, $sp, 64
    b       _la_fast_c_go

_la_fast_tag34:
    /* $t1 = cur, $t0 = tag (3 = rt_sigaction, 4 = rt_sigprocmask) */
    addi.d  $t2, $a3, -8            /* sigsetsize == 8 */
    bnez    $t2, _la_fast_c_go
    or      $t2, $a1, $a2
    andi    $t2, $t2, 7             /* 8-byte aligned user pointers */
    bnez    $t2, _la_fast_c_go
    /* Check both $a1, $a2 < 0x3FFFFFE000 (USER_VA_MAX - 4096); else fallback to C */
    or      $t2, $a1, $a2
    srli.d  $t2, $t2, 13
    addi.d  $t2, $t2, 1
    srli.d  $t2, $t2, 25
    bnez    $t2, _la_fast_c_go
    addi.d  $t2, $t0, -4
    beqz    $t2, _la_leaf_sigprocmask

    /* Tag 3: SYS_rt_sigaction($a0=sig, $a1=act, $a2=oldact, $a3=8) */
    ld.bu   $t2, $t1, 54            /* cur->has_threads */
    bnez    $t2, _la_fast_c_go
    slli.w  $t0, $a0, 0
    addi.d  $t2, $t0, -1
    li.w    $t0, 64
    bgeu    $t2, $t0, _la_fast_c_go
    beqz    $a1, 1f
    addi.d  $t0, $t2, -8            /* sig == 9 (SIGKILL) */
    beqz    $t0, _la_fast_c_go
    addi.d  $t0, $t2, -18           /* sig == 19 (SIGSTOP) */
    beqz    $t0, _la_fast_c_go
    srli.d  $t0, $a1, 12
    beqz    $t0, _la_fast_c_go
1:
    beqz    $a2, 2f
    srli.d  $t0, $a2, 12
    beqz    $t0, _la_fast_c_go
2:
    addi.d  $sp, $sp, -48           /* total 80B below kernel_sp */
    csrrd   $t0, CSR_ERA
    st.d    $t0, $sp, 0
    csrrd   $t0, CSR_PRMD
    st.d    $t0, $sp, 8
    move    $t0, $zero
    csrwr   $t0, CSR_SAVE0
    st.d    $t0, $sp, 16            /* user_sp */
    st.d    $t3, $sp, 24
    st.d    $t4, $sp, 32
    st.d    $t5, $sp, 40
    /* $t3 = &cur->sig_actions[sig] = cur + 80 + sig * 24 */
    slli.w  $t0, $a0, 0
    slli.d  $t3, $t0, 4
    slli.d  $t4, $t0, 3
    add.d   $t3, $t3, $t4
    add.d   $t3, $t1, $t3
    addi.d  $t3, $t3, 80
    la.local $t0, _la_leaf_sa_efault
    la.local $t1, g_uaccess_fixup_pc
    st.d    $t0, $t1, 0
    beqz    $a1, 3f
    ld.d    $t0, $a1, 0
    ld.d    $t2, $a1, 8
    ld.d    $t4, $a1, 16
3:
    beqz    $a2, 4f
    ld.d    $t5, $t3, 0
    st.d    $t5, $a2, 0
    ld.d    $t5, $t3, 8
    st.d    $t5, $a2, 8
    ld.d    $t5, $t3, 16
    st.d    $t5, $a2, 16
4:
    st.d    $zero, $t1, 0
    beqz    $a1, 5f
    st.d    $t0, $t3, 0
    st.d    $t2, $t3, 8
    st.d    $t4, $t3, 16
    la.local $t1, g_current
    ld.d    $t1, $t1, 0
    li.w    $t5, 1
    st.b    $t5, $t1, 55            /* cur->sig_dirty = 1 */
5:
    move    $a0, $zero
    b       _la_leaf_sa_ret
_la_leaf_sa_efault:
    la.local $t1, g_uaccess_fixup_pc
    st.d    $zero, $t1, 0
    li.d    $a0, -14
_la_leaf_sa_ret:
    ld.d    $t0, $sp, 0
    addi.d  $t0, $t0, 4
    csrwr   $t0, CSR_ERA
    ld.d    $t0, $sp, 8
    csrrd   $t1, CSR_PRMD
    beq     $t0, $t1, 1f
    csrwr   $t0, CSR_PRMD
1:
    addi.d  $t0, $sp, 80
    csrwr   $t0, CSR_SAVE0
    ld.d    $t3, $sp, 24
    ld.d    $t4, $sp, 32
    ld.d    $t5, $sp, 40
    ld.d    $t0, $sp, 48
    ld.d    $t1, $sp, 56
    ld.d    $t2, $sp, 64
    ld.d    $sp, $sp, 16
    ertn

_la_leaf_sigprocmask:
    /* Tag 4: SYS_rt_sigprocmask($a0=how, $a1=set, $a2=oldset, $a3=8) */
    beqz    $a1, 1f
    slli.w  $t0, $a0, 0
    li.w    $t2, 3
    bgeu    $t0, $t2, _la_fast_c_go
    srli.d  $t0, $a1, 12
    beqz    $t0, _la_fast_c_go
1:
    beqz    $a2, 2f
    srli.d  $t0, $a2, 12
    beqz    $t0, _la_fast_c_go
2:
    addi.d  $sp, $sp, -32           /* total 64B below kernel_sp */
    csrrd   $t0, CSR_ERA
    st.d    $t0, $sp, 0
    csrrd   $t0, CSR_PRMD
    st.d    $t0, $sp, 8
    move    $t0, $zero
    csrwr   $t0, CSR_SAVE0
    st.d    $t0, $sp, 16            /* user_sp */
    st.d    $t3, $sp, 24
    move    $t3, $t1                /* $t3 = cur */
    la.local $t0, _la_leaf_uac_efault_t3
    la.local $t1, g_uaccess_fixup_pc
    st.d    $t0, $t1, 0
    beqz    $a1, 3f
    ld.d    $t2, $a1, 0             /* nset */
3:
    ld.d    $t0, $t3, 72            /* oldmask = cur->sig_mask */
    beqz    $a2, 4f
    st.d    $t0, $a2, 0             /* *oldset = oldmask */
4:
    st.d    $zero, $t1, 0
    beqz    $a1, 7f
    slli.w  $t1, $a0, 0
    beqz    $t1, 5f                 /* SIG_BLOCK (0) */
    addi.d  $t1, $t1, -1
    beqz    $t1, 6f                 /* SIG_UNBLOCK (1) */
    move    $t0, $t2                /* SIG_SETMASK (2) */
    b       8f
5:
    or      $t0, $t0, $t2
    b       8f
6:
    nor     $t2, $t2, $zero
    and     $t0, $t0, $t2
8:
    li.w    $t2, 0x40100            /* SIGKILL | SIGSTOP */
    nor     $t2, $t2, $zero
    and     $t0, $t0, $t2
    st.d    $t0, $t3, 72
7:
    move    $a0, $zero
    ld.d    $t3, $sp, 24
    b       _la_leaf_uac_ret

_la_leaf_uac_efault_t3:
    ld.d    $t3, $sp, 24
_la_leaf_uac_efault:
    la.local $t1, g_uaccess_fixup_pc
    st.d    $zero, $t1, 0
    li.d    $a0, -14
_la_leaf_uac_ret:
    ld.d    $t0, $sp, 0
    addi.d  $t0, $t0, 4
    csrwr   $t0, CSR_ERA
    ld.d    $t0, $sp, 8
    csrrd   $t1, CSR_PRMD
    beq     $t0, $t1, 1f
    csrwr   $t0, CSR_PRMD
1:
    addi.d  $t0, $sp, 64
    csrwr   $t0, CSR_SAVE0
    ld.d    $t0, $sp, 32
    ld.d    $t1, $sp, 40
    ld.d    $t2, $sp, 48
    ld.d    $sp, $sp, 16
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

/* ==================== Out-of-line Fast Syscall Handlers (Step 3c) ==================== */

/* Direct pipe read/write fast call: skips fast_syscall_dispatch & fd lookup.
 * Inputs: $t1 = cur, $t2 = file_t *f (FILE_TYPE_PIPE), $a0 = fd, $a1 = ubuf, $a2 = len, $a7 = sysno. */
.balign 16
_la_fast_pipe:
    ld.d    $t0, $t1, 56            /* cur->mm */
    beqz    $t0, .Lla_pipe_c_go
    bge     $zero, $a2, .Lla_pipe_c_go /* len <= 0 */
    li.w    $t0, 4096
    bltu    $a1, $t0, .Lla_pipe_c_go
    srli.d  $t0, $a1, 13
    addi.d  $t0, $t0, 1
    srli.d  $t0, $t0, 25
    bnez    $t0, .Lla_pipe_c_go     /* $a1 >= 0x3FFFFFE000 */
    addi.d  $t0, $a7, -63           /* SYS_read */
    beqz    $t0, .Lla_pipe_rd
    addi.d  $t0, $a7, -64           /* SYS_write */
    bnez    $t0, .Lla_pipe_c_go
    ld.bu   $t0, $t2, 40            /* f->pipe_is_write */
    beqz    $t0, .Lla_pipe_c_go
    ld.wu   $t0, $t2, 4             /* f->flags */
    andi    $t0, $t0, 3
    addi.d  $t0, $t0, -1            /* O_WRONLY */
    bnez    $t0, .Lla_pipe_c_go
    ld.wu   $t0, $t2, 4
    srli.d  $t0, $t0, 21
    andi    $t0, $t0, 1             /* O_PATH */
    bnez    $t0, .Lla_pipe_c_go

    /* Pure-asm leaf fast path for small (1B / aligned 4B) non-blocking pipe write
     * with direct inline fast_waiter wakeup (hot path for lat_pipe & lat_ctx). */
    addi.d  $t0, $a2, -1
    beqz    $t0, .Lla_pw_leaf_go
    addi.d  $t0, $a2, -4
    bnez    $t0, .Lla_pw_c_call
    andi    $t0, $a1, 3
    bnez    $t0, .Lla_pw_c_call
.Lla_pw_leaf_go:
    ld.d    $t0, $t2, 32            /* p = f->pipe */
    beqz    $t0, .Lla_pw_c_call

    /* 64B frame (total 96B below kernel_sp; orig $t0..$t2 @ 64..80($sp)) */
    addi.d  $sp, $sp, -64
    st.d    $t3, $sp, 24
    st.d    $t4, $sp, 32
    st.d    $t5, $sp, 40
    st.d    $t6, $sp, 48
    st.d    $t2, $sp, 56            /* save f for rare C bail */
    csrrd   $t3, CSR_ERA
    st.d    $t3, $sp, 0
    csrrd   $t3, CSR_PRMD
    st.d    $t3, $sp, 8
    move    $t3, $zero
    csrwr   $t3, CSR_SAVE0
    st.d    $t3, $sp, 16            /* user_sp */

    ld.wu   $t3, $t0, 40            /* p->readers */
    beqz    $t3, .Lla_pw_c_fb
    ld.wu   $t3, $t0, 48            /* p->zc_cnt */
    bnez    $t3, .Lla_pw_c_fb
    ld.d    $t3, $t0, 32            /* count = p->count */
    ld.d    $t4, $t0, 8             /* cap = p->cap */
    add.d   $t5, $t3, $a2           /* count + len */
    bltu    $t4, $t5, .Lla_pw_c_fb  /* cap < count + len -> full */
    beqz    $t3, 1f                 /* count == 0 resets head=tail=0 (always aligned) */
    ld.d    $t5, $t0, 24            /* tail */
    sub.d   $t6, $t4, $t5
    bltu    $t6, $a2, .Lla_pw_c_fb  /* wrap -> C */
    addi.d  $t6, $a2, -1
    beqz    $t6, 1f
    andi    $t6, $t5, 3
    bnez    $t6, .Lla_pw_c_fb       /* unaligned 4B pipe tail -> C */
1:
    /* Read user byte/u32 BEFORE mutating any pipe/scheduler state */
    la.local $t3, .Lla_pw_fault
    la.local $t4, g_uaccess_fixup_pc
    st.d    $t3, $t4, 0
    addi.d  $t3, $a2, -1
    bnez    $t3, 2f
    ld.bu   $t2, $a1, 0
    b       3f
2:
    ld.wu   $t2, $a1, 0
3:
    st.d    $zero, $t4, 0           /* disarm g_uaccess_fixup_pc */

    la.local $t5, g_sched_hot
    ld.wu   $t3, $t5, 36            /* g_sched_hot.sm_multi_wait */
    bnez    $t3, .Lla_pw_c_fb
    ld.d    $t6, $t0, 56            /* w = p->fast_waiter */
    beqz    $t6, .Lla_pw_no_waiter

    /* Validate all fast-wake invariants BEFORE committing */
    ld.wu   $t3, $t5, 32            /* g_sched_hot.rt_runnable_cnt */
    bnez    $t3, .Lla_pw_c_fb
    ld.wu   $t3, $t6, 40            /* w->state == PROC_SLEEPING (3) */
    addi.d  $t3, $t3, -3
    bnez    $t3, .Lla_pw_c_fb
    ld.w    $t3, $t6, 1988          /* w->sched_priority */
    bnez    $t3, .Lla_pw_c_fb
    ld.d    $t3, $t6, 1968          /* w->sleep_until_ns */
    bnez    $t3, .Lla_pw_c_fb
    ld.bu   $t3, $t6, 1998          /* w->wait_chan_cnt */
    bnez    $t3, .Lla_pw_c_fb
    ld.d    $t3, $t6, 2000          /* itimer_expire_ns[0..2] */
    ld.d    $t4, $t6, 2008
    or      $t3, $t3, $t4
    ld.d    $t4, $t6, 2016
    or      $t3, $t3, $t4
    bnez    $t3, .Lla_pw_c_fb
    ld.wu   $t3, $t6, 1992          /* w->weight == NICE0_WEIGHT (1024) */
    addi.d  $t3, $t3, -1024
    bnez    $t3, .Lla_pw_c_fb
    ld.d    $t3, $t6, 1976          /* w->slice_ns != 0 */
    beqz    $t3, .Lla_pw_c_fb
    ld.d    $t3, $t5, 8             /* g_sched_hot.next_timer_ns */
    ld.d    $t4, $t1, 1960          /* cur->last_run_ns */
    sub.d   $t3, $t3, $t4
    li.w    $t4, 1020000
    bltu    $t4, $t3, .Lla_pw_c_fb  /* timer expired / 0 / NO_HZ_FULL -> C rearm */

    /* Check group division avoidance: effective_weight == 1024 iff new_ag <= 1 || new_grp_n <= 1 */
    ld.w    $t3, $t6, 1984          /* grp = w->sched_group */
    bge     $zero, $t3, .Lla_pw_wake_commit
    ld.hu   $t4, $t6, 1996          /* widx = w->proc_idx */
    slli.d  $t4, $t4, 2
    la.local $t1, g_tracked_grp
    add.d   $t1, $t1, $t4
    ld.w    $t1, $t1, 0             /* old_grp = g_tracked_grp[widx] */
    beq     $t1, $t3, .Lla_pw_grp_same
    bnez    $t1, .Lla_pw_c_fb       /* different group -> C */
    andi    $t3, $t3, 255
    slli.d  $t3, $t3, 1
    la.local $t4, g_grp_cnt
    add.d   $t4, $t4, $t3
    ld.hu   $t3, $t4, 0             /* cnt = g_grp_cnt[gh] */
    beqz    $t3, .Lla_pw_wake_commit /* cnt==0 => new_grp_n==1 => no div */
    ld.wu   $t4, $t5, 40            /* ag = g_sched_hot.active_groups */
    li.w    $t1, 1
    bltu    $t1, $t4, .Lla_pw_c_fb  /* ag > 1 -> C */
    b       .Lla_pw_wake_commit
.Lla_pw_grp_same:
    ld.wu   $t4, $t5, 40
    li.w    $t1, 1
    bgeu    $t1, $t4, .Lla_pw_wake_commit /* ag <= 1 */
    andi    $t3, $t3, 255
    slli.d  $t3, $t3, 1
    la.local $t4, g_grp_cnt
    add.d   $t4, $t4, $t3
    ld.hu   $t3, $t4, 0
    bltu    $t1, $t3, .Lla_pw_c_fb  /* cnt > 1 -> C */

.Lla_pw_wake_commit:
    /* Commit point (zero bails possible): write pipe + wake fast_waiter w ($t6) */
    ld.d    $t3, $t0, 32            /* count */
    ld.d    $t1, $t0, 0             /* data */
    bnez    $t3, 10f
    st.d    $zero, $t0, 16          /* head = 0 */
    st.d    $a2, $t0, 24            /* tail = len (cap >= 4096) */
    st.d    $a2, $t0, 32            /* count = len */
    b       11f
10:
    ld.d    $t4, $t0, 24            /* tail */
    add.d   $t1, $t1, $t4           /* data + tail */
    add.d   $t4, $t4, $a2
    add.d   $t3, $t3, $a2
    st.d    $t3, $t0, 32            /* p->count = count + len */
    ld.d    $t3, $t0, 8             /* cap */
    addi.d  $t3, $t3, -1
    and     $t4, $t4, $t3
    st.d    $t4, $t0, 24            /* p->tail */
11:
    addi.d  $t3, $a2, -1
    bnez    $t3, 12f
    st.b    $t2, $t1, 0
    b       13f
12:
    st.w    $t2, $t1, 0
13:
    st.d    $zero, $t0, 56          /* p->fast_waiter = NULL */
    st.d    $zero, $t6, 1928        /* w->fast_pipe = NULL */
    st.d    $zero, $t6, 1936        /* w->wait_chan = NULL */
    li.w    $t1, 1
    st.b    $t1, $t6, 1999          /* w->io_boost = 1 */
    st.w    $t1, $t6, 40            /* w->state = PROC_RUNNABLE (1) */

    ld.d    $t2, $t6, 1944          /* w->vruntime */
    ld.d    $t3, $t5, 0             /* g_sched_hot.min_vruntime */
    bgeu    $t2, $t3, 14f
    move    $t2, $t3
    st.d    $t2, $t6, 1944
14:
    li.w    $t3, 4000000            /* BOOST_SLICE_NS */
    add.d   $t2, $t2, $t3
    st.d    $t2, $t6, 1952          /* w->vdeadline */

    ld.hu   $t2, $t6, 1996          /* widx = w->proc_idx */
    srli.d  $t3, $t2, 6             /* word = widx >> 6 */
    slli.d  $t4, $t3, 3
    la.local $t0, g_bm_runnable
    add.d   $t0, $t0, $t4
    ld.d    $t4, $t0, 0
    sll.d   $t1, $t1, $t2           /* 1ULL << (widx & 63) */
    or      $t4, $t4, $t1
    st.d    $t4, $t0, 0
    li.w    $t1, 1
    sll.w   $t3, $t1, $t3           /* 1U << word */
    ld.wu   $t4, $t5, 24            /* g_sched_hot.sm_runnable */
    or      $t4, $t4, $t3
    st.w    $t4, $t5, 24
    ld.wu   $t3, $t5, 28            /* g_sched_hot.runnable_cnt */
    addi.d  $t3, $t3, 1
    st.w    $t3, $t5, 28
    move    $t4, $zero
    bne     $t3, $t1, 15f
    move    $t4, $t6                /* nc == 1 ? w : NULL */
15:
    st.d    $t4, $t5, 16            /* g_sched_hot.single_runnable */

    ld.w    $t3, $t6, 1984          /* grp = w->sched_group */
    bge     $zero, $t3, 17f
    slli.d  $t4, $t2, 2             /* widx * 4 */
    la.local $t0, g_tracked_grp
    add.d   $t0, $t0, $t4
    ld.w    $t4, $t0, 0
    beq     $t4, $t3, 17f
    st.w    $t3, $t0, 0             /* g_tracked_grp[widx] = grp */
    andi    $t3, $t3, 255
    slli.d  $t3, $t3, 1
    la.local $t0, g_grp_cnt
    add.d   $t0, $t0, $t3
    ld.hu   $t4, $t0, 0
    bnez    $t4, 16f
    ld.wu   $t1, $t5, 40
    addi.d  $t1, $t1, 1
    st.w    $t1, $t5, 40            /* g_sched_hot.active_groups++ */
16:
    addi.d  $t4, $t4, 1
    st.h    $t4, $t0, 0             /* g_grp_cnt[gh]++ */
17:
    move    $a0, $a2
    b       .Lla_pw_ret

.Lla_pw_no_waiter:
    /* Confirm g_chan_waiters[chan_hash(p)] == 0 before skipping wakeup */
    srli.d  $t3, $t0, 4
    srli.d  $t4, $t0, 13
    xor     $t3, $t3, $t4
    srli.d  $t4, $t0, 22
    xor     $t3, $t3, $t4
    andi    $t3, $t3, 511
    slli.d  $t3, $t3, 1
    la.local $t4, g_chan_waiters
    add.d   $t4, $t4, $t3
    ld.hu   $t3, $t4, 0
    bnez    $t3, .Lla_pw_c_fb

    ld.d    $t3, $t0, 32            /* count */
    ld.d    $t1, $t0, 0             /* data */
    bnez    $t3, 20f
    st.d    $zero, $t0, 16
    st.d    $a2, $t0, 24
    st.d    $a2, $t0, 32
    b       21f
20:
    ld.d    $t4, $t0, 24
    add.d   $t1, $t1, $t4
    add.d   $t4, $t4, $a2
    add.d   $t3, $t3, $a2
    st.d    $t3, $t0, 32
    ld.d    $t3, $t0, 8
    addi.d  $t3, $t3, -1
    and     $t4, $t4, $t3
    st.d    $t4, $t0, 24
21:
    addi.d  $t3, $a2, -1
    bnez    $t3, 22f
    st.b    $t2, $t1, 0
    b       23f
22:
    st.w    $t2, $t1, 0
23:
    move    $a0, $a2
    b       .Lla_pw_ret

.Lla_pw_fault:
    la.local $t4, g_uaccess_fixup_pc
    st.d    $zero, $t4, 0
    li.d    $a0, -14
.Lla_pw_ret:
    ld.d    $t0, $sp, 0
    addi.d  $t0, $t0, 4
    csrwr   $t0, CSR_ERA
    ld.d    $t0, $sp, 8
    csrrd   $t1, CSR_PRMD
    beq     $t0, $t1, 1f
    csrwr   $t0, CSR_PRMD
1:
    addi.d  $t0, $sp, 96
    csrwr   $t0, CSR_SAVE0
    ld.d    $t3, $sp, 24
    ld.d    $t4, $sp, 32
    ld.d    $t5, $sp, 40
    ld.d    $t6, $sp, 48
    ld.d    $t0, $sp, 64
    ld.d    $t1, $sp, 72
    ld.d    $t2, $sp, 80
    ld.d    $sp, $sp, 16
    ertn

.Lla_pw_c_fb:
    ld.d    $t0, $sp, 0
    csrrd   $t1, CSR_ERA
    beq     $t0, $t1, 1f
    csrwr   $t0, CSR_ERA
1:
    ld.d    $t0, $sp, 8
    csrrd   $t1, CSR_PRMD
    beq     $t0, $t1, 2f
    csrwr   $t0, CSR_PRMD
2:
    ld.d    $t0, $sp, 16
    csrwr   $t0, CSR_SAVE0
    ld.d    $t3, $sp, 24
    ld.d    $t4, $sp, 32
    ld.d    $t5, $sp, 40
    ld.d    $t6, $sp, 48
    ld.d    $t2, $sp, 56            /* restore f */
    la.local $t1, g_current
    ld.d    $t1, $t1, 0             /* restore cur */
    addi.d  $sp, $sp, 64

.Lla_pw_c_call:
    /* Build exact _la_fast_c_go frame so FAST_SYSCALL_FALLBACK works seamlessly */
    addi.d  $sp, $sp, -144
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
    move    $t0, $zero
    csrwr   $t0, CSR_SAVE0
    st.d    $t0, $sp, 168           /* user_sp */

    move    $a3, $a2                /* len */
    move    $a2, $a1                /* ubuf */
    move    $a1, $t2                /* f */
    move    $a0, $t1                /* cur */
    addi.d  $sp, $sp, -16
    st.d    $r2, $sp, 0
    st.d    $r21, $sp, 8
    bl      pipe_write_fast
    ld.d    $r2, $sp, 0
    ld.d    $r21, $sp, 8
    addi.d  $sp, $sp, 16
    b       _la_fast_c_after_call

.Lla_pipe_rd:
    ld.bu   $t0, $t2, 40            /* !f->pipe_is_write */
    bnez    $t0, .Lla_pipe_c_go
    ld.wu   $t0, $t2, 4             /* f->flags */
    andi    $t0, $t0, 3             /* O_RDONLY */
    bnez    $t0, .Lla_pipe_c_go
    ld.wu   $t0, $t2, 4
    srli.d  $t0, $t0, 21
    andi    $t0, $t0, 1             /* O_PATH */
    bnez    $t0, .Lla_pipe_c_go

    /* Fast non-blocking leaf read when small (1B/4B) data is already buffered */
    ld.d    $t0, $t2, 32            /* p = f->pipe */
    beqz    $t0, .Lla_pr_c_call
    ld.d    $t0, $t0, 32            /* p->count */
    bltu    $t0, $a2, .Lla_pr_c_call /* empty or partial -> blocking C path (4 insns!) */
    addi.d  $t0, $a2, -1
    beqz    $t0, .Lla_pr_leaf_go
    addi.d  $t0, $a2, -4
    bnez    $t0, .Lla_pr_c_call
    andi    $t0, $a1, 3
    bnez    $t0, .Lla_pr_c_call
.Lla_pr_leaf_go:
    /* 48B frame (total 80B below kernel_sp; matches _la_leaf_sa_ret/_la_leaf_sa_efault) */
    addi.d  $sp, $sp, -48
    st.d    $t3, $sp, 24
    st.d    $t4, $sp, 32
    st.d    $t5, $sp, 40
    csrrd   $t3, CSR_ERA
    st.d    $t3, $sp, 0
    csrrd   $t3, CSR_PRMD
    st.d    $t3, $sp, 8
    move    $t3, $zero
    csrwr   $t3, CSR_SAVE0
    st.d    $t3, $sp, 16            /* user_sp */

    ld.d    $t0, $t2, 32            /* p = f->pipe */
    ld.wu   $t3, $t0, 48            /* p->zc_cnt */
    bnez    $t3, .Lla_pr_c_fb
    la.local $t3, g_sched_hot
    ld.wu   $t3, $t3, 36            /* g_sched_hot.sm_multi_wait */
    bnez    $t3, .Lla_pr_c_fb
    ld.d    $t3, $t0, 32            /* count = p->count */
    ld.d    $t4, $t0, 8             /* cap = p->cap */
    li.w    $t5, 4096
    sub.d   $t5, $t4, $t5           /* cap - PAGE_SIZE */
    bgeu    $t3, $t5, .Lla_pr_c_fb  /* nearly full -> C may need to wake writer */
    ld.d    $t5, $t0, 16            /* head = p->head */
    sub.d   $t4, $t4, $t5           /* cap - head */
    bltu    $t4, $a2, .Lla_pr_c_fb  /* wrap -> C */
    addi.d  $t4, $a2, -1
    beqz    $t4, 1f
    andi    $t4, $t5, 3
    bnez    $t4, .Lla_pr_c_fb       /* unaligned 4B pipe head -> C */
1:
    ld.d    $t4, $t0, 0             /* p->data */
    add.d   $t4, $t4, $t5           /* p->data + head */
    addi.d  $t1, $a2, -1            /* past all bails; $t1 reloaded in _la_leaf_sa_ret */
    bnez    $t1, 2f
    ld.bu   $t1, $t4, 0
    b       3f
2:
    ld.wu   $t1, $t4, 0
3:
    la.local $t4, _la_leaf_sa_efault
    la.local $t2, g_uaccess_fixup_pc
    st.d    $t4, $t2, 0
    addi.d  $t4, $a2, -1
    bnez    $t4, 4f
    st.b    $t1, $a1, 0
    b       5f
4:
    st.w    $t1, $a1, 0
5:
    st.d    $zero, $t2, 0           /* disarm g_uaccess_fixup_pc */
    sub.d   $t3, $t3, $a2           /* count -= len */
    st.d    $t3, $t0, 32
    bnez    $t3, 6f
    st.d    $zero, $t0, 16          /* head = 0 */
    st.d    $zero, $t0, 24          /* tail = 0 */
    move    $a0, $a2
    b       _la_leaf_sa_ret
6:
    add.d   $t5, $t5, $a2           /* head + len */
    ld.d    $t4, $t0, 8             /* cap */
    addi.d  $t4, $t4, -1
    and     $t5, $t5, $t4
    st.d    $t5, $t0, 16            /* p->head */
    move    $a0, $a2
    b       _la_leaf_sa_ret

.Lla_pr_c_fb:
    ld.d    $t0, $sp, 0
    csrrd   $t3, CSR_ERA
    beq     $t0, $t3, 1f
    csrwr   $t0, CSR_ERA
1:
    ld.d    $t0, $sp, 8
    csrrd   $t3, CSR_PRMD
    beq     $t0, $t3, 2f
    csrwr   $t0, CSR_PRMD
2:
    ld.d    $t0, $sp, 16
    csrwr   $t0, CSR_SAVE0
    ld.d    $t3, $sp, 24
    ld.d    $t4, $sp, 32
    ld.d    $t5, $sp, 40
    addi.d  $sp, $sp, 48

.Lla_pr_c_call:
    addi.d  $sp, $sp, -144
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
    move    $t0, $zero
    csrwr   $t0, CSR_SAVE0
    st.d    $t0, $sp, 168           /* user_sp */

    move    $a3, $a2                /* len */
    move    $a2, $a1                /* ubuf */
    move    $a1, $t2                /* f */
    move    $a0, $t1                /* cur */
    addi.d  $sp, $sp, -16
    st.d    $r2, $sp, 0
    st.d    $r21, $sp, 8
    bl      pipe_read_fast
    ld.d    $r2, $sp, 0
    ld.d    $r21, $sp, 8
    addi.d  $sp, $sp, 16
    b       _la_fast_c_after_call

.Lla_pipe_c_go:
    b       _la_fast_c_go

/* Pure-asm leaf fast path for SYS_fstat(fd, ubuf) on tmpfs & ext4 vnodes.
 * Inputs: $t0 = vn (!= NULL), $a1 = ubuf. */
.balign 16
_la_leaf_fstat:
    andi    $t1, $a1, 7             /* 8-byte aligned user struct kstat */
    bnez    $t1, .Lla_fstat_c_go
    li.w    $t1, 4096
    bltu    $a1, $t1, .Lla_fstat_c_go
    srli.d  $t1, $a1, 13
    addi.d  $t1, $t1, 1
    srli.d  $t1, $t1, 25
    bnez    $t1, .Lla_fstat_c_go    /* $a1 >= 0x3FFFFFE000 */
    ld.d    $t1, $t0, 80            /* vn->ops */
    la.local $t2, g_tmpfs_ops
    beq     $t1, $t2, .Lla_fstat_tmpfs
    la.local $t2, g_ext4_vnode_ops
    bne     $t1, $t2, .Lla_fstat_c_go
    ld.d    $t1, $t0, 96            /* ed = vn->fs_data */
    beqz    $t1, .Lla_fstat_szblk
    ld.wu   $t2, $t1, 32            /* ed->raw.i_blocks_lo */
    b       .Lla_fstat_write
.Lla_fstat_tmpfs:
    ld.d    $t1, $t0, 96            /* tn = vn->fs_data */
    beqz    $t1, .Lla_fstat_szblk
    ld.bu   $t2, $t1, 44            /* tn->uses_pages */
    beqz    $t2, .Lla_fstat_szblk
    ld.d    $t2, $t1, 8             /* tn->alloc_pages */
    slli.d  $t2, $t2, 3             /* * (4096 / 512) */
    b       .Lla_fstat_write
.Lla_fstat_szblk:
    ld.d    $t2, $t0, 40            /* vn->size */
    addi.d  $t2, $t2, 511
    srli.d  $t2, $t2, 9
.Lla_fstat_write:
    addi.d  $sp, $sp, -32           /* total 64B below kernel_sp; matches _la_leaf_uac_ret */
    csrrd   $t1, CSR_ERA
    st.d    $t1, $sp, 0
    csrrd   $t1, CSR_PRMD
    st.d    $t1, $sp, 8
    move    $t1, $zero
    csrwr   $t1, CSR_SAVE0
    st.d    $t1, $sp, 16            /* user_sp */
    st.d    $t3, $sp, 24
    move    $t3, $t0                /* $t3 = vn */
    la.local $t0, _la_leaf_uac_efault_t3
    la.local $t1, g_uaccess_fixup_pc
    st.d    $t0, $t1, 0

    ld.d    $t0, $t3, 24            /* st_dev */
    st.d    $t0, $a1,   0
    ld.d    $t0, $t3,  0            /* st_ino */
    st.d    $t0, $a1,   8
    ld.d    $t0, $t3,  8            /* st_mode | st_nlink */
    st.d    $t0, $a1,  16
    ld.d    $t0, $t3, 16            /* st_uid | st_gid */
    st.d    $t0, $a1,  24
    ld.d    $t0, $t3, 32            /* st_rdev */
    st.d    $t0, $a1,  32
    st.d    $zero, $a1, 40          /* __pad1 */
    ld.d    $t0, $t3, 40            /* st_size */
    st.d    $t0, $a1,  48
    li.w    $t0, 4096               /* st_blksize=4096 | __pad2=0 */
    st.d    $t0, $a1,  56
    st.d    $t2, $a1,  64           /* st_blocks */
    ld.d    $t0, $t3, 48            /* st_atime_sec */
    st.d    $t0, $a1,  72
    st.d    $zero, $a1, 80          /* st_atime_nsec */
    ld.d    $t0, $t3, 56            /* st_mtime_sec */
    st.d    $t0, $a1,  88
    st.d    $zero, $a1, 96          /* st_mtime_nsec */
    ld.d    $t0, $t3, 64            /* st_ctime_sec */
    st.d    $t0, $a1, 104
    st.d    $zero, $a1, 112         /* st_ctime_nsec */
    st.d    $zero, $a1, 120         /* __unused[0..1] */

    st.d    $zero, $t1, 0           /* disarm g_uaccess_fixup_pc */
    move    $a0, $zero
    ld.d    $t3, $sp, 24
    b       _la_leaf_uac_ret

.Lla_fstat_c_go:
    b       _la_fast_c_go

/* Pure-asm leaf fast path for SYS_openat($a0=dirfd, $a1=upath, $a2=flags, $a3=mode) on tmpfs O_CREAT.
 * Inputs: $t1 = cur. */
.balign 16
_la_leaf_openat:
    andi    $t0, $a2, 0x40          /* O_CREAT */
    beqz    $t0, .Lla_open_c_go
    li.w    $t0, 0x210000           /* O_PATH | O_DIRECTORY (also covers O_TMPFILE) */
    and     $t0, $a2, $t0
    bnez    $t0, .Lla_open_c_go
    ld.wu   $t0, $t1, 28            /* cur->fsuid == 0 */
    bnez    $t0, .Lla_open_c_go
    li.w    $t0, 4096
    bltu    $a1, $t0, .Lla_open_c_go
    srli.d  $t0, $a1, 13
    addi.d  $t0, $t0, 1
    srli.d  $t0, $t0, 25
    bnez    $t0, .Lla_open_c_go     /* $a1 >= 0x3FFFFFE000 */
    la.local $t2, g_last_dir
    ld.d    $t0, $t2, 152           /* g_last_dir.fast_dir_tn (tmpfs_rw, !fs_flags, !inotify, !xattr) */
    beqz    $t0, .Lla_open_c_go
    ld.hu   $t0, $t2, 184           /* prefix_len = path_len + 1 (>= 3) */
    andi    $t2, $a1, 4095
    add.d   $t2, $t2, $t0
    li.w    $t0, 4087               /* ($a1 & 4095) + prefix_len + 8 <= 4095 */
    bltu    $t0, $t2, .Lla_open_c_go
    /* Check fdt->first_free_fd is strictly valid & empty before frame push */
    ld.d    $t2, $t1, 64            /* cur->fdt */
    beqz    $t2, .Lla_open_c_go
    li.w    $t0, 8192
    add.d   $t0, $t2, $t0
    ld.w    $t0, $t0, 72            /* fd = fdt->first_free_fd */
    li.w    $t2, 512
    bgeu    $t0, $t2, .Lla_open_c_go
    ld.d    $t2, $t1, 1784          /* cur->rlimits[RLIMIT_NOFILE].rlim_cur */
    bgeu    $t0, $t2, .Lla_open_c_go
    ld.d    $t2, $t1, 64
    slli.d  $t0, $t0, 4
    add.d   $t2, $t2, $t0
    ld.d    $t2, $t2, 0             /* fdt->entries[fd].file */
    bnez    $t2, .Lla_open_c_go

    /* Allocate 80B frame (total 112B below kernel_sp; orig $t0..$t2 @ 80..96) */
    addi.d  $sp, $sp, -80
    st.d    $t3, $sp, 24
    st.d    $t4, $sp, 32
    st.d    $t5, $sp, 40
    st.d    $t6, $sp, 48
    st.d    $s0, $sp, 56
    st.d    $s1, $sp, 64
    csrrd   $t3, CSR_ERA
    st.d    $t3, $sp, 0
    csrrd   $t3, CSR_PRMD
    st.d    $t3, $sp, 8
    move    $t3, $zero
    csrwr   $t3, CSR_SAVE0
    st.d    $t3, $sp, 16            /* user_sp */

    move    $s0, $t1                /* $s0 = cur */
    la.local $t1, g_last_dir
    ld.d    $s1, $t1, 16            /* $s1 = dir_vn */
    la.local $t3, .Lla_open_fault
    la.local $t5, g_uaccess_fixup_pc
    st.d    $t3, $t5, 0

    /* Fast overlapping-8B prefix match for prefix_len <= 16 */
    ld.hu   $t2, $t1, 184           /* plen = g_last_dir.prefix_len (>= 3) */
    li.w    $t6, 8
    bltu    $t2, $t6, .Lla_op_pfx_lt8
    li.w    $t6, 16
    bltu    $t6, $t2, .Lla_op_pfx_long
    ld.d    $t3, $a1, 0
    ld.d    $t4, $t1, 160           /* prefix_w0 */
    bne     $t3, $t4, .Lla_open_c_fb_disarm
    ld.hu   $t6, $t1, 186           /* prefix_tail_off = plen - 8 */
    add.d   $t0, $a1, $t6
    ld.d    $t3, $t0, 0
    ld.d    $t4, $t1, 168           /* prefix_tail */
    bne     $t3, $t4, .Lla_open_c_fb_disarm
    addi.d  $t0, $t0, 8             /* $t0 = $a1 + plen */
    b       4f
.Lla_op_pfx_lt8:
    ld.d    $t3, $a1, 0
    ld.d    $t4, $t1, 176           /* prefix_mask */
    and     $t3, $t3, $t4
    ld.d    $t4, $t1, 160           /* prefix_w0 */
    bne     $t3, $t4, .Lla_open_c_fb_disarm
    add.d   $t0, $a1, $t2           /* $t0 = $a1 + plen */
    b       4f
.Lla_op_pfx_long:
    move    $t0, $a1                /* usrc */
    move    $t3, $t2                /* rem = plen */
    addi.d  $t2, $t1, 24            /* &g_last_dir.path[0] */
    move    $t1, $t3                /* rem */
    li.w    $t6, 8
1:
    bltu    $t1, $t6, 2f
    ld.d    $t3, $t0, 0
    ld.d    $t4, $t2, 0
    bne     $t3, $t4, .Lla_open_c_fb_disarm
    addi.d  $t0, $t0, 8
    addi.d  $t2, $t2, 8
    addi.d  $t1, $t1, -8
    b       1b
2:
    li.w    $t6, 4
    bltu    $t1, $t6, 3f
    ld.wu   $t3, $t0, 0
    ld.wu   $t4, $t2, 0
    bne     $t3, $t4, .Lla_open_c_fb_disarm
    addi.d  $t0, $t0, 4
    addi.d  $t2, $t2, 4
    addi.d  $t1, $t1, -4
3:
    beqz    $t1, 4f
    ld.bu   $t3, $t0, 0
    ld.bu   $t4, $t2, 0
    bne     $t3, $t4, .Lla_open_c_fb_disarm
    addi.d  $t0, $t0, 1
    addi.d  $t2, $t2, 1
    addi.d  $t1, $t1, -1
    bnez    $t1, 3b
4:
    /* SWAR 1..8B leaf extract */
    ld.d    $t1, $t0, 0
    li.w    $t2, 0x01010101
    slli.d  $t3, $t2, 32
    or      $t2, $t2, $t3           /* 0x0101010101010101 */
    slli.d  $t3, $t2, 7             /* 0x8080808080808080 */
    sub.d   $t4, $t1, $t2
    nor     $t6, $t1, $zero
    and     $t4, $t4, $t6
    and     $t4, $t4, $t3           /* zero_mask */
    bnez    $t4, 5f
    ld.bu   $t6, $t0, 8
    st.d    $zero, $t5, 0           /* disarm g_uaccess_fixup_pc */
    bnez    $t6, .Lla_open_c_fb
    li.w    $t4, 8                  /* $t4 = nlen = 8, $t1 = w0 */
    b       6f
5:
    st.d    $zero, $t5, 0           /* disarm g_uaccess_fixup_pc */
    sub.d   $t6, $zero, $t4
    and     $t6, $t4, $t6
    srli.d  $t6, $t6, 7
    addi.d  $t6, $t6, -1
    beqz    $t6, .Lla_open_c_fb
    and     $t1, $t1, $t6           /* $t1 = w0 */
    and     $t4, $t6, $t2
    mul.d   $t4, $t4, $t2
    srli.d  $t4, $t4, 56            /* $t4 = nlen (1..7) */
6:
    /* Reject '/' in leaf, ".", and ".." */
    li.w    $t5, 0x2F
    mul.d   $t5, $t2, $t5
    xor     $t5, $t1, $t5
    sub.d   $t6, $t5, $t2
    nor     $t5, $t5, $zero
    and     $t6, $t6, $t5
    and     $t6, $t6, $t3
    bnez    $t6, .Lla_open_c_fb
    addi.d  $t5, $t1, -0x2E
    beqz    $t5, .Lla_open_c_fb
    li.w    $t5, 0x2E2E
    beq     $t1, $t5, .Lla_open_c_fb

    /* Compute h = tmpfs_hash_w0(w0) into $t6; walk dir_tn->dir_ht[h & 4095] or dir_tn->children */
    srli.d  $t6, $t1, 32
    xor     $t6, $t1, $t6
    li.w    $t2, 0x27D4EB2D
    mul.d   $t6, $t6, $t2
    srli.d  $t6, $t6, 20
    srli.d  $t2, $t6, 8
    xor     $t6, $t6, $t2           /* $t6 = hash (32b) */
    ld.d    $t2, $s1, 96            /* $t2 = dir_tn */
    ld.d    $t3, $t2, 24            /* dir_tn->dir_ht */
    beqz    $t3, 70f
    andi    $t0, $t6, 4095
    slli.d  $t0, $t0, 3             /* (h & 4095) * 8 */
    add.d   $t3, $t3, $t0           /* $t3 = hp = &dir_ht[bucket] */
7:
    ld.d    $t0, $t3, 0             /* de = *hp */
    beqz    $t0, .Lla_open_create
    ld.d    $t5, $t0, 8             /* de->name_w0 */
    bne     $t5, $t1, 8f
    ld.hu   $t5, $t0, 4             /* de->name_len */
    beq     $t5, $t4, .Lla_open_found
8:
    addi.d  $t3, $t0, 40            /* hp = &de->hnext */
    b       7b
70:
    ld.d    $t0, $t2, 16            /* de = dir_tn->children ($t3 == 0 signals no dir_ht) */
71:
    beqz    $t0, 73f
    ld.d    $t5, $t0, 8             /* de->name_w0 */
    bne     $t5, $t1, 72f
    ld.hu   $t5, $t0, 4             /* de->name_len */
    beq     $t5, $t4, .Lla_open_found
72:
    ld.d    $t0, $t0, 24            /* de = de->next */
    b       71b
73:
    ld.wu   $t5, $t2, 40            /* dir_tn->dir_cnt */
    li.w    $t0, 15                 /* TMPFS_DIR_HT_THRESH - 1 */
    bgeu    $t5, $t0, .Lla_open_c_fb /* 16th entry grows dir_ht in C */
    b       .Lla_open_create

.Lla_open_found:
    /* Existing dirent $t0: check O_EXCL, S_IFREG, O_TRUNC, g_file_free */
    andi    $t5, $a2, 0x80          /* O_EXCL */
    bnez    $t5, .Lla_open_eexist
    ld.d    $t0, $t0, 16            /* vn = de->vn */
    beqz    $t0, .Lla_open_c_fb
    ld.wu   $t5, $t0, 8             /* vn->mode */
    srli.d  $t5, $t5, 12
    addi.d  $t5, $t5, -8            /* S_IFREG */
    bnez    $t5, .Lla_open_c_fb
    la.local $t5, g_file_free
    ld.d    $t5, $t5, 0
    beqz    $t5, .Lla_open_c_fb
    andi    $t5, $a2, 0x200         /* O_TRUNC */
    beqz    $t5, .Lla_open_found_ok
    ld.d    $t5, $t0, 40            /* vn->size == 0 */
    ld.d    $t6, $t0, 120           /* ro_cached.. */
    or      $t5, $t5, $t6
    bnez    $t5, .Lla_open_c_fb
    ld.d    $t5, $t0, 96            /* ctn */
    beqz    $t5, .Lla_open_c_fb
    ld.d    $t5, $t5, 8             /* ctn->alloc_pages == 0 */
    bnez    $t5, .Lla_open_c_fb
    la.local $t5, g_rt_sec_valid
    ld.bu   $t5, $t5, 0
    beqz    $t5, .Lla_open_c_fb
    rdtime.d $t5, $zero
    la.local $t6, g_rt_next_sec_ticks
    ld.d    $t6, $t6, 0
    sub.d   $t6, $t6, $t5
    bge     $zero, $t6, .Lla_open_c_fb
    la.local $t5, g_rt_sec_cached
    ld.d    $t5, $t5, 0
    st.d    $t5, $t0, 56            /* vn->mtime = now */
    st.d    $t5, $t0, 64            /* vn->ctime = now */
.Lla_open_found_ok:
    ld.wu   $t5, $t0, 72
    addi.d  $t5, $t5, 1
    st.w    $t5, $t0, 72            /* vn->refcount++ */
    b       .Lla_open_alloc_file

.Lla_open_create:
    /* Check all pools & realtime sec cache BEFORE mutating any state */
    la.local $t5, g_tmpfs_obj_free
    ld.d    $t0, $t5, 0
    beqz    $t0, .Lla_open_c_fb
    la.local $t5, g_tmpfs_de_free
    ld.d    $t5, $t5, 0
    beqz    $t5, .Lla_open_c_fb
    la.local $t5, g_file_free
    ld.d    $t5, $t5, 0
    beqz    $t5, .Lla_open_c_fb
    la.local $t5, g_rt_sec_valid
    ld.bu   $t5, $t5, 0
    beqz    $t5, .Lla_open_c_fb
    rdtime.d $t5, $zero
    la.local $t0, g_rt_next_sec_ticks
    ld.d    $t0, $t0, 0
    sub.d   $t0, $t0, $t5
    bge     $zero, $t0, .Lla_open_c_fb

    /* Commit point: pop obj (vn in $t0) and de ($t5), populate & link */
    st.d    $t4, $sp, 72            /* save nlen */
    la.local $t4, g_tmpfs_obj_free
    ld.d    $t0, $t4, 0             /* $t0 = vn = &obj->vn */
    ld.d    $t5, $t0, 144           /* obj->tn.children = next free */
    st.d    $t5, $t4, 0
    st.d    $zero, $t0, 144         /* obj->tn.children = NULL */
    st.d    $s1, $t0, 160           /* obj->tn.parent = dir_vn */

    la.local $t4, g_tmpfs_de_free
    ld.d    $t5, $t4, 0             /* $t5 = de */
    st.w    $t6, $t5, 0             /* de->hash = h */
    ld.d    $t6, $t5, 24            /* de->next */
    st.d    $t6, $t4, 0             /* g_tmpfs_de_free = de->next */
    ld.d    $t6, $sp, 72            /* nlen */
    st.h    $t6, $t5, 4             /* de->name_len = nlen */
    st.d    $t1, $t5, 8             /* de->name_w0 = w0 */
    st.d    $t0, $t5, 16            /* de->vn = vn */
    st.d    $t1, $t5, 48            /* de->name[0..7] = w0 */
    st.b    $zero, $t5, 56          /* de->name[8] = '\0' */
    st.d    $zero, $t5, 40          /* de->hnext = NULL */
    beqz    $t3, 10f
    st.d    $t5, $t3, 0             /* *hp = de */
10:
    st.d    $zero, $t5, 32          /* de->prev = NULL */
    ld.d    $t3, $t2, 16            /* old_head = dir_tn->children */
    st.d    $t3, $t5, 24            /* de->next = old_head */
    beqz    $t3, 1f
    st.d    $t5, $t3, 32            /* old_head->prev = de */
1:
    st.d    $t5, $t2, 16            /* dir_tn->children = de */
    ld.wu   $t3, $t2, 40
    addi.d  $t3, $t3, 1
    st.w    $t3, $t2, 40            /* dir_tn->dir_cnt++ */

    /* Populate new tmpfs vnode_t */
    la.local $t3, g_tmpfs_next_ino
    ld.d    $t4, $t3, 0
    addi.d  $t5, $t4, 1
    st.d    $t5, $t3, 0
    st.d    $t4, $t0, 0             /* vn->ino */
    ld.wu   $t5, $s0, 1640          /* cur->umask */
    nor     $t5, $t5, $zero
    and     $t6, $a3, $t5           /* mode & ~umask */
    andi    $t6, $t6, 0xFFF         /* & 0xFFF */
    li.w    $t5, 0x8000             /* S_IFREG */
    or      $t6, $t6, $t5
    st.w    $t6, $t0, 8             /* vn->mode */
    li.w    $t5, 1
    st.w    $t5, $t0, 12            /* vn->nlink = 1 */
    st.w    $zero, $t0, 16          /* vn->uid = 0 */
    ld.wu   $t5, $s1, 8             /* dir_vn->mode */
    andi    $t5, $t5, 0x400         /* S_ISGID (02000) */
    bnez    $t5, 2f
    ld.wu   $t5, $s0, 1644          /* cur->fsgid */
    b       3f
2:
    ld.wu   $t5, $s1, 20            /* dir_vn->gid */
3:
    st.w    $t5, $t0, 20            /* vn->gid */
    ld.d    $t5, $s1, 24
    st.d    $t5, $t0, 24            /* vn->dev = dir_vn->dev */
    st.d    $zero, $t0, 40          /* vn->size = 0 */
    la.local $t3, g_rt_sec_cached
    ld.d    $t5, $t3, 0
    st.d    $t5, $t0, 48            /* vn->atime = now */
    st.d    $t5, $t0, 56            /* vn->mtime = now */
    st.d    $t5, $t0, 64            /* vn->ctime = now */
    li.w    $t5, 2
    st.d    $t5, $t0, 72            /* vn->refcount=2, fast_dev=0, unlink_dirty=0, _vn_pad0=0 */

.Lla_open_alloc_file:
    /* $t0 = vn, $t1 = w0, $s0 = cur; pop file_t from g_file_free */
    la.local $t3, g_file_free
    ld.d    $t2, $t3, 0             /* $t2 = tf */
    ld.d    $t4, $t2, 24            /* next free */
    st.d    $t4, $t3, 0
    st.w    $zero, $t2, 0           /* tf->type = FILE_TYPE_VNODE */
    st.w    $a2, $t2, 4             /* tf->flags = flags */
    li.w    $t3, 1
    st.w    $t3, $t2, 8             /* tf->refcount = 1 */
    andi    $t3, $a2, 0x400         /* O_APPEND */
    beqz    $t3, 1f
    ld.d    $t3, $t0, 40            /* vn->size */
1:
    st.d    $t3, $t2, 16            /* tf->offset */
    st.d    $t0, $t2, 24            /* tf->vn = vn */
    la.local $t3, g_mount_gen
    ld.wu   $t3, $t3, 0
    st.w    $t3, $t2, 172           /* tf->mount_gen */
    la.local $t4, g_last_dir
    ld.d    $t3, $t4, 8
    st.d    $t3, $t2, 176           /* tf->mount_flags = g_last_dir.mflags */

    /* Copy g_last_dir.path[0..dlen] (8B chunks) + w0 + '\0' into tf->path (+184) */
    ld.hu   $t3, $t4, 4             /* dlen */
    addi.d  $t3, $t3, 1             /* dlen + 1 */
    addi.d  $t5, $t4, 24            /* src = &g_last_dir.path[0] */
    addi.d  $t6, $t2, 184           /* dst = &tf->path[0] */
    add.d   $t4, $t6, $t3           /* dst + dlen + 1 */
2:
    ld.d    $t0, $t5, 0
    st.d    $t0, $t6, 0
    addi.d  $t5, $t5, 8
    addi.d  $t6, $t6, 8
    addi.d  $t3, $t3, -8
    blt     $zero, $t3, 2b
    st.d    $t1, $t4, 0             /* tf->path[dlen+1..dlen+8] = w0 */
    st.b    $zero, $t4, 8           /* NUL terminate */

    /* Install tf into cur->fdt->entries[first_free_fd] */
    ld.d    $t0, $s0, 64            /* fdt */
    li.w    $t3, 8192
    add.d   $t3, $t0, $t3           /* &fdt->vnode_mask[0] */
    ld.w    $a0, $t3, 72            /* $a0 = fd = first_free_fd */
    slli.d  $t4, $a0, 4
    add.d   $t4, $t0, $t4           /* &fdt->entries[fd] */
    st.d    $t2, $t4, 0             /* entries[fd].file = tf */
    srli.d  $t5, $a2, 19
    andi    $t5, $t5, 1             /* (flags & O_CLOEXEC) ? FD_CLOEXEC : 0 */
    st.w    $t5, $t4, 8
    srli.d  $t4, $a0, 6
    slli.d  $t4, $t4, 3
    add.d   $t4, $t3, $t4           /* &vnode_mask[fd >> 6] */
    ld.d    $t5, $t4, 0
    li.w    $t6, 1
    sll.d   $t6, $t6, $a0
    or      $t5, $t5, $t6
    st.d    $t5, $t4, 0
    addi.d  $t4, $a0, 1
    st.w    $t4, $t3, 72            /* first_free_fd = fd + 1 */
    ld.w    $t5, $t3, 68            /* max_fd */
    bge     $t5, $t4, .Lla_open_ret
    st.w    $t4, $t3, 68            /* max_fd = fd + 1 */
    b       .Lla_open_ret

.Lla_open_eexist:
    li.d    $a0, -17
    b       .Lla_open_ret

.Lla_open_fault:
    la.local $t5, g_uaccess_fixup_pc
    st.d    $zero, $t5, 0
    li.d    $a0, -14
.Lla_open_ret:
    ld.d    $t0, $sp, 0
    addi.d  $t0, $t0, 4
    csrwr   $t0, CSR_ERA
    ld.d    $t0, $sp, 8
    csrrd   $t1, CSR_PRMD
    beq     $t0, $t1, 1f
    csrwr   $t0, CSR_PRMD
1:
    addi.d  $t0, $sp, 112
    csrwr   $t0, CSR_SAVE0
    ld.d    $t3, $sp, 24
    ld.d    $t4, $sp, 32
    ld.d    $t5, $sp, 40
    ld.d    $t6, $sp, 48
    ld.d    $s0, $sp, 56
    ld.d    $s1, $sp, 64
    ld.d    $t0, $sp, 80
    ld.d    $t1, $sp, 88
    ld.d    $t2, $sp, 96
    ld.d    $sp, $sp, 16
    ertn

.Lla_open_c_fb_disarm:
    st.d    $zero, $t5, 0
.Lla_open_c_fb:
    ld.d    $t0, $sp, 0
    csrrd   $t1, CSR_ERA
    beq     $t0, $t1, 1f
    csrwr   $t0, CSR_ERA
1:
    ld.d    $t0, $sp, 8
    csrrd   $t1, CSR_PRMD
    beq     $t0, $t1, 2f
    csrwr   $t0, CSR_PRMD
2:
    ld.d    $t0, $sp, 16
    csrwr   $t0, CSR_SAVE0
    ld.d    $t3, $sp, 24
    ld.d    $t4, $sp, 32
    ld.d    $t5, $sp, 40
    ld.d    $t6, $sp, 48
    ld.d    $s0, $sp, 56
    ld.d    $s1, $sp, 64
    addi.d  $sp, $sp, 80
.Lla_open_c_go:
    b       _la_fast_c_go

/* Pure-asm leaf fast path for SYS_rt_sigreturn (Tag 7).
 * Inputs: $t1 = cur, CSR_SAVE0 = user_sp, $sp = kernel_sp - 32 (orig $t0..$t2 @ 0..16($sp)). */
.balign 16
_la_leaf_rt_sigreturn:
    ld.d    $t0, $t1, 56            /* cur->mm */
    beqz    $t0, .Lla_sigret_bail_raw
    csrrd   $t2, CSR_SAVE0          /* $t2 = usp = user_sp */
    li.w    $t0, 4096
    bltu    $t2, $t0, .Lla_sigret_bail_raw
    srli.d  $t0, $t2, 13
    addi.d  $t0, $t0, 1
    srli.d  $t0, $t0, 25
    bnez    $t0, .Lla_sigret_bail_raw /* usp >= 0x3FFFFFE000 */

    /* Allocate 32B frame (total 64B below kernel_sp; orig $t0..$t2 @ 32..48($sp)) */
    addi.d  $sp, $sp, -32
    csrrd   $t0, CSR_ERA
    st.d    $t0, $sp, 0
    csrrd   $t0, CSR_PRMD
    st.d    $t0, $sp, 8
    move    $t0, $zero
    csrwr   $t0, CSR_SAVE0
    st.d    $t0, $sp, 16            /* user_sp = usp */
    st.d    $t1, $sp, 24            /* cur */

    la.local $t0, .Lla_sigret_fault
    la.local $t1, g_uaccess_fixup_pc
    st.d    $t0, $t1, 0

    /* Probe both high page (+576/+584) and low page (+144) & verify magic BEFORE mutating state */
    ld.d    $t0, $t2, 576           /* magic */
    la.local $t1, _la_sigframe_magic_lit
    ld.d    $t1, $t1, 0
    bne     $t0, $t1, .Lla_sigret_fault
    ld.d    $t0, $t2, 584           /* saved_status (high page) */
    ld.d    $t1, $t2, 144           /* uc_stack_sp (low page) */

    /* Commit point: all offsets 144..584 are mapped and readable with interrupts off */
    /* Restore PRMD = (saved_status & ~7) | 7 = saved_status | 7 */
    ori     $t0, $t0, 7
    csrrd   $t1, CSR_PRMD
    beq     $t0, $t1, 1f
    csrwr   $t0, CSR_PRMD
1:
    ld.d    $t0, $t2, 304           /* uc.mc_pc = saved ERA */
    csrwr   $t0, CSR_ERA

    /* Restore cur->sig_mask */
    ld.d    $t0, $t2, 168           /* uc_sigmask[0] */
    li.w    $t1, 0x40100            /* SIGKILL | SIGSTOP */
    nor     $t1, $t1, $zero
    and     $t0, $t0, $t1
    ld.d    $t1, $sp, 24            /* cur */
    st.d    $t0, $t1, 72            /* cur->sig_mask */

    /* Restore cur->sas_ss_* */
    ld.w    $t0, $t2, 152           /* uc_stack_flags */
    andi    $t0, $t0, 2             /* SS_DISABLE */
    beqz    $t0, 2f
    st.d    $zero, $t1, 1656        /* sas_ss_sp = 0 */
    st.d    $zero, $t1, 1664        /* sas_ss_size = 0 */
    li.w    $t0, 2
    st.w    $t0, $t1, 1652          /* sas_ss_flags = SS_DISABLE */
    b       3f
2:
    ld.d    $t0, $t2, 160           /* uc_stack_size */
    li.w    $t1, 2048               /* MINSIGSTKSZ */
    bltu    $t0, $t1, 3f
    ld.d    $t1, $sp, 24            /* cur */
    st.d    $t0, $t1, 1664          /* sas_ss_size */
    ld.d    $t0, $t2, 144
    st.d    $t0, $t1, 1656          /* sas_ss_sp */
    ld.wu   $t0, $t2, 152
    srli.d  $t0, $t0, 31
    slli.d  $t0, $t0, 31            /* uc_stack_flags & SS_AUTODISARM (bit 31) */
    st.w    $t0, $t1, 1652          /* sas_ss_flags */
3:
    /* Restore all user GPRs directly from usp + 320..560 */
    ld.d    $r1,  $t2, 320
    ld.d    $r2,  $t2, 328
    ld.d    $r4,  $t2, 344
    ld.d    $r5,  $t2, 352
    ld.d    $r6,  $t2, 360
    ld.d    $r7,  $t2, 368
    ld.d    $r8,  $t2, 376
    ld.d    $r9,  $t2, 384
    ld.d    $r10, $t2, 392
    ld.d    $r11, $t2, 400
    ld.d    $r15, $t2, 432
    ld.d    $r16, $t2, 440
    ld.d    $r17, $t2, 448
    ld.d    $r18, $t2, 456
    ld.d    $r19, $t2, 464
    ld.d    $r20, $t2, 472
    ld.d    $r21, $t2, 480
    ld.d    $r22, $t2, 488
    ld.d    $r23, $t2, 496
    ld.d    $r24, $t2, 504
    ld.d    $r25, $t2, 512
    ld.d    $r26, $t2, 520
    ld.d    $r27, $t2, 528
    ld.d    $r28, $t2, 536
    ld.d    $r29, $t2, 544
    ld.d    $r30, $t2, 552
    ld.d    $r31, $t2, 560

    /* Disarm fixup, restore SAVE0 = kernel_sp, restore $sp & $t0..$t2 last */
    la.local $t0, g_uaccess_fixup_pc
    st.d    $zero, $t0, 0
    addi.d  $t0, $sp, 64
    csrwr   $t0, CSR_SAVE0
    ld.d    $sp,  $t2, 336          /* user $r3 ($sp) */
    ld.d    $t0,  $t2, 408          /* user $r12 ($t0) */
    ld.d    $t1,  $t2, 416          /* user $r13 ($t1) */
    ld.d    $t2,  $t2, 424          /* user $r14 ($t2) */
    ertn

.Lla_sigret_fault:
    la.local $t0, g_uaccess_fixup_pc
    st.d    $zero, $t0, 0
    ld.d    $t0, $sp, 0
    csrrd   $t1, CSR_ERA
    beq     $t0, $t1, 1f
    csrwr   $t0, CSR_ERA
1:
    ld.d    $t0, $sp, 8
    csrrd   $t1, CSR_PRMD
    beq     $t0, $t1, 2f
    csrwr   $t0, CSR_PRMD
2:
    ld.d    $t0, $sp, 16
    csrwr   $t0, CSR_SAVE0
    addi.d  $sp, $sp, 32
.Lla_sigret_bail_raw:
    b       _la_fast_bail

/* Pure-asm leaf fast path for SYS_kill($a0=pid, $a1=sig) self-signal delivery (Tag 8).
 * Inputs: $t1 = cur, $a0 = pid, $a1 = sig, CSR_SAVE0 = user_sp. */
.balign 16
_la_leaf_kill_self:
    ld.bu   $t0, $t1, 54            /* cur->has_threads == 0 */
    bnez    $t0, .Lla_kill_bail_raw
    ld.d    $t0, $t1, 56            /* cur->mm != NULL */
    beqz    $t0, .Lla_kill_bail_raw
    ld.w    $t0, $t1, 4             /* cur->tgid */
    slli.w  $t2, $a0, 0             /* pid */
    bne     $t2, $t0, .Lla_kill_bail_raw
    ld.w    $t2, $t1, 0             /* cur->pid == cur->tgid */
    bne     $t2, $t0, .Lla_kill_bail_raw
    slli.w  $t0, $a1, 0             /* sig */
    bnez    $t0, 1f
    move    $a0, $zero
    b       _la_leaf_ret_fast       /* kill(self, 0): probe succeeds immediately */
1:
    addi.d  $t2, $t0, -1
    li.w    $t0, 64
    bgeu    $t2, $t0, .Lla_kill_bail_raw /* sig not in 1..64 */
    /* Check sig not blocked in cur->sig_mask */
    li.w    $t0, 1
    sll.d   $t0, $t0, $t2           /* 1ULL << (sig - 1) */
    ld.d    $t2, $t1, 72            /* cur->sig_mask */
    and     $t0, $t0, $t2
    bnez    $t0, .Lla_kill_bail_raw
    /* Require SS_DISABLE on sas_ss_flags (no active altstack) */
    ld.wu   $t0, $t1, 1652          /* cur->sas_ss_flags */
    andi    $t0, $t0, 2             /* SS_DISABLE */
    beqz    $t0, .Lla_kill_bail_raw
    /* Compute act = &cur->sig_actions[sig] = cur + 80 + sig * 24 */
    slli.w  $t0, $a1, 0
    slli.d  $t2, $t0, 4
    slli.d  $t0, $t0, 3
    add.d   $t0, $t0, $t2
    add.d   $t0, $t1, $t0
    addi.d  $t0, $t0, 80            /* $t0 = act */
    ld.d    $t2, $t0, 0             /* act->sa_handler */
    li.w    $t0, 2
    bltu    $t2, $t0, .Lla_kill_bail_raw /* SIG_DFL (0) or SIG_IGN (1) */
    /* Recompute act in $t0 and check !(sa_flags & (SA_ONSTACK | SA_RESETHAND)) */
    slli.w  $t0, $a1, 0
    slli.d  $t2, $t0, 4
    slli.d  $t0, $t0, 3
    add.d   $t0, $t0, $t2
    add.d   $t0, $t1, $t0
    addi.d  $t0, $t0, 80            /* $t0 = act */
    ld.d    $t2, $t0, 8             /* act->sa_flags */
    srli.d  $t2, $t2, 27
    andi    $t2, $t2, 0x11          /* bit 27 (SA_ONSTACK) | bit 31 (SA_RESETHAND) */
    bnez    $t2, .Lla_kill_bail_raw
    /* Compute usp = (user_sp - 608) & ~15 and validate user range */
    csrrd   $t2, CSR_SAVE0          /* user_sp */
    li.w    $t0, 4704               /* 4096 + 608 */
    bltu    $t2, $t0, .Lla_kill_bail_raw
    addi.d  $t2, $t2, -608
    bstrins.d $t2, $zero, 3, 0      /* $t2 = usp (16-byte aligned) */
    srli.d  $t0, $t2, 13
    addi.d  $t0, $t0, 1
    srli.d  $t0, $t0, 25
    bnez    $t0, .Lla_kill_bail_raw /* usp >= 0x3FFFFFE000 */

    /* Allocate 48B frame (total 80B below kernel_sp; orig $t0..$t2 @ 48..64($sp)) */
    addi.d  $sp, $sp, -48
    csrrd   $t0, CSR_ERA
    st.d    $t0, $sp, 0
    csrrd   $t0, CSR_PRMD
    st.d    $t0, $sp, 8
    move    $t0, $zero
    csrwr   $t0, CSR_SAVE0
    st.d    $t0, $sp, 16            /* user_sp */
    st.d    $t1, $sp, 24            /* cur */
    st.d    $t2, $sp, 40            /* usp */
    /* Compute & save act at 32($sp) */
    slli.w  $t0, $a1, 0
    slli.d  $t2, $t0, 4
    slli.d  $t0, $t0, 3
    add.d   $t0, $t0, $t2
    add.d   $t0, $t1, $t0
    addi.d  $t0, $t0, 80
    st.d    $t0, $sp, 32            /* act */
    ld.d    $t2, $sp, 40            /* $t2 = usp */

    la.local $t0, .Lla_kill_fault
    la.local $t1, g_uaccess_fixup_pc
    st.d    $t0, $t1, 0

    /* Write linux_siginfo_t @ 0..127(usp) using ONLY $t0, $t1, $t2 (all other regs live!) */
    slli.w  $t0, $a1, 0             /* si_signo = sig, si_errno = 0 */
    st.d    $t0, $t2,   0
    st.d    $zero, $t2, 8           /* si_code = SI_USER (0) */
    ld.d    $t1, $sp, 24            /* cur */
    ld.wu   $t0, $t1, 4             /* cur->tgid */
    st.w    $t0, $t2,  16           /* si_pid */
    ld.wu   $t0, $t1, 1648          /* cur->uid */
    st.w    $t0, $t2,  20           /* si_uid */
    st.d    $zero, $t2,  24
    st.d    $zero, $t2,  32
    st.d    $zero, $t2,  40
    st.d    $zero, $t2,  48
    st.d    $zero, $t2,  56
    st.d    $zero, $t2,  64
    st.d    $zero, $t2,  72
    st.d    $zero, $t2,  80
    st.d    $zero, $t2,  88
    st.d    $zero, $t2,  96
    st.d    $zero, $t2, 104
    st.d    $zero, $t2, 112
    st.d    $zero, $t2, 120

    /* Write linux_ucontext_t header @ 128..303(usp) */
    st.d    $zero, $t2, 128         /* uc_flags */
    st.d    $zero, $t2, 136         /* uc_link */
    ld.d    $t0, $t1, 1656          /* cur->sas_ss_sp */
    st.d    $t0, $t2, 144
    li.w    $t0, 2                  /* SS_DISABLE */
    st.d    $t0, $t2, 152           /* uc_stack_flags | _stack_pad */
    ld.d    $t0, $t1, 1664          /* cur->sas_ss_size */
    st.d    $t0, $t2, 160
    ld.d    $t0, $t1, 72            /* cur->sig_mask */
    st.d    $t0, $t2, 168           /* uc_sigmask[0] */
    st.d    $zero, $t2, 176
    st.d    $zero, $t2, 184
    st.d    $zero, $t2, 192
    st.d    $zero, $t2, 200
    st.d    $zero, $t2, 208
    st.d    $zero, $t2, 216
    st.d    $zero, $t2, 224
    st.d    $zero, $t2, 232
    st.d    $zero, $t2, 240
    st.d    $zero, $t2, 248
    st.d    $zero, $t2, 256
    st.d    $zero, $t2, 264
    st.d    $zero, $t2, 272
    st.d    $zero, $t2, 280
    st.d    $zero, $t2, 288
    st.d    $zero, $t2, 296

    /* Write uc.mc_pc @ 304, uc.mc_gregs[0..31] @ 312..567, mc_flags @ 568 */
    ld.d    $t0, $sp, 0
    addi.d  $t0, $t0, 4             /* return PC after syscall */
    st.d    $t0, $t2, 304
    st.d    $zero, $t2, 312         /* mc_gregs[0] = 0 */
    st.d    $r1,  $t2, 320
    st.d    $r2,  $t2, 328
    ld.d    $t0,  $sp, 16           /* user_sp */
    st.d    $t0,  $t2, 336
    st.d    $zero, $t2, 344         /* saved $a0 ($r4) = 0 (kill return value) */
    st.d    $r5,  $t2, 352
    st.d    $r6,  $t2, 360
    st.d    $r7,  $t2, 368
    st.d    $r8,  $t2, 376
    st.d    $r9,  $t2, 384
    st.d    $r10, $t2, 392
    st.d    $r11, $t2, 400
    ld.d    $t0,  $sp, 48           /* orig $t0 ($r12) */
    st.d    $t0,  $t2, 408
    ld.d    $t0,  $sp, 56           /* orig $t1 ($r13) */
    st.d    $t0,  $t2, 416
    ld.d    $t0,  $sp, 64           /* orig $t2 ($r14) */
    st.d    $t0,  $t2, 424
    st.d    $r15, $t2, 432
    st.d    $r16, $t2, 440
    st.d    $r17, $t2, 448
    st.d    $r18, $t2, 456
    st.d    $r19, $t2, 464
    st.d    $r20, $t2, 472
    st.d    $r21, $t2, 480
    st.d    $r22, $t2, 488
    st.d    $r23, $t2, 496
    st.d    $r24, $t2, 504
    st.d    $r25, $t2, 512
    st.d    $r26, $t2, 520
    st.d    $r27, $t2, 528
    st.d    $r28, $t2, 536
    st.d    $r29, $t2, 544
    st.d    $r30, $t2, 552
    st.d    $r31, $t2, 560
    st.d    $zero, $t2, 568         /* mc_flags | _mc_pad */

    /* Write magic @ 576, saved_status @ 584 */
    la.local $t0, _la_sigframe_magic_lit
    ld.d    $t0, $t0, 0
    st.d    $t0, $t2, 576
    ld.d    $t0, $sp, 8             /* original PRMD */
    st.d    $t0, $t2, 584

    /* Commit point: disarm fixup BEFORE mutating cur->sig_mask or user regs */
    la.local $t0, g_uaccess_fixup_pc
    st.d    $zero, $t0, 0

    /* Update cur->sig_mask = (cur->sig_mask | act->sa_mask | (NODEFER ? 0 : bit)) & ~(KILL|STOP) */
    ld.d    $t1, $sp, 24            /* cur */
    ld.d    $t0, $sp, 32            /* act */
    ld.d    $t2, $t1, 72            /* cur->sig_mask */
    ld.d    $t1, $t0, 16            /* act->sa_mask */
    or      $t2, $t2, $t1
    ld.d    $t1, $t0, 8             /* act->sa_flags */
    srli.d  $t1, $t1, 30
    andi    $t1, $t1, 1             /* SA_NODEFER (0x40000000) */
    bnez    $t1, 1f
    slli.w  $t1, $a1, 0
    addi.d  $t1, $t1, -1
    li.w    $t0, 1
    sll.d   $t0, $t0, $t1
    or      $t2, $t2, $t0
1:
    li.w    $t0, 0x40100            /* SIGKILL | SIGSTOP */
    nor     $t0, $t0, $zero
    and     $t2, $t2, $t0
    ld.d    $t1, $sp, 24            /* cur */
    st.d    $t2, $t1, 72            /* cur->sig_mask */

    /* Enter signal handler: ERA=handler, $ra=USER_SIGTRAMP_VA, $sp=usp, $a0=sig, $a1=usp, $a2=usp+128 */
    ld.d    $t0, $sp, 32            /* act */
    ld.d    $t0, $t0, 0             /* act->sa_handler */
    csrwr   $t0, CSR_ERA
    ld.d    $t0, $sp, 8
    csrrd   $t1, CSR_PRMD
    beq     $t0, $t1, 2f
    csrwr   $t0, CSR_PRMD
2:
    addi.d  $t0, $sp, 80
    csrwr   $t0, CSR_SAVE0          /* restore kernel_sp */
    slli.w  $a0, $a1, 0             /* arg0 = sig */
    ld.d    $a1, $sp, 40            /* arg1 = usp (&info) */
    addi.d  $a2, $a1, 128           /* arg2 = usp + 128 (&uc) */
    li.d    $ra, -1
    srli.d  $ra, $ra, 38
    slli.d  $ra, $ra, 12            /* USER_SIGTRAMP_VA = 0x3FFFFFF000 */
    ld.d    $t0, $sp, 48
    ld.d    $t1, $sp, 56
    ld.d    $t2, $sp, 64
    ld.d    $sp, $sp, 40            /* $sp = usp */
    ertn

.Lla_kill_fault:
    la.local $t0, g_uaccess_fixup_pc
    st.d    $zero, $t0, 0
    ld.d    $t0, $sp, 0
    csrrd   $t1, CSR_ERA
    beq     $t0, $t1, 1f
    csrwr   $t0, CSR_ERA
1:
    ld.d    $t0, $sp, 8
    csrrd   $t1, CSR_PRMD
    beq     $t0, $t1, 2f
    csrwr   $t0, CSR_PRMD
2:
    ld.d    $t0, $sp, 16
    csrwr   $t0, CSR_SAVE0
    addi.d  $sp, $sp, 48
.Lla_kill_bail_raw:
    b       _la_fast_bail

.balign 8
_la_sigframe_magic_lit:
    .dword  0x516F52614D452026

/* Pure-asm leaf fast path for SYS_fstatat($a0=dirfd, $a1=upath, $a2=ubuf, $a3=flags)
 * with AT_EMPTY_PATH and empty path on tmpfs/ext4 vnodes (Tag 9). */
.balign 16
_la_leaf_fstatat:
    srli.d  $t0, $a3, 12
    andi    $t0, $t0, 1             /* AT_EMPTY_PATH (0x1000) */
    beqz    $t0, .Lla_fstatat_c_go
    li.w    $t0, 4096
    bltu    $a1, $t0, .Lla_fstatat_c_go
    srli.d  $t0, $a1, 13
    addi.d  $t0, $t0, 1
    srli.d  $t0, $t0, 25
    bnez    $t0, .Lla_fstatat_c_go  /* upath >= 0x3FFFFFE000 */
    andi    $t0, $a2, 7             /* 8-byte aligned ubuf */
    bnez    $t0, .Lla_fstatat_c_go
    li.w    $t0, 4096
    bltu    $a2, $t0, .Lla_fstatat_c_go
    srli.d  $t0, $a2, 13
    addi.d  $t0, $t0, 1
    srli.d  $t0, $t0, 25
    bnez    $t0, .Lla_fstatat_c_go  /* ubuf >= 0x3FFFFFE000 */
    slli.w  $t0, $a0, 0             /* dirfd */
    li.w    $t2, 512
    bgeu    $t0, $t2, .Lla_fstatat_c_go
    ld.d    $t2, $t1, 64            /* cur->fdt */
    beqz    $t2, .Lla_fstatat_c_go
    slli.d  $t0, $t0, 4
    add.d   $t0, $t2, $t0
    ld.d    $t0, $t0, 0             /* f = fdt->entries[dirfd].file */
    beqz    $t0, .Lla_fstatat_c_go
    ld.wu   $t2, $t0, 0             /* f->type == FILE_TYPE_VNODE (0) */
    bnez    $t2, .Lla_fstatat_c_go
    ld.d    $t0, $t0, 24            /* vn = f->vn */
    beqz    $t0, .Lla_fstatat_c_go
    ld.d    $t1, $t0, 80            /* vn->ops */
    la.local $t2, g_tmpfs_ops
    beq     $t1, $t2, .Lla_fstatat_tmpfs
    la.local $t2, g_ext4_vnode_ops
    bne     $t1, $t2, .Lla_fstatat_c_go
    ld.d    $t1, $t0, 96            /* ed = vn->fs_data */
    beqz    $t1, .Lla_fstatat_szblk
    ld.wu   $t2, $t1, 32            /* ed->raw.i_blocks_lo */
    b       .Lla_fstatat_write
.Lla_fstatat_tmpfs:
    ld.d    $t1, $t0, 96            /* tn = vn->fs_data */
    beqz    $t1, .Lla_fstatat_szblk
    ld.bu   $t2, $t1, 44            /* tn->uses_pages */
    beqz    $t2, .Lla_fstatat_szblk
    ld.d    $t2, $t1, 8             /* tn->alloc_pages */
    slli.d  $t2, $t2, 3
    b       .Lla_fstatat_write
.Lla_fstatat_szblk:
    ld.d    $t2, $t0, 40            /* vn->size */
    addi.d  $t2, $t2, 511
    srli.d  $t2, $t2, 9
.Lla_fstatat_write:
    addi.d  $sp, $sp, -32           /* total 64B below kernel_sp; matches _la_leaf_uac_ret */
    csrrd   $t1, CSR_ERA
    st.d    $t1, $sp, 0
    csrrd   $t1, CSR_PRMD
    st.d    $t1, $sp, 8
    move    $t1, $zero
    csrwr   $t1, CSR_SAVE0
    st.d    $t1, $sp, 16            /* user_sp */
    st.d    $t3, $sp, 24
    move    $t3, $t0                /* $t3 = vn */
    la.local $t0, _la_leaf_uac_efault_t3
    la.local $t1, g_uaccess_fixup_pc
    st.d    $t0, $t1, 0

    ld.bu   $t0, $a1, 0             /* check upath[0] == '\0' */
    bnez    $t0, .Lla_fstatat_nonempty

    ld.d    $t0, $t3, 24            /* st_dev */
    st.d    $t0, $a2,   0
    ld.d    $t0, $t3,  0            /* st_ino */
    st.d    $t0, $a2,   8
    ld.d    $t0, $t3,  8            /* st_mode | st_nlink */
    st.d    $t0, $a2,  16
    ld.d    $t0, $t3, 16            /* st_uid | st_gid */
    st.d    $t0, $a2,  24
    ld.d    $t0, $t3, 32            /* st_rdev */
    st.d    $t0, $a2,  32
    st.d    $zero, $a2, 40          /* __pad1 */
    ld.d    $t0, $t3, 40            /* st_size */
    st.d    $t0, $a2,  48
    li.w    $t0, 4096               /* st_blksize=4096 | __pad2=0 */
    st.d    $t0, $a2,  56
    st.d    $t2, $a2,  64           /* st_blocks */
    ld.d    $t0, $t3, 48            /* st_atime_sec */
    st.d    $t0, $a2,  72
    st.d    $zero, $a2, 80
    ld.d    $t0, $t3, 56            /* st_mtime_sec */
    st.d    $t0, $a2,  88
    st.d    $zero, $a2, 96
    ld.d    $t0, $t3, 64            /* st_ctime_sec */
    st.d    $t0, $a2, 104
    st.d    $zero, $a2, 112
    st.d    $zero, $a2, 120

    st.d    $zero, $t1, 0           /* disarm g_uaccess_fixup_pc */
    move    $a0, $zero
    ld.d    $t3, $sp, 24
    b       _la_leaf_uac_ret

.Lla_fstatat_nonempty:
    st.d    $zero, $t1, 0           /* disarm fixup */
    ld.d    $t0, $sp, 0
    csrrd   $t1, CSR_ERA
    beq     $t0, $t1, 1f
    csrwr   $t0, CSR_ERA
1:
    ld.d    $t0, $sp, 8
    csrrd   $t1, CSR_PRMD
    beq     $t0, $t1, 2f
    csrwr   $t0, CSR_PRMD
2:
    ld.d    $t0, $sp, 16
    csrwr   $t0, CSR_SAVE0
    ld.d    $t3, $sp, 24
    addi.d  $sp, $sp, 32
.Lla_fstatat_c_go:
    b       _la_fast_c_go

/* Pure-asm leaf fast path for SYS_statx($a0=dirfd, $a1=upath, $a2=flags, $a3=mask, $a4=ubuf)
 * with AT_EMPTY_PATH and empty path on tmpfs/ext4 vnodes (Tag 10). */
.balign 16
_la_leaf_statx:
    slli.w  $t0, $a2, 0             /* flags */
    srli.d  $t2, $t0, 12
    andi    $t2, $t2, 1             /* AT_EMPTY_PATH (0x1000) */
    beqz    $t2, .Lla_fstatat_c_go
    li.w    $t2, 0x7900
    nor     $t2, $t2, $zero
    and     $t2, $t0, $t2           /* (flags & ~0x7900) == 0 */
    bnez    $t2, .Lla_fstatat_c_go
    li.w    $t2, 0x6000
    and     $t0, $t0, $t2
    beq     $t0, $t2, .Lla_fstatat_c_go /* (flags & 0x6000) != 0x6000 */
    srli.d  $t0, $a3, 31
    andi    $t0, $t0, 1             /* (req_mask & 0x80000000) == 0 */
    bnez    $t0, .Lla_fstatat_c_go
    li.w    $t0, 4096
    bltu    $a1, $t0, .Lla_fstatat_c_go
    srli.d  $t0, $a1, 13
    addi.d  $t0, $t0, 1
    srli.d  $t0, $t0, 25
    bnez    $t0, .Lla_fstatat_c_go  /* upath >= 0x3FFFFFE000 */
    andi    $t0, $a4, 7             /* 8-byte aligned ubuf */
    bnez    $t0, .Lla_fstatat_c_go
    li.w    $t0, 4096
    bltu    $a4, $t0, .Lla_fstatat_c_go
    srli.d  $t0, $a4, 13
    addi.d  $t0, $t0, 1
    srli.d  $t0, $t0, 25
    bnez    $t0, .Lla_fstatat_c_go  /* ubuf >= 0x3FFFFFE000 */
    slli.w  $t0, $a0, 0             /* dirfd */
    li.w    $t2, 512
    bgeu    $t0, $t2, .Lla_fstatat_c_go
    ld.d    $t2, $t1, 64            /* cur->fdt */
    beqz    $t2, .Lla_fstatat_c_go
    slli.d  $t0, $t0, 4
    add.d   $t0, $t2, $t0
    ld.d    $t0, $t0, 0             /* f = fdt->entries[dirfd].file */
    beqz    $t0, .Lla_fstatat_c_go
    ld.wu   $t2, $t0, 0             /* f->type == FILE_TYPE_VNODE (0) */
    bnez    $t2, .Lla_fstatat_c_go
    ld.d    $t0, $t0, 24            /* vn = f->vn */
    beqz    $t0, .Lla_fstatat_c_go
    ld.d    $t1, $t0, 80            /* vn->ops */
    la.local $t2, g_tmpfs_ops
    beq     $t1, $t2, .Lla_statx_tmpfs
    la.local $t2, g_ext4_vnode_ops
    bne     $t1, $t2, .Lla_fstatat_c_go
    ld.d    $t1, $t0, 96
    beqz    $t1, .Lla_statx_szblk
    ld.wu   $t2, $t1, 32            /* ed->raw.i_blocks_lo */
    b       .Lla_statx_write
.Lla_statx_tmpfs:
    ld.d    $t1, $t0, 96
    beqz    $t1, .Lla_statx_szblk
    ld.bu   $t2, $t1, 44            /* tn->uses_pages */
    beqz    $t2, .Lla_statx_szblk
    ld.d    $t2, $t1, 8             /* tn->alloc_pages */
    slli.d  $t2, $t2, 3
    b       .Lla_statx_write
.Lla_statx_szblk:
    ld.d    $t2, $t0, 40            /* vn->size */
    addi.d  $t2, $t2, 511
    srli.d  $t2, $t2, 9
.Lla_statx_write:
    addi.d  $sp, $sp, -32           /* total 64B below kernel_sp; matches _la_leaf_uac_ret */
    csrrd   $t1, CSR_ERA
    st.d    $t1, $sp, 0
    csrrd   $t1, CSR_PRMD
    st.d    $t1, $sp, 8
    move    $t1, $zero
    csrwr   $t1, CSR_SAVE0
    st.d    $t1, $sp, 16            /* user_sp */
    st.d    $t3, $sp, 24
    move    $t3, $t0                /* $t3 = vn */
    la.local $t0, _la_leaf_uac_efault_t3
    la.local $t1, g_uaccess_fixup_pc
    st.d    $t0, $t1, 0

    ld.bu   $t0, $a1, 0             /* check upath[0] == '\0' */
    bnez    $t0, .Lla_fstatat_nonempty

    li.w    $t0, 4096
    slli.d  $t0, $t0, 32
    ori     $t0, $t0, 0x7FF         /* stx_mask=0x7FF | stx_blksize=4096 */
    st.d    $t0, $a4,   0
    ld.wu   $t0, $t3, 8             /* vn->mode */
    srli.d  $t0, $t0, 12
    andi    $t0, $t0, 0xF
    addi.d  $t0, $t0, -8            /* S_IFREG == 8? */
    beqz    $t0, 1f
    addi.d  $t0, $t0, 4             /* S_IFDIR == 4? */
    bnez    $t0, 2f
1:
    ld.wu   $t0, $t3, 112           /* vn->fs_flags */
    andi    $t0, $t0, 0x74
    st.d    $t0, $a4,   8           /* stx_attributes */
    li.w    $t0, 0x74
    st.d    $t0, $a4,  56           /* stx_attributes_mask */
    b       3f
2:
    st.d    $zero, $a4,  8
    st.d    $zero, $a4, 56
3:
    ld.wu   $t0, $t3, 12            /* vn->nlink */
    st.w    $t0, $a4, 16
    ld.wu   $t0, $t3, 16            /* vn->uid */
    st.w    $t0, $a4, 20
    ld.wu   $t0, $t3, 20            /* vn->gid */
    st.w    $t0, $a4, 24
    ld.hu   $t0, $t3,  8            /* vn->mode (u16) | __spare0=0 */
    st.w    $t0, $a4, 28
    ld.d    $t0, $t3,  0            /* stx_ino */
    st.d    $t0, $a4, 32
    ld.d    $t0, $t3, 40            /* stx_size */
    st.d    $t0, $a4, 40
    st.d    $t2, $a4, 48            /* stx_blocks */
    ld.d    $t0, $t3, 48            /* stx_atime.tv_sec */
    st.d    $t0, $a4, 64
    st.d    $zero, $a4, 72
    ld.d    $t0, $t3, 64            /* stx_btime.tv_sec = ctime */
    st.d    $t0, $a4, 80
    st.d    $zero, $a4, 88
    st.d    $t0, $a4, 96            /* stx_ctime.tv_sec */
    st.d    $zero, $a4, 104
    ld.d    $t0, $t3, 56            /* stx_mtime.tv_sec */
    st.d    $t0, $a4, 112
    st.d    $zero, $a4, 120
    ld.d    $t0, $t3, 32            /* vn->rdev */
    srli.d  $t2, $t0, 8
    st.w    $t2, $a4, 128           /* stx_rdev_major */
    andi    $t0, $t0, 0xFF
    st.w    $t0, $a4, 132           /* stx_rdev_minor */
    ld.d    $t0, $t3, 24            /* vn->dev */
    srli.d  $t2, $t0, 8
    st.w    $t2, $a4, 136           /* stx_dev_major */
    andi    $t0, $t0, 0xFF
    st.w    $t0, $a4, 140           /* stx_dev_minor */
    st.d    $zero, $a4, 144         /* stx_mnt_id .. __spare3[11] */
    st.d    $zero, $a4, 152
    st.d    $zero, $a4, 160
    st.d    $zero, $a4, 168
    st.d    $zero, $a4, 176
    st.d    $zero, $a4, 184
    st.d    $zero, $a4, 192
    st.d    $zero, $a4, 200
    st.d    $zero, $a4, 208
    st.d    $zero, $a4, 216
    st.d    $zero, $a4, 224
    st.d    $zero, $a4, 232
    st.d    $zero, $a4, 240
    st.d    $zero, $a4, 248

    st.d    $zero, $t1, 0           /* disarm g_uaccess_fixup_pc */
    move    $a0, $zero
    ld.d    $t3, $sp, 24
    b       _la_leaf_uac_ret

/* Pure-asm leaf fast path for SYS_pselect6($a0=nfds, $a1=ur, $a2=uw, $a3=ue, $a4=uto, $a5=usig)
 * when 1 <= nfds <= 128, ue == NULL, exactly one of ur/uw is non-NULL, all set fds are vnodes,
 * and no bits >= nfds are set (Tag 11). */
.balign 16
_la_leaf_pselect6:
    bnez    $a3, .Lla_psel_c_go     /* ue == 0 */
    beqz    $a1, 10f
    bnez    $a2, .Lla_psel_c_go     /* both ur && uw non-NULL -> C */
    b       11f
10:
    beqz    $a2, .Lla_psel_c_go     /* both ur && uw NULL -> C */
11:
    slli.w  $t0, $a0, 0             /* nfds */
    addi.d  $t2, $t0, -1
    li.w    $t0, 128
    bgeu    $t2, $t0, .Lla_psel_c_go /* require 1 <= nfds <= 128 */
    or      $t2, $a1, $a2           /* ptr = sole non-NULL (ur or uw) */
    andi    $t0, $t2, 7             /* 8-byte aligned ptr */
    bnez    $t0, .Lla_psel_c_go
    li.w    $t0, 4096
    bltu    $t2, $t0, .Lla_psel_c_go
    srli.d  $t0, $t2, 13
    addi.d  $t0, $t0, 1
    srli.d  $t0, $t0, 25
    bnez    $t0, .Lla_psel_c_go     /* ptr >= 0x3FFFFFE000 */
    andi    $t0, $t2, 4095
    li.w    $t2, 4080
    bltu    $t2, $t0, .Lla_psel_c_go /* ensure [ptr, ptr+16) stays in one page */
    beqz    $a4, 1f
    andi    $t0, $a4, 7
    bnez    $t0, .Lla_psel_c_go
    li.w    $t0, 4096
    bltu    $a4, $t0, .Lla_psel_c_go
    srli.d  $t0, $a4, 13
    addi.d  $t0, $t0, 1
    srli.d  $t0, $t0, 25
    bnez    $t0, .Lla_psel_c_go
    andi    $t0, $a4, 4095
    bltu    $t2, $t0, .Lla_psel_c_go
1:
    beqz    $a5, 2f
    andi    $t0, $a5, 7
    bnez    $t0, .Lla_psel_c_go
    li.w    $t0, 4096
    bltu    $a5, $t0, .Lla_psel_c_go
    srli.d  $t0, $a5, 13
    addi.d  $t0, $t0, 1
    srli.d  $t0, $t0, 25
    bnez    $t0, .Lla_psel_c_go
    andi    $t0, $a5, 4095
    bltu    $t2, $t0, .Lla_psel_c_go
2:
    ld.d    $t2, $t1, 64            /* cur->fdt */
    beqz    $t2, .Lla_psel_c_go

    /* Allocate 48B frame (total 80B below kernel_sp; orig $t0..$t2 @ 48..64($sp)) */
    addi.d  $sp, $sp, -48
    csrrd   $t0, CSR_ERA
    st.d    $t0, $sp, 0
    csrrd   $t0, CSR_PRMD
    st.d    $t0, $sp, 8
    move    $t0, $zero
    csrwr   $t0, CSR_SAVE0
    st.d    $t0, $sp, 16            /* user_sp */
    st.d    $t3, $sp, 24
    st.d    $t4, $sp, 32
    st.d    $t5, $sp, 40
    move    $t3, $t2                /* $t3 = fdt */

    la.local $t0, .Lla_psel_efault
    la.local $t1, g_uaccess_fixup_pc
    st.d    $t0, $t1, 0

    beqz    $a5, 3f
    ld.d    $t0, $a5, 0             /* sigarg.ss_ptr */
    bnez    $t0, .Lla_psel_c_bail_disarm
    ld.d    $t0, $a5, 8             /* touch sigarg.ss_len for fault parity */
3:
    beqz    $a4, 4f
    ld.d    $t0, $a4, 0             /* ts.tv_sec */
    blt     $t0, $zero, .Lla_psel_c_bail_disarm
    ld.d    $t0, $a4, 8             /* ts.tv_nsec */
    li.w    $t4, 1000000000
    bgeu    $t0, $t4, .Lla_psel_c_bail_disarm
4:
    or      $t2, $a1, $a2           /* ptr = sole non-NULL (ur or uw) */
    ld.d    $t4, $t2, 0             /* w0 */
    slli.w  $t0, $a0, 0             /* nfds (1..128) */
    li.w    $t5, 64
    bltu    $t5, $t0, 5f            /* nfds > 64? */
    move    $t5, $zero              /* rw1 = 0 */
    li.w    $t2, 64
    sub.d   $t2, $t2, $t0           /* 64 - nfds (0..63) */
    li.d    $t0, -1
    srl.d   $t0, $t0, $t2           /* tm0 */
    and     $t4, $t4, $t0           /* rw0 = w0 & tm0 */
    b       6f
5:
    ld.d    $t5, $t2, 8             /* w1 */
    li.w    $t2, 128
    sub.d   $t2, $t2, $t0           /* 128 - nfds (0..63) */
    li.d    $t0, -1
    srl.d   $t0, $t0, $t2           /* tm1 */
    and     $t5, $t5, $t0           /* rw1 = w1 & tm1 */
6:
    or      $t0, $t4, $t5
    beqz    $t0, .Lla_psel_c_bail_disarm /* 0 ready fds -> C handles timeout/sleep */
    li.w    $t0, 8192
    add.d   $t0, $t3, $t0           /* &fdt->vnode_mask[0] */
    ld.d    $t1, $t0, 0             /* vm0 */
    ld.d    $t2, $t0, 8             /* vm1 */
    nor     $t1, $t1, $zero
    and     $t1, $t4, $t1
    nor     $t2, $t2, $zero
    and     $t2, $t5, $t2
    or      $t1, $t1, $t2
    bnez    $t1, .Lla_psel_c_bail_disarm /* non-vnode fd present -> C fallback */

    /* Clear any trailing bits in [nfds, mask_bytes*8) inside byte ptr[nfds >> 3]
     * while g_uaccess_fixup_pc is still armed (byte-exact parity with C). */
    slli.w  $t0, $a0, 0             /* nfds (1..128) */
    andi    $t1, $t0, 7             /* tail_bits = nfds & 7 */
    beqz    $t1, 7f
    srli.d  $t2, $t0, 3             /* byte_idx = mask_bytes - 1 */
    or      $t0, $a1, $a2
    add.d   $t0, $t0, $t2           /* &ptr[mask_bytes - 1] */
    ld.bu   $t2, $t0, 0             /* orig_byte */
    li.w    $t3, 1
    sll.d   $t3, $t3, $t1
    addi.d  $t3, $t3, -1            /* (1 << tail_bits) - 1 */
    and     $t1, $t2, $t3           /* masked_byte */
    beq     $t1, $t2, 7f
    st.b    $t1, $t0, 0
7:
    la.local $t1, g_uaccess_fixup_pc
    st.d    $zero, $t1, 0           /* disarm g_uaccess_fixup_pc */

    /* Pure LA64 128-bit SWAR popcount($t4) + popcount($t5) */
    la.local $t3, _la_swar_consts
    ld.d    $t0, $t3, 0             /* 0x5555555555555555 */
    srli.d  $t1, $t4, 1
    and     $t1, $t1, $t0
    sub.d   $t4, $t4, $t1
    srli.d  $t2, $t5, 1
    and     $t2, $t2, $t0
    sub.d   $t5, $t5, $t2

    ld.d    $t0, $t3, 8             /* 0x3333333333333333 */
    srli.d  $t1, $t4, 2
    and     $t4, $t4, $t0
    and     $t1, $t1, $t0
    add.d   $t4, $t4, $t1
    srli.d  $t2, $t5, 2
    and     $t5, $t5, $t0
    and     $t2, $t2, $t0
    add.d   $t5, $t5, $t2

    ld.d    $t0, $t3, 16            /* 0x0F0F0F0F0F0F0F0F */
    srli.d  $t1, $t4, 4
    add.d   $t4, $t4, $t1
    and     $t4, $t4, $t0
    srli.d  $t2, $t5, 4
    add.d   $t5, $t5, $t2
    and     $t5, $t5, $t0
    add.d   $t4, $t4, $t5           /* each byte <= 16, total sum <= 128 */

    ld.d    $t0, $t3, 24            /* 0x0101010101010101 */
    mul.d   $t4, $t4, $t0
    srli.d  $a0, $t4, 56
    b       .Lla_psel_ret

.Lla_psel_efault:
    la.local $t1, g_uaccess_fixup_pc
    st.d    $zero, $t1, 0
    li.d    $a0, -14
.Lla_psel_ret:
    ld.d    $t0, $sp, 0
    addi.d  $t0, $t0, 4
    csrwr   $t0, CSR_ERA
    ld.d    $t0, $sp, 8
    csrrd   $t1, CSR_PRMD
    beq     $t0, $t1, 1f
    csrwr   $t0, CSR_PRMD
1:
    addi.d  $t0, $sp, 80
    csrwr   $t0, CSR_SAVE0
    ld.d    $t3, $sp, 24
    ld.d    $t4, $sp, 32
    ld.d    $t5, $sp, 40
    ld.d    $t0, $sp, 48
    ld.d    $t1, $sp, 56
    ld.d    $t2, $sp, 64
    ld.d    $sp, $sp, 16
    ertn

.Lla_psel_c_bail_disarm:
    la.local $t1, g_uaccess_fixup_pc
    st.d    $zero, $t1, 0
.Lla_psel_c_bail:
    ld.d    $t0, $sp, 0
    csrrd   $t1, CSR_ERA
    beq     $t0, $t1, 1f
    csrwr   $t0, CSR_ERA
1:
    ld.d    $t0, $sp, 8
    csrrd   $t1, CSR_PRMD
    beq     $t0, $t1, 2f
    csrwr   $t0, CSR_PRMD
2:
    ld.d    $t0, $sp, 16
    csrwr   $t0, CSR_SAVE0
    ld.d    $t3, $sp, 24
    ld.d    $t4, $sp, 32
    ld.d    $t5, $sp, 40
    addi.d  $sp, $sp, 48
.Lla_psel_c_go:
    b       _la_fast_c_go

.balign 8
_la_swar_consts:
    .dword  0x5555555555555555
    .dword  0x3333333333333333
    .dword  0x0F0F0F0F0F0F0F0F
    .dword  0x0101010101010101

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
    li.d    $t2, 64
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

    srli.d  $t3, $a2, 9
    beqz    $t3, .L_uac_lasx_128_chk
    slli.d  $t3, $t3, 9
    add.d   $t5, $a0, $t3
    andi    $a2, $a2, 511
.L_uac_lasx_512:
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
    xvld    $xr0, $a1, 256
    xvst    $xr0, $a0, 256
    xvld    $xr0, $a1, 288
    xvst    $xr0, $a0, 288
    xvld    $xr0, $a1, 320
    xvst    $xr0, $a0, 320
    xvld    $xr0, $a1, 352
    xvst    $xr0, $a0, 352
    xvld    $xr0, $a1, 384
    xvst    $xr0, $a0, 384
    xvld    $xr0, $a1, 416
    xvst    $xr0, $a0, 416
    xvld    $xr0, $a1, 448
    xvst    $xr0, $a0, 448
    xvld    $xr0, $a1, 480
    xvst    $xr0, $a0, 480
    addi.d  $a1, $a1, 512
    addi.d  $a0, $a0, 512
    bne     $a0, $t5, .L_uac_lasx_512
    beqz    $a2, .L_uac_lasx_done

.L_uac_lasx_128_chk:
    srli.d  $t3, $a2, 7
    beqz    $t3, .L_uac_lasx_32_chk
    slli.d  $t3, $t3, 7
    add.d   $t5, $a0, $t3
    andi    $a2, $a2, 127
.L_uac_lasx_128:
    xvld    $xr0, $a1,   0
    xvst    $xr0, $a0,   0
    xvld    $xr0, $a1,  32
    xvst    $xr0, $a0,  32
    xvld    $xr0, $a1,  64
    xvst    $xr0, $a0,  64
    xvld    $xr0, $a1,  96
    xvst    $xr0, $a0,  96
    addi.d  $a1, $a1, 128
    addi.d  $a0, $a0, 128
    bne     $a0, $t5, .L_uac_lasx_128
    beqz    $a2, .L_uac_lasx_done

.L_uac_lasx_32_chk:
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
 * void *arch_fast_memset(void *dst, int c, size_t n)
 * 256-bit LASX accelerated memset (called when n >= 256).
 */
.balign 64
.global arch_fast_memset
arch_fast_memset:
    move    $a3, $a0                /* Save original dst for return */
    andi    $a1, $a1, 0xff
    la.local $t0, g_la_has_lasx
    ld.wu   $t0, $t0, 0
    beqz    $t0, .L_fms_scalar
    addi.d  $sp, $sp, -48
    csrrd   $t6, CSR_EUEN
    st.d    $t6, $sp, 32
    ori     $t7, $t6, 0x7
    csrwr   $t7, CSR_EUEN
    xvst    $xr0, $sp, 0
    xvreplgr2vr.b $xr0, $a1

    srli.d  $t3, $a2, 8
    beqz    $t3, .L_fms_lasx_32_chk
    slli.d  $t3, $t3, 8
    add.d   $t5, $a0, $t3
    andi    $a2, $a2, 255
.L_fms_lasx_256:
    xvst    $xr0, $a0,   0
    xvst    $xr0, $a0,  32
    xvst    $xr0, $a0,  64
    xvst    $xr0, $a0,  96
    xvst    $xr0, $a0, 128
    xvst    $xr0, $a0, 160
    xvst    $xr0, $a0, 192
    xvst    $xr0, $a0, 224
    addi.d  $a0, $a0, 256
    bne     $a0, $t5, .L_fms_lasx_256

.L_fms_lasx_32_chk:
    srli.d  $t3, $a2, 5
    beqz    $t3, .L_fms_lasx_done
    slli.d  $t3, $t3, 5
    add.d   $t5, $a0, $t3
    andi    $a2, $a2, 31
.L_fms_lasx_32:
    xvst    $xr0, $a0, 0
    addi.d  $a0, $a0, 32
    bne     $a0, $t5, .L_fms_lasx_32

.L_fms_lasx_done:
    xvld    $xr0, $sp, 0
    ld.d    $t6, $sp, 32
    csrwr   $t6, CSR_EUEN
    addi.d  $sp, $sp, 48
    beqz    $a2, .L_fms_ret
.L_fms_scalar:
    li.d    $t3, 8
    bltu    $a2, $t3, .L_fms_tail_1
    slli.d  $t4, $a1, 8
    or      $t4, $a1, $t4
    slli.d  $t5, $t4, 16
    or      $t4, $t4, $t5
    slli.d  $t5, $t4, 32
    or      $t4, $t4, $t5
.L_fms_tail_8:
    st.d    $t4, $a0, 0
    addi.d  $a0, $a0, 8
    addi.d  $a2, $a2, -8
    bgeu    $a2, $t3, .L_fms_tail_8
.L_fms_tail_1:
    beqz    $a2, .L_fms_ret
    st.b    $a1, $a0, 0
    addi.d  $a0, $a0, 1
    addi.d  $a2, $a2, -1
    bnez    $a2, .L_fms_tail_1
.L_fms_ret:
    move    $a0, $a3
    jr      $ra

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
    /* dir_path includes trailing '/' (dir_len >= 1).
     * Ensure [usrc, usrc + dir_len) stays within one 4 KiB page. */
    andi    $t2, $a0, 4095
    add.d   $t2, $t2, $a2
    li.w    $t3, 4096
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
    beqz    $a2, .L_umdl_leaf_prep
.L_umdl_cmp1_loop:
    ld.bu   $t2, $a0, 0
    ld.bu   $t3, $a1, 0
    bne     $t2, $t3, .L_umdl_miss
    addi.d  $a0, $a0, 1
    addi.d  $a1, $a1, 1
    addi.d  $a2, $a2, -1
    bnez    $a2, .L_umdl_cmp1_loop

.L_umdl_leaf_prep:
    /* SWAR 1..8B leaf fast path when [$a0, $a0 + 8] stays in one 4 KiB page */
    andi    $t2, $a0, 4095
    li.w    $t3, 4087
    bltu    $t3, $t2, .L_umdl_leaf_slow
    ld.d    $t2, $a0, 0
    li.w    $t4, 0x01010101
    slli.d  $t5, $t4, 32
    or      $t4, $t4, $t5           /* 0x0101010101010101 */
    slli.d  $t5, $t4, 7             /* 0x8080808080808080 */
    sub.d   $t6, $t2, $t4
    nor     $t3, $t2, $zero
    and     $t6, $t6, $t3
    and     $t6, $t6, $t5           /* zero_mask */
    bnez    $t6, 1f
    ld.bu   $t3, $a0, 8
    bnez    $t3, .L_umdl_leaf_slow  /* leaf len > 8 -> slow byte loop */
    li.w    $a5, 8                  /* nlen = 8, w0 = $t2 */
    b       2f
1:
    sub.d   $t3, $zero, $t6
    and     $t3, $t6, $t3           /* lsb */
    srli.d  $t3, $t3, 7
    addi.d  $t3, $t3, -1            /* mask = (lsb >> 7) - 1 */
    beqz    $t3, .L_umdl_miss       /* empty leaf */
    and     $t2, $t2, $t3           /* w0 = raw8 & mask */
    and     $a5, $t3, $t4
    mul.d   $a5, $a5, $t4
    srli.d  $a5, $a5, 56            /* nlen (1..7) */
2:
    /* Reject '/' in leaf */
    li.w    $t6, 0x2F
    mul.d   $t6, $t4, $t6
    xor     $t6, $t2, $t6
    sub.d   $t3, $t6, $t4
    nor     $t6, $t6, $zero
    and     $t3, $t3, $t6
    and     $t3, $t3, $t5
    bnez    $t3, .L_umdl_miss
    st.d    $zero, $t8, 0           /* disarm fixup */
    st.d    $t2, $a3, 0             /* store zero-padded leaf_out[0..7] */
    st.b    $zero, $a3, 8           /* NUL-terminate if nlen == 8 */
    srli.d  $t4, $t2, 32
    xor     $t4, $t2, $t4
    li.w    $t3, 0x27D4EB2D
    mul.d   $t4, $t4, $t3
    srli.d  $t4, $t4, 20
    srli.d  $t3, $t4, 8
    xor     $t4, $t4, $t3
    st.w    $t4, $a4, 0
    move    $a0, $a5
    jr      $ra

.L_umdl_leaf_slow:
    move    $t0, $a3                /* save base leaf_out for <=8B tmpfs_hash_w0 */
    li.w    $t3, 47                 /* '/' */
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
    st.d    $zero, $t8, 0
    li.w    $t2, 8
    bltu    $t2, $a5, 3f
    ld.d    $t2, $t0, 0             /* page-straddling <=8B leaf: use tmpfs_hash_w0 */
    srli.d  $t4, $t2, 32
    xor     $t4, $t2, $t4
    li.w    $t3, 0x27D4EB2D
    mul.d   $t4, $t4, $t3
    srli.d  $t4, $t4, 20
    srli.d  $t3, $t4, 8
    xor     $t4, $t4, $t3
3:
    st.w    $t4, $a4, 0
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
    la.local $t8, g_uaccess_fixup_pc
    la.local $t0, g_la_has_lasx
    ld.wu   $t0, $t0, 0
    beqz    $t0, .L_sfw_scalar

    /* 256-bit LASX rt_sigframe writer (~50 insns vs ~108 scalar) */
    addi.d  $sp, $sp, -48
    csrrd   $t6, CSR_EUEN
    st.d    $t6, $sp, 32
    ori     $t7, $t6, 0x7
    csrwr   $t7, CSR_EUEN
    xvst    $xr0, $sp, 0
    la.local $t0, .L_sfw_lasx_fault
    st.d    $t0, $t8, 0

    /* Zero siginfo[32..127], uc_flags/uc_link[128..143] (+144..159 overwritten below),
     * and uc_sigmask[1..15]/_mcontext_pad[176..303] */
    xvxor.v $xr0, $xr0, $xr0
    xvst    $xr0, $a0,  32
    xvst    $xr0, $a0,  64
    xvst    $xr0, $a0,  96
    xvst    $xr0, $a0, 128
    xvst    $xr0, $a0, 176
    xvst    $xr0, $a0, 208
    xvst    $xr0, $a0, 240
    xvst    $xr0, $a0, 272

    /* meta[0..3] -> +0..+31, meta[4..7] -> +144..+175 */
    xvld    $xr0, $a2,   0
    xvst    $xr0, $a0,   0
    xvld    $xr0, $a2,  32
    xvst    $xr0, $a0, 144

    /* tf->regs[0..31] -> uc.mc_gregs[0..31] @ +312..+567 */
    xvld    $xr0, $a1,   0
    xvst    $xr0, $a0, 312
    xvld    $xr0, $a1,  32
    xvst    $xr0, $a0, 344
    xvld    $xr0, $a1,  64
    xvst    $xr0, $a0, 376
    xvld    $xr0, $a1,  96
    xvst    $xr0, $a0, 408
    xvld    $xr0, $a1, 128
    xvst    $xr0, $a0, 440
    xvld    $xr0, $a1, 160
    xvst    $xr0, $a0, 472
    xvld    $xr0, $a1, 192
    xvst    $xr0, $a0, 504
    xvld    $xr0, $a1, 224
    xvst    $xr0, $a0, 536

    /* Scalar fields: era, mc_gregs[0]=0, mc_flags=0, magic, saved_status */
    ld.d    $t2, $a1, (32*8)        /* tf->era */
    st.d    $t2, $a0, 304
    st.d    $zero, $a0, 312         /* mc_gregs[0] = 0 */
    st.d    $zero, $a0, 568         /* mc_flags | _mc_pad */
    ld.d    $t2, $a2, 64            /* SIGFRAME_MAGIC */
    st.d    $t2, $a0, 576
    ld.d    $t2, $a1, (33*8)        /* tf->prmd */
    st.d    $t2, $a0, 584

    st.d    $zero, $t8, 0
    xvld    $xr0, $sp, 0
    ld.d    $t6, $sp, 32
    csrwr   $t6, CSR_EUEN
    addi.d  $sp, $sp, 48
    move    $a0, $zero
    jr      $ra

.L_sfw_lasx_fault:
    xvld    $xr0, $sp, 0
    ld.d    $t6, $sp, 32
    csrwr   $t6, CSR_EUEN
    addi.d  $sp, $sp, 48
    la.local $t8, g_uaccess_fixup_pc
    st.d    $zero, $t8, 0
    li.d    $a0, -14
    jr      $ra

.L_sfw_scalar:
    la.local $t0, .L_sfw_fault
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
    ld.d    $t2, $a0, 304
    st.d    $t2, $a1, (32*8)        /* tf->era */

    la.local $t0, g_la_has_lasx
    ld.wu   $t0, $t0, 0
    beqz    $t0, .L_sfr_scalar

    /* 256-bit LASX rt_sigframe reader (~42 insns vs ~82 scalar) */
    addi.d  $sp, $sp, -48
    csrrd   $t6, CSR_EUEN
    st.d    $t6, $sp, 32
    ori     $t7, $t6, 0x7
    csrwr   $t7, CSR_EUEN
    xvst    $xr0, $sp, 0
    la.local $t0, .L_sfr_lasx_fault
    st.d    $t0, $t8, 0

    xvld    $xr0, $a0, 144          /* out_hdr[0..3] = uc_stack_{sp,flags,size}, sigmask[0] */
    xvst    $xr0, $a2,   0

    xvld    $xr0, $a0, 312          /* uc.mc_gregs[0..31] -> tf->regs[0..31] */
    xvst    $xr0, $a1,   0
    xvld    $xr0, $a0, 344
    xvst    $xr0, $a1,  32
    xvld    $xr0, $a0, 376
    xvst    $xr0, $a1,  64
    xvld    $xr0, $a0, 408
    xvst    $xr0, $a1,  96
    xvld    $xr0, $a0, 440
    xvst    $xr0, $a1, 128
    xvld    $xr0, $a0, 472
    xvst    $xr0, $a1, 160
    xvld    $xr0, $a0, 504
    xvst    $xr0, $a1, 192
    xvld    $xr0, $a0, 536
    xvst    $xr0, $a1, 224
    st.d    $zero, $a1, 0           /* tf->regs[0] = 0 */

    st.d    $zero, $t8, 0
    xvld    $xr0, $sp, 0
    ld.d    $t6, $sp, 32
    csrwr   $t6, CSR_EUEN
    addi.d  $sp, $sp, 48
    move    $a0, $zero
    jr      $ra

.L_sfr_lasx_fault:
    xvld    $xr0, $sp, 0
    ld.d    $t6, $sp, 32
    csrwr   $t6, CSR_EUEN
    addi.d  $sp, $sp, 48
    la.local $t8, g_uaccess_fixup_pc
    st.d    $zero, $t8, 0
    li.d    $a0, -14
    jr      $ra

.L_sfr_scalar:
    ld.d    $t2, $a0, 144
    st.d    $t2, $a2,  0            /* out_hdr[0] = uc_stack_sp */
    ld.d    $t2, $a0, 152
    st.d    $t2, $a2,  8            /* out_hdr[1] = uc_stack_flags */
    ld.d    $t2, $a0, 160
    st.d    $t2, $a2, 16            /* out_hdr[2] = uc_stack_size */
    ld.d    $t2, $a0, 168
    st.d    $t2, $a2, 24            /* out_hdr[3] = uc_sigmask[0] */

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

/*
 * Fast single-byte / 32-bit user memory access helpers (pipe, AT_EMPTY_PATH, etc.)
 * Caller validates user pointer bounds [PAGE_SIZE, USER_VA_MAX).
 */
.balign 16
.global arch_uaccess_read_u8
arch_uaccess_read_u8:
    la.local $t0, .L_uac_tiny_fault
    la.local $t8, g_uaccess_fixup_pc
    st.d    $t0, $t8, 0
    ld.bu   $a0, $a0, 0
    st.d    $zero, $t8, 0
    jr      $ra

.balign 16
.global arch_uaccess_write_u8
arch_uaccess_write_u8:
    la.local $t0, .L_uac_tiny_fault
    la.local $t8, g_uaccess_fixup_pc
    st.d    $t0, $t8, 0
    st.b    $a1, $a0, 0
    st.d    $zero, $t8, 0
    move    $a0, $zero
    jr      $ra

.balign 16
.global arch_uaccess_read_u32
arch_uaccess_read_u32:
    la.local $t0, .L_uac_tiny_fault
    la.local $t8, g_uaccess_fixup_pc
    st.d    $t0, $t8, 0
    ld.wu   $t2, $a0, 0
    st.d    $zero, $t8, 0
    st.w    $t2, $a1, 0
    move    $a0, $zero
    jr      $ra

.balign 16
.global arch_uaccess_write_u32
arch_uaccess_write_u32:
    la.local $t0, .L_uac_tiny_fault
    la.local $t8, g_uaccess_fixup_pc
    st.d    $t0, $t8, 0
    st.w    $a1, $a0, 0
    st.d    $zero, $t8, 0
    move    $a0, $zero
    jr      $ra

.L_uac_tiny_fault:
    la.local $t8, g_uaccess_fixup_pc
    st.d    $zero, $t8, 0
    li.d    $a0, -14
    jr      $ra

/*
 * int arch_uaccess_copy_pages_to_user(void *udst, const paddr_t *ring,
 *                                     uint32_t head, uint32_t mask,
 *                                     uint32_t head_off, size_t len)
 * Multi-page direct-map -> user copy with a single LASX/EUEN + fixup setup.
 * Returns 0 on success, -14 (-EFAULT) on fault, -1 if scalar unaligned fallback needed.
 */
.balign 16
.global arch_uaccess_copy_pages_to_user
arch_uaccess_copy_pages_to_user:
    beqz    $a5, .L_uacp_ok_ret
    bstrpick.d $a3, $a3, 31, 0      /* zero-extend mask */
    and     $a2, $a2, $a3           /* head &= mask */
    andi    $a4, $a4, 4095          /* head_off &= 4095 */
    lu52i.d $a6, $zero, -0x700      /* KERNEL_VBASE = 0x9000000000000000 */
    la.local $a7, g_uaccess_fixup_pc

    li.w    $t0, 64
    bltu    $a5, $t0, .L_uacp_scalar_setup
    la.local $t0, g_la_has_lasx
    ld.wu   $t0, $t0, 0
    beqz    $t0, .L_uacp_scalar_setup

    /* Single LASX/EUEN + fixup setup for the entire multi-page transfer */
    addi.d  $sp, $sp, -48
    csrrd   $t6, CSR_EUEN
    st.d    $t6, $sp, 32
    ori     $t7, $t6, 0x7
    csrwr   $t7, CSR_EUEN
    xvst    $xr0, $sp, 0
    la.local $t0, .L_uacp_lasx_fault
    st.d    $t0, $a7, 0

.L_uacp_lasx_page:
    slli.d  $t0, $a2, 3
    add.d   $t0, $a1, $t0
    ld.d    $t0, $t0, 0             /* pa = ring[head] */
    or      $t0, $t0, $a6           /* pa_to_va(pa) */
    add.d   $t0, $t0, $a4           /* src = kva + off */
    li.w    $t1, 4096
    sub.d   $t1, $t1, $a4           /* chunk = 4096 - off */
    bgeu    $a5, $t1, 1f
    move    $t1, $a5
1:
    sub.d   $a5, $a5, $t1
    move    $a4, $zero
    addi.d  $a2, $a2, 1
    and     $a2, $a2, $a3

    srli.d  $t2, $t1, 9
    beqz    $t2, .L_uacp_lasx_128_chk
    slli.d  $t2, $t2, 9
    add.d   $t3, $a0, $t2
    andi    $t1, $t1, 511
.L_uacp_lasx_512:
    xvld    $xr0, $t0,   0
    xvst    $xr0, $a0,   0
    xvld    $xr0, $t0,  32
    xvst    $xr0, $a0,  32
    xvld    $xr0, $t0,  64
    xvst    $xr0, $a0,  64
    xvld    $xr0, $t0,  96
    xvst    $xr0, $a0,  96
    xvld    $xr0, $t0, 128
    xvst    $xr0, $a0, 128
    xvld    $xr0, $t0, 160
    xvst    $xr0, $a0, 160
    xvld    $xr0, $t0, 192
    xvst    $xr0, $a0, 192
    xvld    $xr0, $t0, 224
    xvst    $xr0, $a0, 224
    xvld    $xr0, $t0, 256
    xvst    $xr0, $a0, 256
    xvld    $xr0, $t0, 288
    xvst    $xr0, $a0, 288
    xvld    $xr0, $t0, 320
    xvst    $xr0, $a0, 320
    xvld    $xr0, $t0, 352
    xvst    $xr0, $a0, 352
    xvld    $xr0, $t0, 384
    xvst    $xr0, $a0, 384
    xvld    $xr0, $t0, 416
    xvst    $xr0, $a0, 416
    xvld    $xr0, $t0, 448
    xvst    $xr0, $a0, 448
    xvld    $xr0, $t0, 480
    xvst    $xr0, $a0, 480
    addi.d  $t0, $t0, 512
    addi.d  $a0, $a0, 512
    bne     $a0, $t3, .L_uacp_lasx_512
    beqz    $t1, .L_uacp_lasx_next

.L_uacp_lasx_128_chk:
    srli.d  $t2, $t1, 7
    beqz    $t2, .L_uacp_lasx_32_chk
    slli.d  $t2, $t2, 7
    add.d   $t3, $a0, $t2
    andi    $t1, $t1, 127
.L_uacp_lasx_128:
    xvld    $xr0, $t0,   0
    xvst    $xr0, $a0,   0
    xvld    $xr0, $t0,  32
    xvst    $xr0, $a0,  32
    xvld    $xr0, $t0,  64
    xvst    $xr0, $a0,  64
    xvld    $xr0, $t0,  96
    xvst    $xr0, $a0,  96
    addi.d  $t0, $t0, 128
    addi.d  $a0, $a0, 128
    bne     $a0, $t3, .L_uacp_lasx_128
    beqz    $t1, .L_uacp_lasx_next

.L_uacp_lasx_32_chk:
    srli.d  $t2, $t1, 5
    beqz    $t2, .L_uacp_lasx_tail
    slli.d  $t2, $t2, 5
    add.d   $t3, $a0, $t2
    andi    $t1, $t1, 31
.L_uacp_lasx_32:
    xvld    $xr0, $t0, 0
    xvst    $xr0, $a0, 0
    addi.d  $t0, $t0, 32
    addi.d  $a0, $a0, 32
    bne     $a0, $t3, .L_uacp_lasx_32

.L_uacp_lasx_tail:
    beqz    $t1, .L_uacp_lasx_next
    or      $t2, $a0, $t0
    andi    $t2, $t2, 7
    bnez    $t2, .L_uacp_lasx_byte
    srli.d  $t2, $t1, 3
    beqz    $t2, .L_uacp_lasx_byte
    slli.d  $t2, $t2, 3
    add.d   $t3, $a0, $t2
    andi    $t1, $t1, 7
.L_uacp_lasx_8:
    ld.d    $t4, $t0, 0
    st.d    $t4, $a0, 0
    addi.d  $t0, $t0, 8
    addi.d  $a0, $a0, 8
    bne     $a0, $t3, .L_uacp_lasx_8
    beqz    $t1, .L_uacp_lasx_next
.L_uacp_lasx_byte:
    add.d   $t3, $a0, $t1
.L_uacp_lasx_1:
    ld.bu   $t4, $t0, 0
    st.b    $t4, $a0, 0
    addi.d  $t0, $t0, 1
    addi.d  $a0, $a0, 1
    bne     $a0, $t3, .L_uacp_lasx_1

.L_uacp_lasx_next:
    bnez    $a5, .L_uacp_lasx_page
    st.d    $zero, $a7, 0           /* disarm g_uaccess_fixup_pc */
    xvld    $xr0, $sp, 0
    ld.d    $t6, $sp, 32
    csrwr   $t6, CSR_EUEN
    addi.d  $sp, $sp, 48
    move    $a0, $zero
    jr      $ra

.L_uacp_lasx_fault:
    xvld    $xr0, $sp, 0
    ld.d    $t6, $sp, 32
    csrwr   $t6, CSR_EUEN
    addi.d  $sp, $sp, 48
    la.local $a7, g_uaccess_fixup_pc
    st.d    $zero, $a7, 0
    li.d    $a0, -14
    jr      $ra

.L_uacp_scalar_setup:
    or      $t0, $a0, $a4
    andi    $t0, $t0, 7
    beqz    $t0, 1f
    li.w    $t0, 64
    bgeu    $a5, $t0, .L_uacp_fallback_ret
1:
    la.local $t0, .L_uacp_scalar_fault
    st.d    $t0, $a7, 0

.L_uacp_sc_page:
    slli.d  $t0, $a2, 3
    add.d   $t0, $a1, $t0
    ld.d    $t0, $t0, 0
    or      $t0, $t0, $a6
    add.d   $t0, $t0, $a4
    li.w    $t1, 4096
    sub.d   $t1, $t1, $a4
    bgeu    $a5, $t1, 2f
    move    $t1, $a5
2:
    sub.d   $a5, $a5, $t1
    move    $a4, $zero
    addi.d  $a2, $a2, 1
    and     $a2, $a2, $a3

    or      $t2, $a0, $t0
    andi    $t2, $t2, 7
    bnez    $t2, .L_uacp_sc_1_chk
    srli.d  $t2, $t1, 6
    beqz    $t2, .L_uacp_sc_8_chk
    slli.d  $t2, $t2, 6
    add.d   $t3, $a0, $t2
    andi    $t1, $t1, 63
.L_uacp_sc_64:
    ld.d    $t4, $t0,  0
    st.d    $t4, $a0,  0
    ld.d    $t4, $t0,  8
    st.d    $t4, $a0,  8
    ld.d    $t4, $t0, 16
    st.d    $t4, $a0, 16
    ld.d    $t4, $t0, 24
    st.d    $t4, $a0, 24
    ld.d    $t4, $t0, 32
    st.d    $t4, $a0, 32
    ld.d    $t4, $t0, 40
    st.d    $t4, $a0, 40
    ld.d    $t4, $t0, 48
    st.d    $t4, $a0, 48
    ld.d    $t4, $t0, 56
    st.d    $t4, $a0, 56
    addi.d  $t0, $t0, 64
    addi.d  $a0, $a0, 64
    bne     $a0, $t3, .L_uacp_sc_64
.L_uacp_sc_8_chk:
    srli.d  $t2, $t1, 3
    beqz    $t2, .L_uacp_sc_1_chk
    slli.d  $t2, $t2, 3
    add.d   $t3, $a0, $t2
    andi    $t1, $t1, 7
.L_uacp_sc_8:
    ld.d    $t4, $t0, 0
    st.d    $t4, $a0, 0
    addi.d  $t0, $t0, 8
    addi.d  $a0, $a0, 8
    bne     $a0, $t3, .L_uacp_sc_8
.L_uacp_sc_1_chk:
    beqz    $t1, .L_uacp_sc_next
    add.d   $t3, $a0, $t1
.L_uacp_sc_1:
    ld.bu   $t4, $t0, 0
    st.b    $t4, $a0, 0
    addi.d  $t0, $t0, 1
    addi.d  $a0, $a0, 1
    bne     $a0, $t3, .L_uacp_sc_1
.L_uacp_sc_next:
    bnez    $a5, .L_uacp_sc_page
    st.d    $zero, $a7, 0
.L_uacp_ok_ret:
    move    $a0, $zero
    jr      $ra

.L_uacp_fallback_ret:
    li.d    $a0, -1
    jr      $ra

.L_uacp_scalar_fault:
    la.local $a7, g_uaccess_fixup_pc
    st.d    $zero, $a7, 0
    li.d    $a0, -14
    jr      $ra
