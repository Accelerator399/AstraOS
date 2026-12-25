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

    addi    t2, t0, -2
    bgtz    t2, _rv_fast_tag3plus   /* tag 3..8 (sigaction, sigprocmask, unlinkat, openat, sigreturn, kill) */
    bnez    t2, _rv_fast_c_go       /* tag 1 -> C fast path */
    /* Tag 2: fd0 vnode/pipe syscalls; bail cheaply if fd is socket/epoll/etc. */
    li      t2, 512                 /* MAX_FD */
    bgeu    a0, t2, _rv_fast_bail
    ld      t2, 64(t1)              /* cur->fdt */
    beqz    t2, _rv_fast_bail
    slli    t0, a0, 4               /* sizeof(fd_entry_t) == 16; keep t1 = cur */
    add     t2, t2, t0
    ld      t2, 0(t2)               /* fdt->entries[a0].file */
    beqz    t2, _rv_fast_bail
    lwu     t0, 0(t2)               /* file->type: FILE_TYPE_VNODE (0) or FILE_TYPE_PIPE (1) */
    beqz    t0, 1f
    addi    t0, t0, -1
    bnez    t0, _rv_fast_bail
    j       _rv_fast_pipe           /* PIPE -> direct pipe_read_fast / pipe_write_fast */
1:
    ld      t0, 24(t2)              /* file->vn */
    beqz    t0, _rv_fast_c_go
    addi    t1, a7, -57             /* SYS_close */
    beqz    t1, _rv_leaf_close
    addi    t1, a7, -80             /* SYS_fstat */
    bnez    t1, 2f
    j       _rv_leaf_fstat
2:
    lbu     t1, 76(t0)              /* vn->fast_dev: 0=normal, 1=/dev/null, 2=/dev/zero */
    bnez    t1, _rv_leaf_fastdev
    addi    t1, a7, -62             /* SYS_lseek */
    beqz    t1, _rv_leaf_lseek
    addi    t1, a7, -63             /* SYS_read */
    beqz    t1, _rv_leaf_ext4_rw
    addi    t1, a7, -64             /* SYS_write */
    beqz    t1, _rv_leaf_ext4_or_tmpfs_write
    addi    t1, a7, -67             /* SYS_pread64 */
    beqz    t1, _rv_leaf_ext4_rw
    addi    t1, a7, -68             /* SYS_pwrite64 */
    beqz    t1, _rv_leaf_ext4_rw
    j       _rv_fast_c_go

/* Pure-asm leaf fast path for SYS_lseek(fd, off, whence) on regular files (SEEK_SET / SEEK_CUR) */
_rv_leaf_lseek:
    lwu     t1, 8(t0)               /* vn->mode */
    srli    t1, t1, 12
    addi    t1, t1, -8              /* S_ISREG */
    bnez    t1, _rv_fast_c_go
    beqz    a2, 1f                  /* SEEK_SET (0) */
    addi    t1, a2, -1              /* SEEK_CUR (1) */
    bnez    t1, _rv_fast_c_go
    ld      t1, 16(t2)              /* f->offset */
    add     t1, t1, a1
    bltz    t1, _rv_fast_c_go
    sd      t1, 16(t2)
    mv      a0, t1
    j       _rv_leaf_ret_fast
1:
    bltz    a1, _rv_fast_c_go
    sd      a1, 16(t2)
    mv      a0, a1
    j       _rv_leaf_ret_fast

_rv_leaf_ext4_or_tmpfs_write:
    ld      t1, 80(t0)              /* vn->ops */
    sd      t3, 24(sp)              /* borrow spare slot in 32B frame */
    la      t3, g_ext4_vnode_ops
    beq     t1, t3, 1f
    ld      t3, 24(sp)
    j       _rv_leaf_tmpfs_write
1:
    ld      t3, 24(sp)
    /* fall through to _rv_leaf_ext4_rw */

/* Pure-asm lean inline-copy leaf fast path for cached single-block Ext4 read/write/pread64/pwrite64.
 * Covers 64B-multiple, 8B-aligned transfers (all iozone 1 KiB / 4 KiB records) with minimal 80B frame
 * and zero arch_uaccess_copy call overhead.
 * Inputs: t2 = file_t *f, t0 = vnode_t *vn, a7 in {63, 64, 67, 68}. */
.balign 16
_rv_leaf_ext4_rw:
    ld      t1, 80(t0)              /* vn->ops == &g_ext4_vnode_ops */
    la      t0, g_ext4_vnode_ops
    bne     t1, t0, _rv_fast_c_go
    ld      t0, 24(t2)              /* reload vn */
    lwu     t1, 8(t0)               /* vn->mode: S_ISREG */
    srli    t1, t1, 12
    addi    t1, t1, -8
    bnez    t1, _rv_fast_c_go
    lwu     t1, 116(t0)             /* vn->shared_map_pages == 0 */
    bnez    t1, _rv_fast_c_go
    lbu     t1, 121(t0)             /* vn->ro_cached == 0 */
    bnez    t1, _rv_fast_c_go
    la      t1, g_inotify_active
    lwu     t1, 0(t1)
    bnez    t1, _rv_fast_c_go
    /* Validate len: 64 <= a2 <= 4096 and (a2 & 63) == 0 */
    beqz    a2, _rv_fast_c_go
    andi    t1, a2, 63
    bnez    t1, _rv_fast_c_go
    li      t1, 4096
    bgtu    a2, t1, _rv_fast_c_go
    /* Validate ubuf: 8B-aligned and 4096 <= a1 < 0x3FFFFFE000 */
    andi    t1, a1, 7
    bnez    t1, _rv_fast_c_go
    li      t1, 4096
    bltu    a1, t1, _rv_fast_c_go
    srli    t1, a1, 13
    addi    t1, t1, 1
    srli    t1, t1, 25
    bnez    t1, _rv_fast_c_go
    /* Check f->flags according to read/write */
    lwu     t1, 4(t2)               /* f->flags */
    addi    t0, a7, -64
    beqz    t0, .Lrv_e4_chk_wr
    addi    t0, a7, -68
    beqz    t0, .Lrv_e4_chk_wr
    /* read / pread64: (flags & 3) != 1 && !(flags & O_PATH) */
    andi    t0, t1, 3
    addi    t0, t0, -1
    beqz    t0, _rv_fast_c_go
    li      t0, 0x200000
    and     t0, t1, t0
    bnez    t0, _rv_fast_c_go
    j       .Lrv_e4_flags_ok
.Lrv_e4_chk_wr:
    /* write / pwrite64: (flags & 3) != 0 && !(flags & (O_PATH | O_APPEND)) */
    andi    t0, t1, 3
    beqz    t0, _rv_fast_c_go
    li      t0, 0x200400
    and     t0, t1, t0
    bnez    t0, _rv_fast_c_go
.Lrv_e4_flags_ok:
    la      t0, g_rt_sec_valid
    lbu     t0, 0(t0)
    beqz    t0, _rv_fast_c_go

    /* Allocate minimal 80B frame (total 112B below kernel_sp; orig t0..t2 @ 80..96(sp)) */
    addi    sp, sp, -80
    sd      t3, 24(sp)
    sd      t4, 32(sp)
    sd      t5, 40(sp)
    sd      t6, 48(sp)
    sd      s0, 56(sp)
    sd      s1, 64(sp)
    sd      s2, 72(sp)

    mv      s0, t2                  /* s0 = f */
    ld      s1, 24(s0)              /* s1 = vn */
    ld      t2, 96(s1)              /* t2 = ed = vn->fs_data */
    beqz    t2, .Lrv_e4_bail

    /* Compute off into t1 */
    addi    t0, a7, -67
    beqz    t0, .Lrv_e4_use_a3
    addi    t0, a7, -68
    beqz    t0, .Lrv_e4_use_a3
    ld      t1, 16(s0)              /* f->offset */
    j       .Lrv_e4_off_ok
.Lrv_e4_use_a3:
    mv      t1, a3
.Lrv_e4_off_ok:
    bltz    t1, .Lrv_e4_bail
    /* boff = t1 & 4095; require (boff & 7) == 0 && boff + len <= 4096 */
    slli    t0, t1, 52
    srli    t0, t0, 52              /* t0 = boff */
    andi    t3, t0, 7
    bnez    t3, .Lrv_e4_bail
    add     t3, t0, a2
    li      t4, 4096
    bgtu    t3, t4, .Lrv_e4_bail

    /* For read/pread64: require off < vn->size && off + len <= vn->size */
    addi    t3, a7, -63
    beqz    t3, .Lrv_e4_chk_sz
    addi    t3, a7, -67
    beqz    t3, .Lrv_e4_chk_sz
    j       .Lrv_e4_sz_ok
.Lrv_e4_chk_sz:
    ld      t3, 40(s1)              /* vn->size */
    bge     t1, t3, .Lrv_e4_bail
    add     t4, t1, a2
    bgt     t4, t3, .Lrv_e4_bail
.Lrv_e4_sz_ok:
    /* Check ed->bc_gen == g_bcache_evict_gen and lookup b = ed->bc_ptrs[lblk] */
    la      t3, g_bcache_evict_gen
    ld      t3, 0(t3)
    ld      t4, 160(t2)             /* ed->bc_gen */
    bne     t3, t4, .Lrv_e4_bail
    srli    t3, t1, 12              /* lblk */
    lwu     t4, 168(t2)             /* ed->bc_cap */
    bgeu    t3, t4, .Lrv_e4_bail
    ld      t4, 176(t2)             /* ed->bc_ptrs */
    beqz    t4, .Lrv_e4_bail
    slli    t3, t3, 3
    add     t4, t4, t3
    ld      s2, 0(t4)               /* s2 = b */
    beqz    s2, .Lrv_e4_bail

    /* Check cached realtime second is still valid */
    rdtime  t3
    la      t4, g_rt_next_sec_ticks
    ld      t4, 0(t4)
    sub     t4, t4, t3
    blez    t4, .Lrv_e4_bail

    /* Compute kernel buffer pointer kptr = b->data + boff */
    ld      t4, 16(s2)              /* b->data */
    add     t4, t4, t0              /* t4 = kptr */

    /* Save sepc/sstatus/sscratch and zero sscratch so nested page faults act as kernel traps */
    csrr    t3, sepc
    sd      t3, 0(sp)
    csrr    t3, sstatus
    sd      t3, 8(sp)
    csrrw   t5, sscratch, zero
    sd      t5, 16(sp)              /* user_sp */

    /* Ensure SSTATUS_SUM (bit 18) is set */
    li      t5, 1
    slli    t5, t5, 18
    and     t6, t3, t5
    bnez    t6, 1f
    or      t3, t3, t5
    csrw    sstatus, t3
1:
    /* Select copy direction: t3 = dst, t4 = src */
    addi    t5, a7, -63
    beqz    t5, .Lrv_e4_dir_rd
    addi    t5, a7, -67
    beqz    t5, .Lrv_e4_dir_rd
    mv      t3, t4                  /* dst = kptr */
    mv      t4, a1                  /* src = ubuf */
    j       .Lrv_e4_copy
.Lrv_e4_dir_rd:
    mv      t3, a1                  /* dst = ubuf */
    /* t4 already = kptr (src) */
.Lrv_e4_copy:
    la      t5, .Lrv_e4_fault
    la      t0, g_uaccess_fixup_pc
    sd      t5, 0(t0)
    add     t5, t3, a2              /* end = dst + len (len >= 64, multiple of 64) */
.Lrv_e4_loop64:
    ld      t6,  0(t4)
    sd      t6,  0(t3)
    ld      t6,  8(t4)
    sd      t6,  8(t3)
    ld      t6, 16(t4)
    sd      t6, 16(t3)
    ld      t6, 24(t4)
    sd      t6, 24(t3)
    ld      t6, 32(t4)
    sd      t6, 32(t3)
    ld      t6, 40(t4)
    sd      t6, 40(t3)
    ld      t6, 48(t4)
    sd      t6, 48(t3)
    ld      t6, 56(t4)
    sd      t6, 56(t3)
    addi    t4, t4, 64
    addi    t3, t3, 64
    bne     t3, t5, .Lrv_e4_loop64
    sd      zero, 0(t0)             /* disarm g_uaccess_fixup_pc */

    /* Copy succeeded! Commit metadata (t1 = off, t2 = ed, s0 = f, s1 = vn, s2 = b) */
    la      t4, g_rt_sec_cached
    ld      t4, 0(t4)               /* t4 = now_sec */

    addi    t0, a7, -63
    beqz    t0, .Lrv_e4_commit_rd
    addi    t0, a7, -67
    beqz    t0, .Lrv_e4_commit_prd
    /* Write / pwrite64 commit */
    lbu     t0, 24(s2)              /* b->dirty */
    bnez    t0, 1f
    li      t0, 1
    sb      t0, 24(s2)
1:
    add     t3, t1, a2              /* end = off + len */
    ld      t0, 40(s1)              /* vn->size */
    ble     t3, t0, 2f
    sd      t3, 40(s1)
2:
    sd      t4, 56(s1)              /* vn->mtime */
    sd      t4, 64(s1)              /* vn->ctime */
    li      t0, 1
    sb      t0, 132(t2)             /* ed->dirty = true */
    addi    t0, a7, -64             /* SYS_write updates f->offset */
    bnez    t0, .Lrv_e4_done
    sd      t3, 16(s0)
    j       .Lrv_e4_done

.Lrv_e4_commit_rd:
    add     t3, t1, a2
    sd      t3, 16(s0)              /* f->offset += len */
.Lrv_e4_commit_prd:
    lwu     t0, 4(s0)               /* f->flags */
    li      t3, 0x40000             /* O_NOATIME */
    and     t0, t0, t3
    bnez    t0, .Lrv_e4_done
    ld      t0, 48(s1)              /* vn->atime */
    ld      t3, 56(s1)              /* vn->mtime */
    ble     t0, t3, 1f
    ld      t3, 64(s1)              /* vn->ctime */
    bgt     t0, t3, .Lrv_e4_done
1:
    sd      t4, 48(s1)
.Lrv_e4_done:
    mv      a0, a2                  /* return len */
    ld      t0, 0(sp)
    addi    t0, t0, 4
    csrw    sepc, t0
    ld      t0, 8(sp)
    csrr    t1, sstatus
    beq     t0, t1, 1f
    csrw    sstatus, t0
1:
    addi    t0, sp, 112
    csrw    sscratch, t0            /* restore sscratch = kernel_sp */
    ld      t3, 24(sp)
    ld      t4, 32(sp)
    ld      t5, 40(sp)
    ld      t6, 48(sp)
    ld      s0, 56(sp)
    ld      s1, 64(sp)
    ld      s2, 72(sp)
    ld      t0, 80(sp)
    ld      t1, 88(sp)
    ld      t2, 96(sp)
    ld      sp, 16(sp)              /* sp = user_sp */
    sret

.Lrv_e4_fault:
    la      t0, g_uaccess_fixup_pc
    sd      zero, 0(t0)
    ld      t0, 0(sp)
    csrr    t1, sepc
    beq     t0, t1, 1f
    csrw    sepc, t0
1:
    ld      t0, 8(sp)
    csrr    t1, sstatus
    beq     t0, t1, 2f
    csrw    sstatus, t0
2:
    ld      t0, 16(sp)
    csrw    sscratch, t0
.Lrv_e4_bail:
    ld      t3, 24(sp)
    ld      t4, 32(sp)
    ld      t5, 40(sp)
    ld      t6, 48(sp)
    ld      s0, 56(sp)
    ld      s1, 64(sp)
    ld      s2, 72(sp)
    addi    sp, sp, 80
    j       _rv_fast_c_go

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

    /* Save/restore x3 (gp) & x4 (tp) across C call in case a blocking fast syscall
     * context-switches to another user process (arch_context_switch skips gp/tp). */
    addi    sp, sp, -16
    sd      x3, 0(sp)
    sd      x4, 8(sp)
    call    fast_syscall_dispatch
    ld      x3, 0(sp)
    ld      x4, 8(sp)
    addi    sp, sp, 16

_rv_fast_c_after_call:
    /* If a blocking fast syscall switched away and another task took FPU ownership,
     * clear sstatus.FS in the saved frame so returning to user lazily faults on FPU use. */
    ld      t0, 112(sp)
    srli    t1, t0, 13
    andi    t1, t1, 3
    beqz    t1, .Lrv_fc_fs_ok
    la      t1, g_fpu_owner
    ld      t1, 0(t1)
    la      t2, g_current
    ld      t2, 0(t2)
    beq     t1, t2, .Lrv_fc_fs_ok
    li      t1, 0x6000
    not     t1, t1
    and     t0, t0, t1
    sd      t0, 112(sp)
.Lrv_fc_fs_ok:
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
    j       _rv_leaf_ret_fast
1:
    lw      a0, 8(t1)               /* SYS_getppid -> ppid (+8) */
    j       _rv_leaf_ret_fast
2:
    lw      a0, 4(t1)               /* SYS_getpid -> tgid (+4) */
_rv_leaf_ret_fast:
    csrr    t0, sepc
    addi    t0, t0, 4
    csrw    sepc, t0

    ld      t0, 0(sp)
    ld      t1, 8(sp)
    ld      t2, 16(sp)
    addi    sp, sp, 32
    csrrw   sp, sscratch, sp        /* sp = user_sp, sscratch = kernel_sp */
    sret

/* Pure-asm leaf fast path for SYS_close(fd) on clean regular vnode files */
_rv_leaf_close:
    /* a0 = fd (< 512), t0 = vn (!= NULL), t2 = file_t *f (FILE_TYPE_VNODE) */
    lhu     t1, 12(t2)              /* is_memfd | pm_qos_dma_zero */
    bnez    t1, _rv_fast_c_go
    lwu     t1, 8(t2)               /* f->refcount */
    addi    t1, t1, -1
    bnez    t1, _rv_fast_c_go
    ld      t1, 104(t0)             /* vn->lease_file */
    beq     t1, t2, _rv_fast_c_go
    la      t1, g_flock_count
    lwu     t1, 0(t1)
    bnez    t1, _rv_fast_c_go
    la      t1, g_inotify_active
    lwu     t1, 0(t1)
    bnez    t1, _rv_fast_c_go
    lwu     t1, 72(t0)              /* vn->refcount */
    addi    t1, t1, -1
    blez    t1, _rv_fast_c_go       /* refcount <= 1 -> C vnode_unref */

    /* Commit point: decrement vn->refcount and recycle file_t onto g_file_free */
    sw      t1, 72(t0)
    la      t1, g_file_free
    ld      t0, 0(t1)
    sd      t0, 24(t2)              /* f->vn = (vnode_t *)g_file_free */
    sd      t2, 0(t1)               /* g_file_free = f */

    sd      t3, 24(sp)              /* borrow unused slot in 32B frame */
    la      t0, g_current
    ld      t0, 0(t0)
    ld      t0, 64(t0)              /* t0 = cur->fdt */
    slli    t1, a0, 4
    add     t3, t0, t1              /* t3 = &fdt->entries[fd] */
    sd      zero, 0(t3)             /* entries[fd].file = NULL */
    sw      zero, 8(t3)             /* entries[fd].fd_flags = 0 */
    li      t1, 8192
    add     t1, t0, t1              /* t1 = &fdt->vnode_mask[0] */
    lw      t2, 72(t1)              /* fdt->first_free_fd */
    bge     a0, t2, 1f
    sw      a0, 72(t1)
1:
    lw      t2, 68(t1)              /* fdt->max_fd */
    addi    t0, a0, 1
    bne     t0, t2, 3f
    mv      t2, a0                  /* m = fd */
2:
    beqz    t2, 4f
    addi    t3, t3, -16             /* &entries[m - 1] */
    ld      t0, 0(t3)
    bnez    t0, 4f
    addi    t2, t2, -1
    j       2b
4:
    sw      t2, 68(t1)              /* fdt->max_fd = m */
3:
    srli    t2, a0, 6
    slli    t2, t2, 3
    add     t2, t1, t2              /* &vnode_mask[fd >> 6] */
    ld      t3, 0(t2)
    li      t0, 1
    sll     t0, t0, a0              /* 1ULL << (fd & 63) */
    not     t0, t0
    and     t3, t3, t0
    sd      t3, 0(t2)
    ld      t3, 24(sp)
    li      a0, 0
    j       _rv_leaf_ret_fast

/* Pure-asm leaf fast paths for /dev/null & /dev/zero read/write, unlinkat, sigaction, sigprocmask */
_rv_leaf_fastdev:
    /* t2 = file_t *f, t1 = vn->fast_dev (1=/dev/null, 2=/dev/zero) */
    addi    t0, a7, -64             /* SYS_write */
    beqz    t0, _rv_leaf_dev_write
    addi    t0, a7, -63             /* SYS_read */
    bnez    t0, _rv_fast_c_go
    la      t0, g_inotify_active
    lwu     t0, 0(t0)
    bnez    t0, _rv_fast_c_go
    lwu     t0, 4(t2)               /* f->flags */
    li      t2, 0x200001            /* O_PATH | O_WRONLY */
    and     t2, t0, t2
    bnez    t2, _rv_fast_c_go
    beqz    a2, _rv_fast_c_go
    li      t0, 4096
    bltu    a1, t0, _rv_fast_c_go
    li      t0, -1
    srli    t0, t0, 38
    slli    t0, t0, 12              /* USER_VA_MAX = 0x3FFFFFF000 */
    bgeu    a1, t0, _rv_fast_c_go
    addi    t2, t1, -2              /* fast_dev == 2 (/dev/zero)? */
    beqz    t2, _rv_leaf_zero_read
    sub     t0, t0, a1
    bgtu    a2, t0, _rv_fast_c_go
    li      a0, 0
    j       _rv_leaf_ret_fast
_rv_leaf_zero_read:
    addi    t2, a2, -1              /* 1-byte read from /dev/zero */
    bnez    t2, _rv_fast_c_go
    addi    sp, sp, -32             /* total 64B below kernel_sp */
    csrr    t0, sepc
    sd      t0, 0(sp)
    csrr    t0, sstatus
    sd      t0, 8(sp)
    csrrw   t0, sscratch, zero
    sd      t0, 16(sp)              /* user_sp */
    la      t0, _rv_leaf_uac_efault
    la      t1, g_uaccess_fixup_pc
    sd      t0, 0(t1)
    sb      zero, 0(a1)
    sd      zero, 0(t1)
    li      a0, 1
    j       _rv_leaf_uac_ret

_rv_leaf_dev_write:
    la      t0, g_inotify_active
    lwu     t0, 0(t0)
    bnez    t0, _rv_fast_c_go
    lwu     t0, 4(t2)               /* f->flags */
    li      t2, 0x200000            /* O_PATH */
    and     t2, t0, t2
    bnez    t2, _rv_fast_c_go
    andi    t0, t0, 3               /* O_ACCMODE */
    beqz    t0, _rv_fast_c_go       /* O_RDONLY -> C (-EBADF) */
    beqz    a2, _rv_fast_c_go
    li      t0, 4096
    bltu    a1, t0, _rv_fast_c_go
    li      t0, -1
    srli    t0, t0, 38
    slli    t0, t0, 12              /* USER_VA_MAX */
    bgeu    a1, t0, _rv_fast_c_go
    sub     t0, t0, a1
    bgtu    a2, t0, _rv_fast_c_go
    mv      a0, a2
    j       _rv_leaf_ret_fast

/* Pure-asm leaf fast path for SYS_write(a0=fd, a1=ubuf, a2=len) on clean sparse tmpfs vnodes
 * when 129 <= len <= 65536 and buffer is all-zero (O(pages) zero-page PTE check + inline zero scan).
 * Inputs: t2 = file_t *f, t0 = vnode_t *vn (vn->fast_dev == 0), a7 == 64. */
.balign 16
_rv_leaf_tmpfs_write:
    ld      t1, 80(t0)              /* vn->ops */
    la      t0, g_tmpfs_ops
    bne     t1, t0, _rv_fast_c_go
    lbu     t1, 12(t2)              /* f->is_memfd */
    bnez    t1, _rv_fast_c_go
    lwu     t1, 4(t2)               /* f->flags */
    andi    t0, t1, 3               /* O_ACCMODE */
    beqz    t0, _rv_fast_c_go       /* O_RDONLY -> C (-EBADF) */
    li      t0, 0x200400            /* O_PATH | O_APPEND */
    and     t0, t1, t0
    bnez    t0, _rv_fast_c_go
    ld      t1, 176(t2)             /* f->mount_flags */
    andi    t1, t1, 1               /* MS_RDONLY */
    bnez    t1, _rv_fast_c_go
    addi    t1, a2, -129
    li      t0, 65408               /* 129 <= len <= 65536 */
    bgeu    t1, t0, _rv_fast_c_go
    li      t0, 4096
    bltu    a1, t0, _rv_fast_c_go
    li      t0, -1
    srli    t0, t0, 38
    slli    t0, t0, 12              /* USER_VA_MAX = 0x3FFFFFF000 */
    bgeu    a1, t0, _rv_fast_c_go
    sub     t0, t0, a1
    bgtu    a2, t0, _rv_fast_c_go
    ld      t1, 16(t2)              /* off = f->offset */
    bltz    t1, _rv_fast_c_go
    add     t0, t1, a2              /* end = off + len */
    srli    t0, t0, 36              /* end < 64 GiB (TMPFS_MAX_SIZE) */
    bnez    t0, _rv_fast_c_go
    ld      t0, 24(t2)              /* vn = f->vn */
    lwu     t1, 8(t0)               /* vn->mode */
    srli    t1, t1, 12
    addi    t1, t1, -8              /* S_IFREG */
    bnez    t1, _rv_fast_c_go
    ld      t1, 112(t0)             /* vn->fs_flags | vn->shared_map_pages */
    bnez    t1, _rv_fast_c_go
    lbu     t1, 121(t0)             /* vn->ro_cached */
    bnez    t1, _rv_fast_c_go
    ld      t1, 96(t0)              /* tn = vn->fs_data */
    beqz    t1, _rv_fast_c_go
    ld      t1, 8(t1)               /* tn->alloc_pages */
    bnez    t1, _rv_fast_c_go
    ld      t1, 96(t0)
    lbu     t1, 44(t1)              /* tn->uses_pages */
    bnez    t1, 1f
    ld      t1, 40(t0)              /* vn->size == 0 allows zero-cost promotion */
    bnez    t1, _rv_fast_c_go
1:
    la      t1, g_inotify_active
    lwu     t1, 0(t1)
    bnez    t1, _rv_fast_c_go
    la      t1, g_rt_sec_valid
    lbu     t1, 0(t1)
    beqz    t1, _rv_fast_c_go

    /* Allocate 80B frame (total 112B below kernel_sp; orig t0..t2 @ 80..96(sp)) */
    addi    sp, sp, -80
    sd      t3, 24(sp)
    sd      t4, 32(sp)
    sd      t5, 40(sp)
    sd      t6, 48(sp)
    sd      s0, 56(sp)
    sd      s1, 64(sp)
    sd      s2, 72(sp)
    csrr    t3, sepc
    sd      t3, 0(sp)
    csrr    t3, sstatus
    sd      t3, 8(sp)
    csrrw   t3, sscratch, zero
    sd      t3, 16(sp)              /* user_sp */
    mv      s0, t2                  /* s0 = f */

    rdtime  t3
    la      t4, g_rt_next_sec_ticks
    ld      t4, 0(t4)
    sub     t4, t4, t3
    blez    t4, .Lrv_tw_c_fb

    /* Per-page hybrid zero check within a single 2 MiB L0 PT:
     * - Pages mapped to g_zero_page_pa are skipped in O(1).
     * - Private readable pages are scanned inline (only their covered slice).
     * - Unmapped pages / 2 MiB boundary crossings bail cleanly to C so
     *   mm_uaccess_is_zero_fast faults in g_zero_page_pa once. */
    la      s2, g_zero_page_pa
    ld      s2, 0(s2)
    beqz    s2, .Lrv_tw_c_fb
    add     s1, a1, a2              /* s1 = end_va */
    addi    t4, s1, -1              /* last_byte */
    srli    t3, a1, 21
    srli    t6, t4, 21
    bne     t3, t6, .Lrv_tw_c_fb
    la      t3, g_current
    ld      t3, 0(t3)
    ld      t3, 56(t3)              /* cur->mm */
    beqz    t3, .Lrv_tw_c_fb
    ld      t3, 0(t3)               /* mm->pgtbl_pa */
    beqz    t3, .Lrv_tw_c_fb
    li      t6, -1
    slli    t6, t6, 38              /* KERNEL_VBASE = 0xFFFFFFC000000000 */
    or      t3, t3, t6              /* pt2 */
    srli    t1, a1, 30
    andi    t1, t1, 511
    slli    t1, t1, 3
    add     t3, t3, t1
    ld      t3, 0(t3)               /* e2 */
    andi    t1, t3, 0xF
    addi    t1, t1, -1              /* V==1 && R/W/X==0 */
    bnez    t1, .Lrv_tw_c_fb
    srli    t3, t3, 10
    slli    t3, t3, 20
    srli    t3, t3, 8
    or      t3, t3, t6              /* pt1 */
    srli    t1, a1, 21
    andi    t1, t1, 511
    slli    t1, t1, 3
    add     t3, t3, t1
    ld      t3, 0(t3)               /* e1 */
    andi    t1, t3, 0xF
    addi    t1, t1, -1              /* V==1 && R/W/X==0 */
    bnez    t1, .Lrv_tw_c_fb
    srli    t3, t3, 10
    slli    t3, t3, 20
    srli    t3, t3, 8
    or      t3, t3, t6              /* pt0 */
    srli    t1, a1, 12
    andi    t1, t1, 511
    slli    t1, t1, 3
    add     t2, t3, t1              /* t2 = &pt0[i0] */
    mv      t0, a1                  /* t0 = cur_va */

.Lrv_tw_page_loop:
    ld      t3, 0(t2)
    andi    t6, t3, 0x13            /* V | R | U */
    addi    t6, t6, -0x13
    bnez    t6, .Lrv_tw_c_fb
    srli    t3, t3, 10
    slli    t3, t3, 20
    srli    t3, t3, 8               /* pa = PPN << 12 */
    srli    t4, t0, 12
    addi    t4, t4, 1
    slli    t4, t4, 12              /* pg_end = (cur_va & ~4095) + 4096 */
    bltu    t4, s1, 1f
    mv      t4, s1                  /* chunk_end = min(pg_end, end_va) */
1:
    beq     t3, s2, .Lrv_tw_pg_next

    /* Private readable user page: fault-safe inline zero scan of [t0, t4) */
    sub     t1, t4, t0
    la      t3, .Lrv_tw_fault
    la      t5, g_uaccess_fixup_pc
    sd      t3, 0(t5)
    li      t4, 8
    bltu    t1, t4, .Lrv_tw_tail1
    andi    t3, t0, 7
    beqz    t3, .Lrv_tw_loop64_chk
.Lrv_tw_align:
    lbu     t3, 0(t0)
    bnez    t3, .Lrv_tw_c_fb_disarm
    addi    t0, t0, 1
    addi    t1, t1, -1
    andi    t3, t0, 7
    bnez    t3, .Lrv_tw_align
.Lrv_tw_loop64_chk:
    andi    t3, t1, -64
    beqz    t3, .Lrv_tw_tail8_chk
    add     t4, t0, t3
    andi    t1, t1, 63
.Lrv_tw_loop64:
    ld      t3,  0(t0)
    ld      t6,  8(t0)
    or      t3, t3, t6
    ld      t6, 16(t0)
    or      t3, t3, t6
    ld      t6, 24(t0)
    or      t3, t3, t6
    ld      t6, 32(t0)
    or      t3, t3, t6
    ld      t6, 40(t0)
    or      t3, t3, t6
    ld      t6, 48(t0)
    or      t3, t3, t6
    ld      t6, 56(t0)
    or      t3, t3, t6
    bnez    t3, .Lrv_tw_c_fb_disarm
    addi    t0, t0, 64
    bltu    t0, t4, .Lrv_tw_loop64
.Lrv_tw_tail8_chk:
    li      t4, 8
    bltu    t1, t4, .Lrv_tw_tail1
.Lrv_tw_tail8:
    ld      t3, 0(t0)
    bnez    t3, .Lrv_tw_c_fb_disarm
    addi    t0, t0, 8
    addi    t1, t1, -8
    bgeu    t1, t4, .Lrv_tw_tail8
.Lrv_tw_tail1:
    beqz    t1, .Lrv_tw_pg_scan_ok
.Lrv_tw_tail1_loop:
    lbu     t3, 0(t0)
    bnez    t3, .Lrv_tw_c_fb_disarm
    addi    t0, t0, 1
    addi    t1, t1, -1
    bnez    t1, .Lrv_tw_tail1_loop
.Lrv_tw_pg_scan_ok:
    sd      zero, 0(t5)             /* disarm g_uaccess_fixup_pc */
    addi    t2, t2, 8
    bltu    t0, s1, .Lrv_tw_page_loop
    j       .Lrv_tw_commit

.Lrv_tw_pg_next:
    mv      t0, t4
    addi    t2, t2, 8
    bltu    t0, s1, .Lrv_tw_page_loop

.Lrv_tw_commit:
    ld      t0, 24(s0)              /* vn = f->vn */
    ld      t1, 96(t0)              /* tn = vn->fs_data */
    li      t3, 1
    sb      t3, 44(t1)              /* tn->uses_pages = true */
    ld      t3, 16(s0)              /* off = f->offset */
    add     t3, t3, a2              /* end = off + len */
    sd      t3, 16(s0)              /* f->offset = end */
    ld      t4, 40(t0)              /* vn->size */
    bge     t4, t3, 1f
    sd      t3, 40(t0)              /* vn->size = end */
1:
    la      t4, g_rt_sec_cached
    ld      t4, 0(t4)
    sd      t4, 56(t0)              /* vn->mtime = now */
    sd      t4, 64(t0)              /* vn->ctime = now */
    mv      a0, a2
    j       .Lrv_tw_ret

.Lrv_tw_fault:
    la      t5, g_uaccess_fixup_pc
    sd      zero, 0(t5)
    li      a0, -14
.Lrv_tw_ret:
    ld      t0, 0(sp)
    addi    t0, t0, 4
    csrw    sepc, t0
    ld      t0, 8(sp)
    csrr    t1, sstatus
    beq     t0, t1, 1f
    csrw    sstatus, t0
1:
    addi    t0, sp, 112
    csrw    sscratch, t0
    ld      t3, 24(sp)
    ld      t4, 32(sp)
    ld      t5, 40(sp)
    ld      t6, 48(sp)
    ld      s0, 56(sp)
    ld      s1, 64(sp)
    ld      s2, 72(sp)
    ld      t0, 80(sp)
    ld      t1, 88(sp)
    ld      t2, 96(sp)
    ld      sp, 16(sp)
    sret

.Lrv_tw_c_fb_disarm:
    sd      zero, 0(t5)
.Lrv_tw_c_fb:
    ld      t0, 0(sp)
    csrr    t1, sepc
    beq     t0, t1, 1f
    csrw    sepc, t0
1:
    ld      t0, 8(sp)
    csrr    t1, sstatus
    beq     t0, t1, 2f
    csrw    sstatus, t0
2:
    ld      t0, 16(sp)
    csrw    sscratch, t0
    ld      t3, 24(sp)
    ld      t4, 32(sp)
    ld      t5, 40(sp)
    ld      t6, 48(sp)
    ld      s0, 56(sp)
    ld      s1, 64(sp)
    ld      s2, 72(sp)
    addi    sp, sp, 80
    j       _rv_fast_c_go

_rv_fast_tag3plus:
    /* t1 = cur, t0 = tag (3=sigaction, 4=sigprocmask, 5=unlinkat, 6=openat,
     * 7=rt_sigreturn, 8=kill, 9=fstatat, 10=statx, 11=pselect6) */
    addi    t2, t0, -5
    bltz    t2, _rv_fast_tag34
    beqz    t2, _rv_leaf_unlinkat
    addi    t2, t2, -1
    bnez    t2, 1f
    j       _rv_leaf_openat
1:
    addi    t2, t2, -1
    bnez    t2, 2f
    j       _rv_leaf_rt_sigreturn
2:
    addi    t2, t2, -1
    bnez    t2, 3f
    j       _rv_leaf_kill_self
3:
    addi    t2, t2, -1
    bnez    t2, 4f
    j       _rv_leaf_fstatat
4:
    addi    t2, t2, -1
    bnez    t2, 5f
    j       _rv_leaf_statx
5:
    j       _rv_leaf_pselect6

_rv_leaf_unlinkat:
    /* Tag 5: SYS_unlinkat(a0=dirfd, a1=pathname, a2=flags) pure-asm tmpfs fast path */
    bnez    a2, _rv_fast_c_go       /* flags != 0 (e.g. AT_REMOVEDIR) */
    lwu     t0, 28(t1)              /* cur->fsuid == 0 */
    bnez    t0, _rv_fast_c_go
    li      t0, 4096
    bltu    a1, t0, _rv_fast_c_go
    srli    t0, a1, 13
    addi    t0, t0, 1
    srli    t0, t0, 25
    bnez    t0, _rv_fast_c_go       /* a1 >= 0x3FFFFFE000 */
    la      t1, g_last_dir
    ld      t0, 152(t1)             /* dir_tn = g_last_dir.fast_dir_tn (tmpfs_rw, !fs_flags, !inotify, !xattr) */
    beqz    t0, _rv_fast_c_go
    lhu     t2, 184(t1)             /* prefix_len = path_len + 1 (>= 3) */
    sd      t3, 24(sp)              /* temporarily stash t3 to check in-page without clobbering t0/t2 */
    slli    t3, a1, 52
    srli    t3, t3, 52
    add     t3, t3, t2
    addi    t3, t3, 8
    srli    t3, t3, 12              /* (a1 & 4095) + prefix_len + 8 <= 4095 */
    bnez    t3, .Lrv_ul_pre_bail
    ld      t3, 24(sp)

    /* Allocate 64B frame (total 96B below kernel_sp; orig t0..t2 @ 64..80) */
    addi    sp, sp, -64
    sd      t3, 24(sp)
    sd      t4, 32(sp)
    sd      t5, 40(sp)
    sd      t6, 48(sp)
    sd      t0, 56(sp)              /* save dir_tn */
    csrr    t3, sepc
    sd      t3, 0(sp)
    csrr    t3, sstatus
    sd      t3, 8(sp)
    csrrw   t3, sscratch, zero
    sd      t3, 16(sp)              /* user_sp */

    la      t3, _rv_leaf_unlink_fault
    la      t5, g_uaccess_fixup_pc
    sd      t3, 0(t5)

    /* Fast overlapping-8B prefix match for prefix_len <= 16 (t2 already holds plen!) */
    li      t6, 8
    bltu    t2, t6, .Lrv_ul_pfx_lt8
    li      t6, 16
    bgtu    t2, t6, .Lrv_ul_pfx_long
    ld      t3, 0(a1)
    ld      t4, 160(t1)             /* prefix_w0 */
    bne     t3, t4, _rv_leaf_unlink_c_fallback_disarm
    lhu     t6, 186(t1)             /* prefix_tail_off = plen - 8 */
    add     t0, a1, t6
    ld      t3, 0(t0)
    ld      t4, 168(t1)             /* prefix_tail */
    bne     t3, t4, _rv_leaf_unlink_c_fallback_disarm
    addi    t0, t0, 8               /* t0 = a1 + plen */
    j       4f
.Lrv_ul_pfx_lt8:
    ld      t3, 0(a1)
    ld      t4, 176(t1)             /* prefix_mask */
    and     t3, t3, t4
    ld      t4, 160(t1)             /* prefix_w0 */
    bne     t3, t4, _rv_leaf_unlink_c_fallback_disarm
    add     t0, a1, t2              /* t0 = a1 + plen */
    j       4f
.Lrv_ul_pfx_long:
    mv      t0, a1                  /* t0 = usrc (preserve a1!) */
    mv      t3, t2                  /* rem = plen */
    addi    t2, t1, 24              /* &g_last_dir.path[0] */
    mv      t1, t3                  /* t1 = rem */
    li      t6, 8
1:
    bltu    t1, t6, 2f
    ld      t3, 0(t0)
    ld      t4, 0(t2)
    bne     t3, t4, _rv_leaf_unlink_c_fallback_disarm
    addi    t0, t0, 8
    addi    t2, t2, 8
    addi    t1, t1, -8
    j       1b
2:
    li      t6, 4
    bltu    t1, t6, 3f
    lwu     t3, 0(t0)
    lwu     t4, 0(t2)
    bne     t3, t4, _rv_leaf_unlink_c_fallback_disarm
    addi    t0, t0, 4
    addi    t2, t2, 4
    addi    t1, t1, -4
3:
    beqz    t1, 4f
    lbu     t3, 0(t0)
    lbu     t4, 0(t2)
    bne     t3, t4, _rv_leaf_unlink_c_fallback_disarm
    addi    t0, t0, 1
    addi    t2, t2, 1
    addi    t1, t1, -1
    bnez    t1, 3b
4:
    /* SWAR 1..8B leaf extract (guaranteed in-page: (t0 & 4095) <= 4087) */
    ld      t1, 0(t0)
    li      t2, 0x01010101
    slli    t3, t2, 32
    or      t2, t2, t3              /* 0x0101010101010101 */
    slli    t3, t2, 7               /* 0x8080808080808080 */
    sub     t4, t1, t2
    not     t6, t1
    and     t4, t4, t6
    and     t4, t4, t3              /* zero_mask */
    bnez    t4, 5f
    lbu     t6, 8(t0)               /* byte 8 == '\0' iff nlen == 8 */
    sd      zero, 0(t5)             /* disarm g_uaccess_fixup_pc */
    bnez    t6, _rv_leaf_unlink_c_fallback
    j       6f
5:
    sd      zero, 0(t5)             /* disarm g_uaccess_fixup_pc */
    neg     t6, t4
    and     t6, t4, t6              /* lsb = zero_mask & -zero_mask */
    srli    t6, t6, 7
    addi    t6, t6, -1              /* mask = (lsb >> 7) - 1 */
    beqz    t6, _rv_leaf_unlink_c_fallback
    and     t1, t1, t6              /* w0 = raw8 & mask (non-zero, zero-padded) */
6:
    /* Lookup w0 in dir_tn->dir_ht (or linear scan dir_tn->children when dir_ht == NULL).
     * No valid dirent contains '/', '.', or '..', and unique non-zero w0 + len<=8 implies exact match. */
    ld      t2, 56(sp)              /* dir_tn */
    ld      t3, 24(t2)              /* dir_tn->dir_ht */
    li      t4, 8
    beqz    t3, 70f
    srli    t0, t1, 32
    xor     t0, t1, t0
    li      t5, 0x27D4EB2D
    mul     t0, t0, t5
    srli    t0, t0, 20
    srli    t5, t0, 8
    xor     t0, t0, t5
    slli    t0, t0, 52
    srli    t0, t0, 49              /* (h & 4095) * 8 */
    add     t3, t3, t0              /* hp = &dir_ht[bucket] */
7:
    ld      t0, 0(t3)               /* de = *hp */
    beqz    t0, _rv_leaf_unlink_c_fallback
    ld      t5, 8(t0)               /* de->name_w0 */
    bne     t5, t1, 8f
    lhu     t5, 4(t0)               /* de->name_len */
    bleu    t5, t4, 9f
8:
    addi    t3, t0, 40              /* hp = &de->hnext */
    j       7b
70:
    ld      t0, 16(t2)              /* de = dir_tn->children (t3 == 0 signals no dir_ht) */
71:
    beqz    t0, _rv_leaf_unlink_c_fallback
    ld      t5, 8(t0)               /* de->name_w0 */
    bne     t5, t1, 72f
    lhu     t5, 4(t0)               /* de->name_len */
    bleu    t5, t4, 9f
72:
    ld      t0, 24(t0)              /* de = de->next */
    j       71b
9:
    /* Single 8B check: 72(vn) packs refcount(u32)|fast_dev(u8)|unlink_dirty(u8)|_vn_pad0(u16).
     * Value == 1 guarantees clean unshared empty S_IFREG tmpfs vn with ctn == vn + 128. */
    ld      t1, 16(t0)              /* vn = de->vn */
    beqz    t1, _rv_leaf_unlink_c_fallback
    ld      t5, 72(t1)
    addi    t5, t5, -1
    bnez    t5, _rv_leaf_unlink_c_fallback
    addi    t4, t1, 128             /* ctn = &((tmpfs_obj_t *)vn)->tn */

    /* Commit point: unlink de from hash chain (if dir_ht != NULL) and dir_tn->children, recycle de & vn */
    beqz    t3, 90f
    ld      t5, 40(t0)              /* de->hnext */
    sd      t5, 0(t3)               /* *hp = de->hnext */
    sd      zero, 40(t0)            /* de->hnext = NULL */
90:
    ld      t5, 32(t0)              /* prev = de->prev */
    ld      t6, 24(t0)              /* next = de->next */
    beqz    t5, 10f
    sd      t6, 24(t5)              /* prev->next = next */
    j       11f
10:
    sd      t6, 16(t2)              /* dir_tn->children = next */
11:
    beqz    t6, 12f
    sd      t5, 32(t6)              /* next->prev = prev */
12:
    sd      zero, 32(t0)            /* de->prev = NULL */
    lwu     t5, 40(t2)              /* dir_tn->dir_cnt */
    beqz    t5, 13f
    addi    t5, t5, -1
    sw      t5, 40(t2)
13:
    la      t5, g_tmpfs_de_free
    ld      t6, 0(t5)
    sd      t6, 24(t0)              /* de->next = g_tmpfs_de_free */
    sd      t0, 0(t5)               /* g_tmpfs_de_free = de */
    sb      zero, 44(t4)            /* ctn->uses_pages = false */
    la      t5, g_tmpfs_obj_free
    ld      t6, 0(t5)
    sd      t6, 16(t4)              /* ctn->children = (tmpfs_dirent_t *)g_tmpfs_obj_free */
    sd      t1, 0(t5)               /* g_tmpfs_obj_free = (tmpfs_obj_t *)vn */
    li      a0, 0
    j       _rv_leaf_unlink_ret

.Lrv_ul_pre_bail:
    ld      t3, 24(sp)
    j       _rv_fast_c_go
_rv_leaf_unlink_fault:
    la      t5, g_uaccess_fixup_pc
    sd      zero, 0(t5)
    li      a0, -14
_rv_leaf_unlink_ret:
    ld      t0, 0(sp)
    addi    t0, t0, 4
    csrw    sepc, t0
    ld      t0, 8(sp)
    csrr    t1, sstatus
    beq     t0, t1, 1f
    csrw    sstatus, t0
1:
    addi    t0, sp, 96
    csrw    sscratch, t0
    ld      t3, 24(sp)
    ld      t4, 32(sp)
    ld      t5, 40(sp)
    ld      t6, 48(sp)
    ld      t0, 64(sp)
    ld      t1, 72(sp)
    ld      t2, 80(sp)
    ld      sp, 16(sp)
    sret

_rv_leaf_unlink_c_fallback_disarm:
    sd      zero, 0(t5)
_rv_leaf_unlink_c_fallback:
    ld      t0, 0(sp)
    csrr    t1, sepc
    beq     t0, t1, 1f
    csrw    sepc, t0
1:
    ld      t0, 8(sp)
    csrr    t1, sstatus
    beq     t0, t1, 2f
    csrw    sstatus, t0
2:
    ld      t0, 16(sp)
    csrw    sscratch, t0
    ld      t3, 24(sp)
    ld      t4, 32(sp)
    ld      t5, 40(sp)
    ld      t6, 48(sp)
    addi    sp, sp, 64
    j       _rv_fast_c_go

_rv_fast_tag34:
    /* t1 = cur, t0 = tag (3 = rt_sigaction, 4 = rt_sigprocmask) */
    addi    t2, a3, -8              /* sigsetsize == 8 */
    bnez    t2, _rv_fast_c_go
    or      t2, a1, a2
    andi    t2, t2, 7               /* 8-byte aligned user pointers */
    bnez    t2, _rv_fast_c_go
    /* Check both a1, a2 < 0x3FFFFFE000 (USER_VA_MAX - 4096); else fallback to C */
    or      t2, a1, a2
    srli    t2, t2, 13
    addi    t2, t2, 1
    srli    t2, t2, 25
    bnez    t2, _rv_fast_c_go
    addi    t2, t0, -4
    beqz    t2, _rv_leaf_sigprocmask

    /* Tag 3: SYS_rt_sigaction(a0=sig, a1=act, a2=oldact, a3=8) */
    lbu     t2, 54(t1)              /* cur->has_threads */
    bnez    t2, _rv_fast_c_go
    sext.w  t0, a0
    addi    t2, t0, -1
    li      t0, 64
    bgeu    t2, t0, _rv_fast_c_go
    beqz    a1, 1f
    addi    t0, t2, -8              /* sig == 9 (SIGKILL) */
    beqz    t0, _rv_fast_c_go
    addi    t0, t2, -18             /* sig == 19 (SIGSTOP) */
    beqz    t0, _rv_fast_c_go
    srli    t0, a1, 12
    beqz    t0, _rv_fast_c_go
1:
    beqz    a2, 2f
    srli    t0, a2, 12
    beqz    t0, _rv_fast_c_go
2:
    addi    sp, sp, -48             /* total 80B below kernel_sp */
    csrr    t0, sepc
    sd      t0, 0(sp)
    csrr    t0, sstatus
    sd      t0, 8(sp)
    csrrw   t0, sscratch, zero
    sd      t0, 16(sp)              /* user_sp */
    sd      t3, 24(sp)
    sd      t4, 32(sp)
    sd      t5, 40(sp)
    /* t3 = &cur->sig_actions[sig] = cur + 80 + sig * 24 */
    sext.w  t0, a0
    slli    t3, t0, 4
    slli    t4, t0, 3
    add     t3, t3, t4
    add     t3, t1, t3
    addi    t3, t3, 80
    la      t0, _rv_leaf_sa_efault
    la      t1, g_uaccess_fixup_pc
    sd      t0, 0(t1)
    beqz    a1, 3f
    ld      t0, 0(a1)
    ld      t2, 8(a1)
    ld      t4, 16(a1)
3:
    beqz    a2, 4f
    ld      t5, 0(t3)
    sd      t5, 0(a2)
    ld      t5, 8(t3)
    sd      t5, 8(a2)
    ld      t5, 16(t3)
    sd      t5, 16(a2)
4:
    sd      zero, 0(t1)
    beqz    a1, 5f
    sd      t0, 0(t3)
    sd      t2, 8(t3)
    sd      t4, 16(t3)
    la      t1, g_current
    ld      t1, 0(t1)
    li      t5, 1
    sb      t5, 55(t1)              /* cur->sig_dirty = 1 */
5:
    li      a0, 0
    j       _rv_leaf_sa_ret
_rv_leaf_sa_efault:
    la      t1, g_uaccess_fixup_pc
    sd      zero, 0(t1)
    li      a0, -14
_rv_leaf_sa_ret:
    ld      t0, 0(sp)
    addi    t0, t0, 4
    csrw    sepc, t0
    ld      t0, 8(sp)
    csrr    t1, sstatus
    beq     t0, t1, 1f
    csrw    sstatus, t0
1:
    addi    t0, sp, 80
    csrw    sscratch, t0
    ld      t3, 24(sp)
    ld      t4, 32(sp)
    ld      t5, 40(sp)
    ld      t0, 48(sp)
    ld      t1, 56(sp)
    ld      t2, 64(sp)
    ld      sp, 16(sp)
    sret

_rv_leaf_sigprocmask:
    /* Tag 4: SYS_rt_sigprocmask(a0=how, a1=set, a2=oldset, a3=8) */
    beqz    a1, 1f
    sext.w  t0, a0
    li      t2, 3
    bgeu    t0, t2, _rv_fast_c_go
    srli    t0, a1, 12
    beqz    t0, _rv_fast_c_go
1:
    beqz    a2, 2f
    srli    t0, a2, 12
    beqz    t0, _rv_fast_c_go
2:
    addi    sp, sp, -32             /* total 64B below kernel_sp */
    csrr    t0, sepc
    sd      t0, 0(sp)
    csrr    t0, sstatus
    sd      t0, 8(sp)
    csrrw   t0, sscratch, zero
    sd      t0, 16(sp)              /* user_sp */
    sd      t3, 24(sp)
    mv      t3, t1                  /* t3 = cur */
    la      t0, _rv_leaf_uac_efault_t3
    la      t1, g_uaccess_fixup_pc
    sd      t0, 0(t1)
    beqz    a1, 3f
    ld      t2, 0(a1)               /* nset */
3:
    ld      t0, 72(t3)              /* oldmask = cur->sig_mask */
    beqz    a2, 4f
    sd      t0, 0(a2)               /* *oldset = oldmask */
4:
    sd      zero, 0(t1)
    beqz    a1, 7f
    sext.w  t1, a0
    beqz    t1, 5f                  /* SIG_BLOCK (0) */
    addi    t1, t1, -1
    beqz    t1, 6f                  /* SIG_UNBLOCK (1) */
    mv      t0, t2                  /* SIG_SETMASK (2) */
    j       8f
5:
    or      t0, t0, t2
    j       8f
6:
    not     t2, t2
    and     t0, t0, t2
8:
    li      t2, 0x40100             /* SIGKILL | SIGSTOP */
    not     t2, t2
    and     t0, t0, t2
    sd      t0, 72(t3)
7:
    li      a0, 0
    ld      t3, 24(sp)
    j       _rv_leaf_uac_ret

_rv_leaf_uac_efault_t3:
    ld      t3, 24(sp)
_rv_leaf_uac_efault:
    la      t1, g_uaccess_fixup_pc
    sd      zero, 0(t1)
    li      a0, -14
_rv_leaf_uac_ret:
    ld      t0, 0(sp)
    addi    t0, t0, 4
    csrw    sepc, t0
    ld      t0, 8(sp)
    csrr    t1, sstatus
    beq     t0, t1, 1f
    csrw    sstatus, t0
1:
    addi    t0, sp, 64
    csrw    sscratch, t0
    ld      t0, 32(sp)
    ld      t1, 40(sp)
    ld      t2, 48(sp)
    ld      sp, 16(sp)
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

/* ==================== Out-of-line Fast Syscall Handlers (Step 3c) ==================== */

/* Direct pipe read/write fast call: skips fast_syscall_dispatch & fd lookup.
 * Inputs: t1 = cur, t2 = file_t *f (FILE_TYPE_PIPE), a0 = fd, a1 = ubuf, a2 = len, a7 = sysno. */
.balign 16
_rv_fast_pipe:
    ld      t0, 56(t1)              /* cur->mm */
    beqz    t0, .Lrv_pipe_c_go
    blez    a2, .Lrv_pipe_c_go      /* len <= 0 */
    li      t0, 4096
    bltu    a1, t0, .Lrv_pipe_c_go
    srli    t0, a1, 13
    addi    t0, t0, 1
    srli    t0, t0, 25
    bnez    t0, .Lrv_pipe_c_go      /* a1 >= 0x3FFFFFE000 */
    addi    t0, a7, -63             /* SYS_read */
    beqz    t0, .Lrv_pipe_rd
    addi    t0, a7, -64             /* SYS_write */
    bnez    t0, .Lrv_pipe_c_go
    lbu     t0, 40(t2)              /* f->pipe_is_write */
    beqz    t0, .Lrv_pipe_c_go
    lwu     t0, 4(t2)               /* f->flags */
    andi    t0, t0, 3
    addi    t0, t0, -1              /* O_WRONLY */
    bnez    t0, .Lrv_pipe_c_go
    lwu     t0, 4(t2)
    srli    t0, t0, 21
    andi    t0, t0, 1               /* O_PATH */
    bnez    t0, .Lrv_pipe_c_go

    /* Pure-asm leaf fast path for small (1B / aligned 4B) non-blocking pipe write
     * with direct inline fast_waiter wakeup (hot path for lat_pipe & lat_ctx). */
    addi    t0, a2, -1
    beqz    t0, .Lrv_pw_leaf_go
    addi    t0, a2, -4
    bnez    t0, .Lrv_pw_c_call
    andi    t0, a1, 3
    bnez    t0, .Lrv_pw_c_call
.Lrv_pw_leaf_go:
    ld      t0, 32(t2)              /* p = f->pipe */
    beqz    t0, .Lrv_pw_c_call

    /* 64B frame (total 96B below kernel_sp; orig t0..t2 @ 64..80(sp)) */
    addi    sp, sp, -64
    sd      t3, 24(sp)
    sd      t4, 32(sp)
    sd      t5, 40(sp)
    sd      t6, 48(sp)
    sd      t2, 56(sp)              /* save f for rare C bail */
    csrr    t3, sepc
    sd      t3, 0(sp)
    csrr    t3, sstatus
    sd      t3, 8(sp)
    csrrw   t3, sscratch, zero
    sd      t3, 16(sp)              /* user_sp */

    lwu     t3, 40(t0)              /* p->readers */
    beqz    t3, .Lrv_pw_c_fb
    lwu     t3, 48(t0)              /* p->zc_cnt */
    bnez    t3, .Lrv_pw_c_fb
    ld      t3, 32(t0)              /* count = p->count */
    ld      t4, 8(t0)               /* cap = p->cap */
    add     t5, t3, a2              /* count + len */
    bgtu    t5, t4, .Lrv_pw_c_fb
    beqz    t3, 1f                  /* count == 0 resets head=tail=0 (always aligned) */
    ld      t5, 24(t0)              /* tail */
    sub     t6, t4, t5
    bltu    t6, a2, .Lrv_pw_c_fb    /* wrap -> C */
    addi    t6, a2, -1
    beqz    t6, 1f
    andi    t6, t5, 3
    bnez    t6, .Lrv_pw_c_fb        /* unaligned 4B pipe tail -> C */
1:
    /* Read user byte/u32 BEFORE mutating any pipe/scheduler state */
    la      t3, .Lrv_pw_fault
    la      t4, g_uaccess_fixup_pc
    sd      t3, 0(t4)
    addi    t3, a2, -1
    bnez    t3, 2f
    lbu     t2, 0(a1)
    j       3f
2:
    lwu     t2, 0(a1)
3:
    sd      zero, 0(t4)             /* disarm g_uaccess_fixup_pc */

    la      t5, g_sched_hot
    lwu     t3, 36(t5)              /* g_sched_hot.sm_multi_wait */
    bnez    t3, .Lrv_pw_c_fb
    ld      t6, 56(t0)              /* w = p->fast_waiter */
    beqz    t6, .Lrv_pw_no_waiter

    /* Validate all fast-wake invariants BEFORE committing */
    lwu     t3, 32(t5)              /* g_sched_hot.rt_runnable_cnt */
    bnez    t3, .Lrv_pw_c_fb
    lwu     t3, 40(t6)              /* w->state == PROC_SLEEPING (3) */
    addi    t3, t3, -3
    bnez    t3, .Lrv_pw_c_fb
    lw      t3, 1988(t6)            /* w->sched_priority */
    bnez    t3, .Lrv_pw_c_fb
    ld      t3, 1968(t6)            /* w->sleep_until_ns */
    bnez    t3, .Lrv_pw_c_fb
    lbu     t3, 1998(t6)            /* w->wait_chan_cnt */
    bnez    t3, .Lrv_pw_c_fb
    ld      t3, 2000(t6)            /* itimer_expire_ns[0..2] */
    ld      t4, 2008(t6)
    or      t3, t3, t4
    ld      t4, 2016(t6)
    or      t3, t3, t4
    bnez    t3, .Lrv_pw_c_fb
    lwu     t3, 1992(t6)            /* w->weight == NICE0_WEIGHT (1024) */
    addi    t3, t3, -1024
    bnez    t3, .Lrv_pw_c_fb
    ld      t3, 1976(t6)            /* w->slice_ns != 0 */
    beqz    t3, .Lrv_pw_c_fb
    ld      t3, 8(t5)               /* g_sched_hot.next_timer_ns */
    ld      t4, 1960(t1)            /* cur->last_run_ns */
    sub     t3, t3, t4
    li      t4, 1020000
    bgtu    t3, t4, .Lrv_pw_c_fb    /* timer expired / 0 / NO_HZ_FULL -> C rearm */

    /* Check group division avoidance: effective_weight == 1024 iff new_ag <= 1 || new_grp_n <= 1 */
    lw      t3, 1984(t6)            /* grp = w->sched_group */
    blez    t3, .Lrv_pw_wake_commit
    lhu     t4, 1996(t6)            /* widx = w->proc_idx */
    slli    t4, t4, 2
    la      t1, g_tracked_grp
    add     t1, t1, t4
    lw      t1, 0(t1)               /* old_grp = g_tracked_grp[widx] */
    beq     t1, t3, .Lrv_pw_grp_same
    bnez    t1, .Lrv_pw_c_fb        /* different group -> C */
    andi    t3, t3, 255
    slli    t3, t3, 1
    la      t4, g_grp_cnt
    add     t4, t4, t3
    lhu     t3, 0(t4)               /* cnt = g_grp_cnt[gh] */
    beqz    t3, .Lrv_pw_wake_commit /* cnt==0 => new_grp_n==1 => no div */
    lwu     t4, 40(t5)              /* ag = g_sched_hot.active_groups */
    li      t1, 1
    bgtu    t4, t1, .Lrv_pw_c_fb
    j       .Lrv_pw_wake_commit
.Lrv_pw_grp_same:
    lwu     t4, 40(t5)
    li      t1, 1
    bleu    t4, t1, .Lrv_pw_wake_commit
    andi    t3, t3, 255
    slli    t3, t3, 1
    la      t4, g_grp_cnt
    add     t4, t4, t3
    lhu     t3, 0(t4)
    bgtu    t3, t1, .Lrv_pw_c_fb

.Lrv_pw_wake_commit:
    /* Commit point (zero bails possible): write pipe + wake fast_waiter w (t6) */
    ld      t3, 32(t0)              /* count */
    ld      t1, 0(t0)               /* data */
    bnez    t3, 10f
    sd      zero, 16(t0)            /* head = 0 */
    sd      a2, 24(t0)              /* tail = len (cap >= 4096) */
    sd      a2, 32(t0)              /* count = len */
    j       11f
10:
    ld      t4, 24(t0)              /* tail */
    add     t1, t1, t4              /* data + tail */
    add     t4, t4, a2
    add     t3, t3, a2
    sd      t3, 32(t0)              /* p->count = count + len */
    ld      t3, 8(t0)               /* cap */
    addi    t3, t3, -1
    and     t4, t4, t3
    sd      t4, 24(t0)              /* p->tail */
11:
    addi    t3, a2, -1
    bnez    t3, 12f
    sb      t2, 0(t1)
    j       13f
12:
    sw      t2, 0(t1)
13:
    sd      zero, 56(t0)            /* p->fast_waiter = NULL */
    sd      zero, 1928(t6)          /* w->fast_pipe = NULL */
    sd      zero, 1936(t6)          /* w->wait_chan = NULL */
    li      t1, 1
    sb      t1, 1999(t6)            /* w->io_boost = 1 */
    sw      t1, 40(t6)              /* w->state = PROC_RUNNABLE (1) */

    ld      t2, 1944(t6)            /* w->vruntime */
    ld      t3, 0(t5)               /* g_sched_hot.min_vruntime */
    bgeu    t2, t3, 14f
    mv      t2, t3
    sd      t2, 1944(t6)
14:
    li      t3, 4000000             /* BOOST_SLICE_NS */
    add     t2, t2, t3
    sd      t2, 1952(t6)            /* w->vdeadline */

    lhu     t2, 1996(t6)            /* widx = w->proc_idx */
    srli    t3, t2, 6               /* word = widx >> 6 */
    slli    t4, t3, 3
    la      t0, g_bm_runnable
    add     t0, t0, t4
    ld      t4, 0(t0)
    sll     t1, t1, t2              /* 1ULL << (widx & 63) */
    or      t4, t4, t1
    sd      t4, 0(t0)
    li      t1, 1
    sllw    t3, t1, t3              /* 1U << word */
    lwu     t4, 24(t5)              /* g_sched_hot.sm_runnable */
    or      t4, t4, t3
    sw      t4, 24(t5)
    lwu     t3, 28(t5)              /* g_sched_hot.runnable_cnt */
    addi    t3, t3, 1
    sw      t3, 28(t5)
    mv      t4, zero
    bne     t3, t1, 15f
    mv      t4, t6                  /* nc == 1 ? w : NULL */
15:
    sd      t4, 16(t5)              /* g_sched_hot.single_runnable */

    lw      t3, 1984(t6)            /* grp = w->sched_group */
    blez    t3, 17f
    slli    t4, t2, 2               /* widx * 4 */
    la      t0, g_tracked_grp
    add     t0, t0, t4
    lw      t4, 0(t0)
    beq     t4, t3, 17f
    sw      t3, 0(t0)               /* g_tracked_grp[widx] = grp */
    andi    t3, t3, 255
    slli    t3, t3, 1
    la      t0, g_grp_cnt
    add     t0, t0, t3
    lhu     t4, 0(t0)
    bnez    t4, 16f
    lwu     t1, 40(t5)
    addi    t1, t1, 1
    sw      t1, 40(t5)              /* g_sched_hot.active_groups++ */
16:
    addi    t4, t4, 1
    sh      t4, 0(t0)               /* g_grp_cnt[gh]++ */
17:
    mv      a0, a2
    j       .Lrv_pw_ret

.Lrv_pw_no_waiter:
    /* Confirm g_chan_waiters[chan_hash(p)] == 0 before skipping wakeup */
    srli    t3, t0, 4
    srli    t4, t0, 13
    xor     t3, t3, t4
    srli    t4, t0, 22
    xor     t3, t3, t4
    andi    t3, t3, 511
    slli    t3, t3, 1
    la      t4, g_chan_waiters
    add     t4, t4, t3
    lhu     t3, 0(t4)
    bnez    t3, .Lrv_pw_c_fb

    ld      t3, 32(t0)              /* count */
    ld      t1, 0(t0)               /* data */
    bnez    t3, 20f
    sd      zero, 16(t0)
    sd      a2, 24(t0)
    sd      a2, 32(t0)
    j       21f
20:
    ld      t4, 24(t0)
    add     t1, t1, t4
    add     t4, t4, a2
    add     t3, t3, a2
    sd      t3, 32(t0)
    ld      t3, 8(t0)
    addi    t3, t3, -1
    and     t4, t4, t3
    sd      t4, 24(t0)
21:
    addi    t3, a2, -1
    bnez    t3, 22f
    sb      t2, 0(t1)
    j       23f
22:
    sw      t2, 0(t1)
23:
    mv      a0, a2
    j       .Lrv_pw_ret

.Lrv_pw_fault:
    la      t4, g_uaccess_fixup_pc
    sd      zero, 0(t4)
    li      a0, -14
.Lrv_pw_ret:
    ld      t0, 0(sp)
    addi    t0, t0, 4
    csrw    sepc, t0
    ld      t0, 8(sp)
    csrr    t1, sstatus
    beq     t0, t1, 1f
    csrw    sstatus, t0
1:
    addi    t0, sp, 96
    csrw    sscratch, t0
    ld      t3, 24(sp)
    ld      t4, 32(sp)
    ld      t5, 40(sp)
    ld      t6, 48(sp)
    ld      t0, 64(sp)
    ld      t1, 72(sp)
    ld      t2, 80(sp)
    ld      sp, 16(sp)
    sret

.Lrv_pw_c_fb:
    ld      t0, 0(sp)
    csrr    t1, sepc
    beq     t0, t1, 1f
    csrw    sepc, t0
1:
    ld      t0, 8(sp)
    csrr    t1, sstatus
    beq     t0, t1, 2f
    csrw    sstatus, t0
2:
    ld      t0, 16(sp)
    csrw    sscratch, t0
    ld      t3, 24(sp)
    ld      t4, 32(sp)
    ld      t5, 40(sp)
    ld      t6, 48(sp)
    ld      t2, 56(sp)              /* restore f */
    la      t1, g_current
    ld      t1, 0(t1)               /* restore cur */
    addi    sp, sp, 64

.Lrv_pw_c_call:
    /* Build exact _rv_fast_c_go frame so FAST_SYSCALL_FALLBACK works seamlessly */
    addi    sp, sp, -128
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
    csrrw   t0, sscratch, zero
    sd      t0, 152(sp)             /* user_sp */

    mv      a3, a2                  /* len */
    mv      a2, a1                  /* ubuf */
    mv      a1, t2                  /* f */
    mv      a0, t1                  /* cur */
    addi    sp, sp, -16
    sd      x3, 0(sp)
    sd      x4, 8(sp)
    call    pipe_write_fast
    ld      x3, 0(sp)
    ld      x4, 8(sp)
    addi    sp, sp, 16
    j       _rv_fast_c_after_call

.Lrv_pipe_rd:
    lbu     t0, 40(t2)              /* !f->pipe_is_write */
    bnez    t0, .Lrv_pipe_c_go
    lwu     t0, 4(t2)               /* f->flags */
    andi    t0, t0, 3               /* O_RDONLY */
    bnez    t0, .Lrv_pipe_c_go
    lwu     t0, 4(t2)
    srli    t0, t0, 21
    andi    t0, t0, 1               /* O_PATH */
    bnez    t0, .Lrv_pipe_c_go

    /* Fast non-blocking leaf read when small (1B/4B) data is already buffered */
    ld      t0, 32(t2)              /* p = f->pipe */
    beqz    t0, .Lrv_pr_c_call
    ld      t0, 32(t0)              /* p->count */
    bltu    t0, a2, .Lrv_pr_c_call  /* empty or partial -> blocking C path (4 insns!) */
    addi    t0, a2, -1
    beqz    t0, .Lrv_pr_leaf_go
    addi    t0, a2, -4
    bnez    t0, .Lrv_pr_c_call
    andi    t0, a1, 3
    bnez    t0, .Lrv_pr_c_call
.Lrv_pr_leaf_go:
    /* 48B frame (total 80B below kernel_sp; matches _rv_leaf_sa_ret/_rv_leaf_sa_efault) */
    addi    sp, sp, -48
    sd      t3, 24(sp)
    sd      t4, 32(sp)
    sd      t5, 40(sp)
    csrr    t3, sepc
    sd      t3, 0(sp)
    csrr    t3, sstatus
    sd      t3, 8(sp)
    csrrw   t3, sscratch, zero
    sd      t3, 16(sp)              /* user_sp */

    ld      t0, 32(t2)              /* p = f->pipe */
    lwu     t3, 48(t0)              /* p->zc_cnt */
    bnez    t3, .Lrv_pr_c_fb
    la      t3, g_sched_hot
    lwu     t3, 36(t3)              /* g_sched_hot.sm_multi_wait */
    bnez    t3, .Lrv_pr_c_fb
    ld      t3, 32(t0)              /* count = p->count */
    ld      t4, 8(t0)               /* cap = p->cap */
    li      t5, 4096
    sub     t5, t4, t5              /* cap - PAGE_SIZE */
    bgeu    t3, t5, .Lrv_pr_c_fb    /* nearly full -> C may need to wake writer */
    ld      t5, 16(t0)              /* head = p->head */
    sub     t4, t4, t5              /* cap - head */
    bltu    t4, a2, .Lrv_pr_c_fb    /* wrap -> C */
    addi    t4, a2, -1
    beqz    t4, 1f
    andi    t4, t5, 3
    bnez    t4, .Lrv_pr_c_fb        /* unaligned 4B pipe head -> C */
1:
    ld      t4, 0(t0)               /* p->data */
    add     t4, t4, t5              /* p->data + head */
    addi    t1, a2, -1              /* past all bails; t1 reloaded in _rv_leaf_sa_ret */
    bnez    t1, 2f
    lbu     t1, 0(t4)
    j       3f
2:
    lwu     t1, 0(t4)
3:
    la      t4, _rv_leaf_sa_efault
    la      t2, g_uaccess_fixup_pc
    sd      t4, 0(t2)
    addi    t4, a2, -1
    bnez    t4, 4f
    sb      t1, 0(a1)
    j       5f
4:
    sw      t1, 0(a1)
5:
    sd      zero, 0(t2)             /* disarm g_uaccess_fixup_pc */
    sub     t3, t3, a2              /* count -= len */
    sd      t3, 32(t0)
    bnez    t3, 6f
    sd      zero, 16(t0)            /* head = 0 */
    sd      zero, 24(t0)            /* tail = 0 */
    mv      a0, a2
    j       _rv_leaf_sa_ret
6:
    add     t5, t5, a2              /* head + len */
    ld      t4, 8(t0)               /* cap */
    addi    t4, t4, -1
    and     t5, t5, t4
    sd      t5, 16(t0)              /* p->head */
    mv      a0, a2
    j       _rv_leaf_sa_ret

.Lrv_pr_c_fb:
    ld      t0, 0(sp)
    csrr    t3, sepc
    beq     t0, t3, 1f
    csrw    sepc, t0
1:
    ld      t0, 8(sp)
    csrr    t3, sstatus
    beq     t0, t3, 2f
    csrw    sstatus, t0
2:
    ld      t0, 16(sp)
    csrw    sscratch, t0
    ld      t3, 24(sp)
    ld      t4, 32(sp)
    ld      t5, 40(sp)
    addi    sp, sp, 48

.Lrv_pr_c_call:
    addi    sp, sp, -128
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
    csrrw   t0, sscratch, zero
    sd      t0, 152(sp)             /* user_sp */

    mv      a3, a2                  /* len */
    mv      a2, a1                  /* ubuf */
    mv      a1, t2                  /* f */
    mv      a0, t1                  /* cur */
    addi    sp, sp, -16
    sd      x3, 0(sp)
    sd      x4, 8(sp)
    call    pipe_read_fast
    ld      x3, 0(sp)
    ld      x4, 8(sp)
    addi    sp, sp, 16
    j       _rv_fast_c_after_call

.Lrv_pipe_c_go:
    j       _rv_fast_c_go

/* Pure-asm leaf fast path for SYS_fstat(fd, ubuf) on tmpfs & ext4 vnodes.
 * Inputs: t0 = vn (!= NULL), a1 = ubuf. */
.balign 16
_rv_leaf_fstat:
    andi    t1, a1, 7               /* 8-byte aligned user struct kstat */
    bnez    t1, .Lrv_fstat_c_go
    li      t1, 4096
    bltu    a1, t1, .Lrv_fstat_c_go
    srli    t1, a1, 13
    addi    t1, t1, 1
    srli    t1, t1, 25
    bnez    t1, .Lrv_fstat_c_go     /* a1 >= 0x3FFFFFE000 */
    ld      t1, 80(t0)              /* vn->ops */
    la      t2, g_tmpfs_ops
    beq     t1, t2, .Lrv_fstat_tmpfs
    la      t2, g_ext4_vnode_ops
    bne     t1, t2, .Lrv_fstat_c_go
    ld      t1, 96(t0)              /* ed = vn->fs_data */
    beqz    t1, .Lrv_fstat_szblk
    lwu     t2, 32(t1)              /* ed->raw.i_blocks_lo */
    j       .Lrv_fstat_write
.Lrv_fstat_tmpfs:
    ld      t1, 96(t0)              /* tn = vn->fs_data */
    beqz    t1, .Lrv_fstat_szblk
    lbu     t2, 44(t1)              /* tn->uses_pages */
    beqz    t2, .Lrv_fstat_szblk
    ld      t2, 8(t1)               /* tn->alloc_pages */
    slli    t2, t2, 3               /* * (4096 / 512) */
    j       .Lrv_fstat_write
.Lrv_fstat_szblk:
    ld      t2, 40(t0)              /* vn->size */
    addi    t2, t2, 511
    srli    t2, t2, 9
.Lrv_fstat_write:
    addi    sp, sp, -32             /* total 64B below kernel_sp; matches _rv_leaf_uac_ret */
    csrr    t1, sepc
    sd      t1, 0(sp)
    csrr    t1, sstatus
    sd      t1, 8(sp)
    csrrw   t1, sscratch, zero
    sd      t1, 16(sp)              /* user_sp */
    sd      t3, 24(sp)
    mv      t3, t0                  /* t3 = vn */
    la      t0, _rv_leaf_uac_efault_t3
    la      t1, g_uaccess_fixup_pc
    sd      t0, 0(t1)

    ld      t0, 24(t3)              /* st_dev */
    sd      t0,   0(a1)
    ld      t0,  0(t3)              /* st_ino */
    sd      t0,   8(a1)
    ld      t0,  8(t3)              /* st_mode | st_nlink */
    sd      t0,  16(a1)
    ld      t0, 16(t3)              /* st_uid | st_gid */
    sd      t0,  24(a1)
    ld      t0, 32(t3)              /* st_rdev */
    sd      t0,  32(a1)
    sd      zero, 40(a1)            /* __pad1 */
    ld      t0, 40(t3)              /* st_size */
    sd      t0,  48(a1)
    li      t0, 4096                /* st_blksize=4096 | __pad2=0 */
    sd      t0,  56(a1)
    sd      t2,  64(a1)             /* st_blocks */
    ld      t0, 48(t3)              /* st_atime_sec */
    sd      t0,  72(a1)
    sd      zero, 80(a1)            /* st_atime_nsec */
    ld      t0, 56(t3)              /* st_mtime_sec */
    sd      t0,  88(a1)
    sd      zero, 96(a1)            /* st_mtime_nsec */
    ld      t0, 64(t3)              /* st_ctime_sec */
    sd      t0, 104(a1)
    sd      zero, 112(a1)           /* st_ctime_nsec */
    sd      zero, 120(a1)           /* __unused[0..1] */

    sd      zero, 0(t1)             /* disarm g_uaccess_fixup_pc */
    li      a0, 0
    ld      t3, 24(sp)
    j       _rv_leaf_uac_ret

.Lrv_fstat_c_go:
    j       _rv_fast_c_go

/* Pure-asm leaf fast path for SYS_openat(a0=dirfd, a1=upath, a2=flags, a3=mode) on tmpfs O_CREAT.
 * Inputs: t1 = cur. */
.balign 16
_rv_leaf_openat:
    andi    t0, a2, 0x40            /* O_CREAT */
    beqz    t0, .Lrv_open_c_go
    li      t0, 0x210000            /* O_PATH | O_DIRECTORY (also covers O_TMPFILE) */
    and     t0, a2, t0
    bnez    t0, .Lrv_open_c_go
    lwu     t0, 28(t1)              /* cur->fsuid == 0 */
    bnez    t0, .Lrv_open_c_go
    li      t0, 4096
    bltu    a1, t0, .Lrv_open_c_go
    srli    t0, a1, 13
    addi    t0, t0, 1
    srli    t0, t0, 25
    bnez    t0, .Lrv_open_c_go      /* a1 >= 0x3FFFFFE000 */
    la      t2, g_last_dir
    ld      t0, 152(t2)             /* g_last_dir.fast_dir_tn (tmpfs_rw, !fs_flags, !inotify, !xattr) */
    beqz    t0, .Lrv_open_c_go
    lhu     t0, 184(t2)             /* prefix_len = path_len + 1 (>= 3) */
    slli    t2, a1, 52
    srli    t2, t2, 52
    add     t2, t2, t0
    li      t0, 4087                /* (a1 & 4095) + prefix_len + 8 <= 4095 */
    bgtu    t2, t0, .Lrv_open_c_go
    /* Check fdt->first_free_fd is strictly valid & empty before frame push */
    ld      t2, 64(t1)              /* cur->fdt */
    beqz    t2, .Lrv_open_c_go
    li      t0, 8192
    add     t0, t2, t0
    lw      t0, 72(t0)              /* fd = fdt->first_free_fd */
    li      t2, 512
    bgeu    t0, t2, .Lrv_open_c_go
    ld      t2, 1784(t1)            /* cur->rlimits[RLIMIT_NOFILE].rlim_cur */
    bgeu    t0, t2, .Lrv_open_c_go
    ld      t2, 64(t1)
    slli    t0, t0, 4
    add     t2, t2, t0
    ld      t2, 0(t2)               /* fdt->entries[fd].file */
    bnez    t2, .Lrv_open_c_go

    /* Allocate 80B frame (total 112B below kernel_sp; orig t0..t2 @ 80..96) */
    addi    sp, sp, -80
    sd      t3, 24(sp)
    sd      t4, 32(sp)
    sd      t5, 40(sp)
    sd      t6, 48(sp)
    sd      s0, 56(sp)
    sd      s1, 64(sp)
    csrr    t3, sepc
    sd      t3, 0(sp)
    csrr    t3, sstatus
    sd      t3, 8(sp)
    csrrw   t3, sscratch, zero
    sd      t3, 16(sp)              /* user_sp */

    mv      s0, t1                  /* s0 = cur */
    la      t1, g_last_dir
    ld      s1, 16(t1)              /* s1 = dir_vn */
    la      t3, .Lrv_open_fault
    la      t5, g_uaccess_fixup_pc
    sd      t3, 0(t5)

    /* Fast overlapping-8B prefix match for prefix_len <= 16 */
    lhu     t2, 184(t1)             /* plen = g_last_dir.prefix_len (>= 3) */
    li      t6, 8
    bltu    t2, t6, .Lrv_op_pfx_lt8
    li      t6, 16
    bgtu    t2, t6, .Lrv_op_pfx_long
    ld      t3, 0(a1)
    ld      t4, 160(t1)             /* prefix_w0 */
    bne     t3, t4, .Lrv_open_c_fb_disarm
    lhu     t6, 186(t1)             /* prefix_tail_off = plen - 8 */
    add     t0, a1, t6
    ld      t3, 0(t0)
    ld      t4, 168(t1)             /* prefix_tail */
    bne     t3, t4, .Lrv_open_c_fb_disarm
    addi    t0, t0, 8               /* t0 = a1 + plen */
    j       4f
.Lrv_op_pfx_lt8:
    ld      t3, 0(a1)
    ld      t4, 176(t1)             /* prefix_mask */
    and     t3, t3, t4
    ld      t4, 160(t1)             /* prefix_w0 */
    bne     t3, t4, .Lrv_open_c_fb_disarm
    add     t0, a1, t2              /* t0 = a1 + plen */
    j       4f
.Lrv_op_pfx_long:
    mv      t0, a1                  /* usrc */
    mv      t3, t2                  /* rem = plen */
    addi    t2, t1, 24              /* &g_last_dir.path[0] */
    mv      t1, t3                  /* rem */
    li      t6, 8
1:
    bltu    t1, t6, 2f
    ld      t3, 0(t0)
    ld      t4, 0(t2)
    bne     t3, t4, .Lrv_open_c_fb_disarm
    addi    t0, t0, 8
    addi    t2, t2, 8
    addi    t1, t1, -8
    j       1b
2:
    li      t6, 4
    bltu    t1, t6, 3f
    lwu     t3, 0(t0)
    lwu     t4, 0(t2)
    bne     t3, t4, .Lrv_open_c_fb_disarm
    addi    t0, t0, 4
    addi    t2, t2, 4
    addi    t1, t1, -4
3:
    beqz    t1, 4f
    lbu     t3, 0(t0)
    lbu     t4, 0(t2)
    bne     t3, t4, .Lrv_open_c_fb_disarm
    addi    t0, t0, 1
    addi    t2, t2, 1
    addi    t1, t1, -1
    bnez    t1, 3b
4:
    /* SWAR 1..8B leaf extract */
    ld      t1, 0(t0)
    li      t2, 0x01010101
    slli    t3, t2, 32
    or      t2, t2, t3              /* 0x0101010101010101 */
    slli    t3, t2, 7               /* 0x8080808080808080 */
    sub     t4, t1, t2
    not     t6, t1
    and     t4, t4, t6
    and     t4, t4, t3              /* zero_mask */
    bnez    t4, 5f
    lbu     t6, 8(t0)
    sd      zero, 0(t5)             /* disarm g_uaccess_fixup_pc */
    bnez    t6, .Lrv_open_c_fb
    li      t4, 8                   /* t4 = nlen = 8, t1 = w0 */
    j       6f
5:
    sd      zero, 0(t5)             /* disarm g_uaccess_fixup_pc */
    neg     t6, t4
    and     t6, t4, t6
    srli    t6, t6, 7
    addi    t6, t6, -1
    beqz    t6, .Lrv_open_c_fb
    and     t1, t1, t6              /* t1 = w0 */
    and     t4, t6, t2
    mul     t4, t4, t2
    srli    t4, t4, 56              /* t4 = nlen (1..7) */
6:
    /* Reject '/' in leaf, ".", and ".." */
    li      t5, 0x2F
    mul     t5, t2, t5
    xor     t5, t1, t5
    sub     t6, t5, t2
    not     t5, t5
    and     t6, t6, t5
    and     t6, t6, t3
    bnez    t6, .Lrv_open_c_fb
    addi    t5, t1, -0x2E
    beqz    t5, .Lrv_open_c_fb
    li      t5, 0x2E2E
    beq     t1, t5, .Lrv_open_c_fb

    /* Compute h = tmpfs_hash_w0(w0) into t6; walk dir_tn->dir_ht[h & 4095] or dir_tn->children */
    srli    t6, t1, 32
    xor     t6, t1, t6
    li      t2, 0x27D4EB2D
    mul     t6, t6, t2
    srli    t6, t6, 20
    srli    t2, t6, 8
    xor     t6, t6, t2              /* t6 = hash (32b) */
    ld      t2, 96(s1)              /* t2 = dir_tn */
    ld      t3, 24(t2)              /* dir_tn->dir_ht */
    beqz    t3, 70f
    slli    t0, t6, 52
    srli    t0, t0, 49              /* (h & 4095) * 8 */
    add     t3, t3, t0              /* t3 = hp = &dir_ht[bucket] */
7:
    ld      t0, 0(t3)               /* de = *hp */
    beqz    t0, .Lrv_open_create
    ld      t5, 8(t0)               /* de->name_w0 */
    bne     t5, t1, 8f
    lhu     t5, 4(t0)               /* de->name_len */
    beq     t5, t4, .Lrv_open_found
8:
    addi    t3, t0, 40              /* hp = &de->hnext */
    j       7b
70:
    ld      t0, 16(t2)              /* de = dir_tn->children (t3 == 0 signals no dir_ht) */
71:
    beqz    t0, 73f
    ld      t5, 8(t0)               /* de->name_w0 */
    bne     t5, t1, 72f
    lhu     t5, 4(t0)               /* de->name_len */
    beq     t5, t4, .Lrv_open_found
72:
    ld      t0, 24(t0)              /* de = de->next */
    j       71b
73:
    lwu     t5, 40(t2)              /* dir_tn->dir_cnt */
    li      t0, 15                  /* TMPFS_DIR_HT_THRESH - 1 */
    bgeu    t5, t0, .Lrv_open_c_fb  /* 16th entry grows dir_ht in C */
    j       .Lrv_open_create

.Lrv_open_found:
    /* Existing dirent t0: check O_EXCL, S_IFREG, O_TRUNC, g_file_free */
    andi    t5, a2, 0x80            /* O_EXCL */
    bnez    t5, .Lrv_open_eexist
    ld      t0, 16(t0)              /* vn = de->vn */
    beqz    t0, .Lrv_open_c_fb
    lwu     t5, 8(t0)               /* vn->mode */
    srli    t5, t5, 12
    addi    t5, t5, -8              /* S_IFREG */
    bnez    t5, .Lrv_open_c_fb
    la      t5, g_file_free
    ld      t5, 0(t5)
    beqz    t5, .Lrv_open_c_fb
    andi    t5, a2, 0x200           /* O_TRUNC */
    beqz    t5, .Lrv_open_found_ok
    ld      t5, 40(t0)              /* vn->size == 0 */
    ld      t6, 120(t0)             /* ro_cached.. */
    or      t5, t5, t6
    bnez    t5, .Lrv_open_c_fb
    ld      t5, 96(t0)              /* ctn */
    beqz    t5, .Lrv_open_c_fb
    ld      t5, 8(t5)               /* ctn->alloc_pages == 0 */
    bnez    t5, .Lrv_open_c_fb
    la      t5, g_rt_sec_valid
    lbu     t5, 0(t5)
    beqz    t5, .Lrv_open_c_fb
    rdtime  t5
    la      t6, g_rt_next_sec_ticks
    ld      t6, 0(t6)
    sub     t6, t6, t5
    blez    t6, .Lrv_open_c_fb
    la      t5, g_rt_sec_cached
    ld      t5, 0(t5)
    sd      t5, 56(t0)              /* vn->mtime = now */
    sd      t5, 64(t0)              /* vn->ctime = now */
.Lrv_open_found_ok:
    lwu     t5, 72(t0)
    addi    t5, t5, 1
    sw      t5, 72(t0)              /* vn->refcount++ */
    j       .Lrv_open_alloc_file

.Lrv_open_create:
    /* Check all pools & realtime sec cache BEFORE mutating any state */
    la      t5, g_tmpfs_obj_free
    ld      t0, 0(t5)
    beqz    t0, .Lrv_open_c_fb
    la      t5, g_tmpfs_de_free
    ld      t5, 0(t5)
    beqz    t5, .Lrv_open_c_fb
    la      t5, g_file_free
    ld      t5, 0(t5)
    beqz    t5, .Lrv_open_c_fb
    la      t5, g_rt_sec_valid
    lbu     t5, 0(t5)
    beqz    t5, .Lrv_open_c_fb
    rdtime  t5
    la      t0, g_rt_next_sec_ticks
    ld      t0, 0(t0)
    sub     t0, t0, t5
    blez    t0, .Lrv_open_c_fb

    /* Commit point: pop obj (vn in t0) and de (t5), populate & link */
    sd      t4, 72(sp)              /* save nlen */
    la      t4, g_tmpfs_obj_free
    ld      t0, 0(t4)               /* t0 = vn = &obj->vn */
    ld      t5, 144(t0)             /* obj->tn.children = next free */
    sd      t5, 0(t4)
    sd      zero, 144(t0)           /* obj->tn.children = NULL */
    sd      s1, 160(t0)             /* obj->tn.parent = dir_vn */

    la      t4, g_tmpfs_de_free
    ld      t5, 0(t4)               /* t5 = de */
    sw      t6, 0(t5)               /* de->hash = h */
    ld      t6, 24(t5)              /* de->next */
    sd      t6, 0(t4)               /* g_tmpfs_de_free = de->next */
    ld      t6, 72(sp)              /* nlen */
    sh      t6, 4(t5)               /* de->name_len = nlen */
    sd      t1, 8(t5)               /* de->name_w0 = w0 */
    sd      t0, 16(t5)              /* de->vn = vn */
    sd      t1, 48(t5)              /* de->name[0..7] = w0 */
    sb      zero, 56(t5)            /* de->name[8] = '\0' */
    sd      zero, 40(t5)            /* de->hnext = NULL */
    beqz    t3, 10f
    sd      t5, 0(t3)               /* *hp = de */
10:
    sd      zero, 32(t5)            /* de->prev = NULL */
    ld      t3, 16(t2)              /* old_head = dir_tn->children */
    sd      t3, 24(t5)              /* de->next = old_head */
    beqz    t3, 1f
    sd      t5, 32(t3)              /* old_head->prev = de */
1:
    sd      t5, 16(t2)              /* dir_tn->children = de */
    lwu     t3, 40(t2)
    addi    t3, t3, 1
    sw      t3, 40(t2)              /* dir_tn->dir_cnt++ */

    /* Populate new tmpfs vnode_t */
    la      t3, g_tmpfs_next_ino
    ld      t4, 0(t3)
    addi    t5, t4, 1
    sd      t5, 0(t3)
    sd      t4, 0(t0)               /* vn->ino */
    lwu     t5, 1640(s0)            /* cur->umask */
    not     t5, t5
    and     t6, a3, t5              /* mode & ~umask */
    slli    t6, t6, 52
    srli    t6, t6, 52              /* & 0xFFF */
    li      t5, 0x8000              /* S_IFREG */
    or      t6, t6, t5
    sw      t6, 8(t0)               /* vn->mode */
    li      t5, 1
    sw      t5, 12(t0)              /* vn->nlink = 1 */
    sw      zero, 16(t0)            /* vn->uid = 0 */
    lwu     t5, 8(s1)               /* dir_vn->mode */
    andi    t5, t5, 0x400           /* S_ISGID (02000) */
    bnez    t5, 2f
    lwu     t5, 1644(s0)            /* cur->fsgid */
    j       3f
2:
    lwu     t5, 20(s1)              /* dir_vn->gid */
3:
    sw      t5, 20(t0)              /* vn->gid */
    ld      t5, 24(s1)
    sd      t5, 24(t0)              /* vn->dev = dir_vn->dev */
    sd      zero, 40(t0)            /* vn->size = 0 */
    la      t3, g_rt_sec_cached
    ld      t5, 0(t3)
    sd      t5, 48(t0)              /* vn->atime = now */
    sd      t5, 56(t0)              /* vn->mtime = now */
    sd      t5, 64(t0)              /* vn->ctime = now */
    li      t5, 2
    sd      t5, 72(t0)              /* vn->refcount=2, fast_dev=0, unlink_dirty=0, _vn_pad0=0 */

.Lrv_open_alloc_file:
    /* t0 = vn, t1 = w0, s0 = cur; pop file_t from g_file_free */
    la      t3, g_file_free
    ld      t2, 0(t3)               /* t2 = tf */
    ld      t4, 24(t2)              /* next free */
    sd      t4, 0(t3)
    sw      zero, 0(t2)             /* tf->type = FILE_TYPE_VNODE */
    sw      a2, 4(t2)               /* tf->flags = flags */
    li      t3, 1
    sw      t3, 8(t2)               /* tf->refcount = 1 */
    andi    t3, a2, 0x400           /* O_APPEND */
    beqz    t3, 1f
    ld      t3, 40(t0)              /* vn->size */
1:
    sd      t3, 16(t2)              /* tf->offset */
    sd      t0, 24(t2)              /* tf->vn = vn */
    la      t3, g_mount_gen
    lwu     t3, 0(t3)
    sw      t3, 172(t2)             /* tf->mount_gen */
    la      t4, g_last_dir
    ld      t3, 8(t4)
    sd      t3, 176(t2)             /* tf->mount_flags = g_last_dir.mflags */

    /* Copy g_last_dir.path[0..dlen] (8B chunks) + w0 + '\0' into tf->path (+184) */
    lhu     t3, 4(t4)               /* dlen */
    addi    t3, t3, 1               /* dlen + 1 */
    addi    t5, t4, 24              /* src = &g_last_dir.path[0] */
    addi    t6, t2, 184             /* dst = &tf->path[0] */
    add     t4, t6, t3              /* dst + dlen + 1 */
2:
    ld      t0, 0(t5)
    sd      t0, 0(t6)
    addi    t5, t5, 8
    addi    t6, t6, 8
    addi    t3, t3, -8
    bgtz    t3, 2b
    sd      t1, 0(t4)               /* tf->path[dlen+1..dlen+8] = w0 */
    sb      zero, 8(t4)             /* NUL terminate */

    /* Install tf into cur->fdt->entries[first_free_fd] */
    ld      t0, 64(s0)              /* fdt */
    li      t3, 8192
    add     t3, t0, t3              /* &fdt->vnode_mask[0] */
    lw      a0, 72(t3)              /* a0 = fd = first_free_fd */
    slli    t4, a0, 4
    add     t4, t0, t4              /* &fdt->entries[fd] */
    sd      t2, 0(t4)               /* entries[fd].file = tf */
    srli    t5, a2, 19
    andi    t5, t5, 1               /* (flags & O_CLOEXEC) ? FD_CLOEXEC : 0 */
    sw      t5, 8(t4)
    srli    t4, a0, 6
    slli    t4, t4, 3
    add     t4, t3, t4              /* &vnode_mask[fd >> 6] */
    ld      t5, 0(t4)
    li      t6, 1
    sll     t6, t6, a0
    or      t5, t5, t6
    sd      t5, 0(t4)
    addi    t4, a0, 1
    sw      t4, 72(t3)              /* first_free_fd = fd + 1 */
    lw      t5, 68(t3)              /* max_fd */
    bge     t5, t4, .Lrv_open_ret
    sw      t4, 68(t3)              /* max_fd = fd + 1 */
    j       .Lrv_open_ret

.Lrv_open_eexist:
    li      a0, -17
    j       .Lrv_open_ret

.Lrv_open_fault:
    la      t5, g_uaccess_fixup_pc
    sd      zero, 0(t5)
    li      a0, -14
.Lrv_open_ret:
    ld      t0, 0(sp)
    addi    t0, t0, 4
    csrw    sepc, t0
    ld      t0, 8(sp)
    csrr    t1, sstatus
    beq     t0, t1, 1f
    csrw    sstatus, t0
1:
    addi    t0, sp, 112
    csrw    sscratch, t0
    ld      t3, 24(sp)
    ld      t4, 32(sp)
    ld      t5, 40(sp)
    ld      t6, 48(sp)
    ld      s0, 56(sp)
    ld      s1, 64(sp)
    ld      t0, 80(sp)
    ld      t1, 88(sp)
    ld      t2, 96(sp)
    ld      sp, 16(sp)
    sret

.Lrv_open_c_fb_disarm:
    sd      zero, 0(t5)
.Lrv_open_c_fb:
    ld      t0, 0(sp)
    csrr    t1, sepc
    beq     t0, t1, 1f
    csrw    sepc, t0
1:
    ld      t0, 8(sp)
    csrr    t1, sstatus
    beq     t0, t1, 2f
    csrw    sstatus, t0
2:
    ld      t0, 16(sp)
    csrw    sscratch, t0
    ld      t3, 24(sp)
    ld      t4, 32(sp)
    ld      t5, 40(sp)
    ld      t6, 48(sp)
    ld      s0, 56(sp)
    ld      s1, 64(sp)
    addi    sp, sp, 80
.Lrv_open_c_go:
    j       _rv_fast_c_go

/* Pure-asm leaf fast path for SYS_rt_sigreturn (Tag 7).
 * Inputs: t1 = cur, sscratch = user_sp, sp = kernel_sp - 32 (orig t0..t2 @ 0..16(sp)). */
.balign 16
_rv_leaf_rt_sigreturn:
    ld      t0, 56(t1)              /* cur->mm */
    beqz    t0, .Lrv_sigret_bail_raw
    csrr    t2, sscratch            /* t2 = usp = user_sp */
    li      t0, 4096
    bltu    t2, t0, .Lrv_sigret_bail_raw
    srli    t0, t2, 13
    addi    t0, t0, 1
    srli    t0, t0, 25
    bnez    t0, .Lrv_sigret_bail_raw /* usp >= 0x3FFFFFE000 */

    /* Allocate 32B frame (total 64B below kernel_sp; orig t0..t2 @ 32..48(sp)) */
    addi    sp, sp, -32
    csrr    t0, sepc
    sd      t0, 0(sp)
    csrr    t0, sstatus
    sd      t0, 8(sp)
    csrrw   t0, sscratch, zero
    sd      t0, 16(sp)              /* user_sp = usp */
    sd      t1, 24(sp)              /* cur */

    la      t0, .Lrv_sigret_fault
    la      t1, g_uaccess_fixup_pc
    sd      t0, 0(t1)

    /* Probe both high page (+1088/+1096) and low page (+144) & verify magic BEFORE mutating state */
    ld      t0, 1088(t2)            /* magic */
    la      t1, _rv_sigframe_magic_lit
    ld      t1, 0(t1)
    bne     t0, t1, .Lrv_sigret_fault
    ld      t0, 1096(t2)            /* saved_status (high page) */
    ld      t1, 144(t2)             /* uc_stack_sp (low page) */

    /* Commit point: all offsets 144..1096 are mapped and readable with interrupts off */
    /* Restore sstatus = (saved_status & ~0x102) | 0x40020, clearing FS if currently Off */
    li      t1, 0x102
    not     t1, t1
    and     t0, t0, t1
    li      t1, 0x40020
    or      t0, t0, t1
    ld      t1, 8(sp)               /* cur sstatus */
    srli    t1, t1, 13
    andi    t1, t1, 3
    bnez    t1, 1f
    li      t1, 0x6000
    not     t1, t1
    and     t0, t0, t1              /* FS = Off (g_fpu_owner != cur) */
1:
    csrr    t1, sstatus
    beq     t0, t1, 2f
    csrw    sstatus, t0
2:
    ld      t0, 304(t2)             /* uc.mc_gregs[0] = saved sepc */
    csrw    sepc, t0

    /* Restore cur->sig_mask */
    ld      t0, 168(t2)             /* uc_sigmask[0] */
    li      t1, 0x40100             /* SIGKILL | SIGSTOP */
    not     t1, t1
    and     t0, t0, t1
    ld      t1, 24(sp)              /* cur */
    sd      t0, 72(t1)              /* cur->sig_mask */

    /* Restore cur->sas_ss_* */
    lw      t0, 152(t2)             /* uc_stack_flags */
    andi    t0, t0, 2               /* SS_DISABLE */
    beqz    t0, 3f
    sd      zero, 1656(t1)          /* sas_ss_sp = 0 */
    sd      zero, 1664(t1)          /* sas_ss_size = 0 */
    li      t0, 2
    sw      t0, 1652(t1)            /* sas_ss_flags = SS_DISABLE */
    j       4f
3:
    ld      t0, 160(t2)             /* uc_stack_size */
    li      t1, 2048                /* MINSIGSTKSZ */
    bltu    t0, t1, 4f
    ld      t1, 24(sp)              /* cur */
    sd      t0, 1664(t1)            /* sas_ss_size */
    ld      t0, 144(t2)
    sd      t0, 1656(t1)            /* sas_ss_sp */
    lwu     t0, 152(t2)
    srli    t0, t0, 31
    slli    t0, t0, 31              /* uc_stack_flags & SS_AUTODISARM (bit 31) */
    sw      t0, 1652(t1)            /* sas_ss_flags */
4:
    /* Restore all user GPRs directly from usp + 312..552 */
    ld      x1,  312(t2)
    ld      x3,  328(t2)
    ld      x4,  336(t2)
    ld      x8,  368(t2)
    ld      x9,  376(t2)
    ld      x10, 384(t2)
    ld      x11, 392(t2)
    ld      x12, 400(t2)
    ld      x13, 408(t2)
    ld      x14, 416(t2)
    ld      x15, 424(t2)
    ld      x16, 432(t2)
    ld      x17, 440(t2)
    ld      x18, 448(t2)
    ld      x19, 456(t2)
    ld      x20, 464(t2)
    ld      x21, 472(t2)
    ld      x22, 480(t2)
    ld      x23, 488(t2)
    ld      x24, 496(t2)
    ld      x25, 504(t2)
    ld      x26, 512(t2)
    ld      x27, 520(t2)
    ld      x28, 528(t2)
    ld      x29, 536(t2)
    ld      x30, 544(t2)
    ld      x31, 552(t2)

    /* Disarm fixup, restore sscratch = kernel_sp, restore sp & t0..t2 last */
    la      t0, g_uaccess_fixup_pc
    sd      zero, 0(t0)
    addi    t0, sp, 64
    csrw    sscratch, t0
    ld      sp,  320(t2)            /* user x2 (sp) */
    ld      t0,  344(t2)            /* user x5 (t0) */
    ld      t1,  352(t2)            /* user x6 (t1) */
    ld      t2,  360(t2)            /* user x7 (t2) */
    sret

.Lrv_sigret_fault:
    la      t0, g_uaccess_fixup_pc
    sd      zero, 0(t0)
    ld      t0, 0(sp)
    csrr    t1, sepc
    beq     t0, t1, 1f
    csrw    sepc, t0
1:
    ld      t0, 8(sp)
    csrr    t1, sstatus
    beq     t0, t1, 2f
    csrw    sstatus, t0
2:
    ld      t0, 16(sp)
    csrw    sscratch, t0
    addi    sp, sp, 32
.Lrv_sigret_bail_raw:
    j       _rv_fast_bail

/* Pure-asm leaf fast path for SYS_kill(a0=pid, a1=sig) self-signal delivery (Tag 8).
 * Inputs: t1 = cur, a0 = pid, a1 = sig, sscratch = user_sp. */
.balign 16
_rv_leaf_kill_self:
    lbu     t0, 54(t1)              /* cur->has_threads == 0 */
    bnez    t0, .Lrv_kill_bail_raw
    ld      t0, 56(t1)              /* cur->mm != NULL */
    beqz    t0, .Lrv_kill_bail_raw
    lw      t0, 4(t1)               /* cur->tgid */
    sext.w  t2, a0                  /* pid */
    bne     t2, t0, .Lrv_kill_bail_raw
    lw      t2, 0(t1)               /* cur->pid == cur->tgid */
    bne     t2, t0, .Lrv_kill_bail_raw
    sext.w  t0, a1                  /* sig */
    bnez    t0, 1f
    li      a0, 0
    j       _rv_leaf_ret_fast       /* kill(self, 0): probe succeeds immediately */
1:
    addi    t2, t0, -1
    li      t0, 64
    bgeu    t2, t0, .Lrv_kill_bail_raw /* sig not in 1..64 */
    /* Check sig not blocked in cur->sig_mask */
    li      t0, 1
    sll     t0, t0, t2              /* 1ULL << (sig - 1) */
    ld      t2, 72(t1)              /* cur->sig_mask */
    and     t0, t0, t2
    bnez    t0, .Lrv_kill_bail_raw
    /* Require SS_DISABLE on sas_ss_flags (no active altstack) */
    lwu     t0, 1652(t1)            /* cur->sas_ss_flags */
    andi    t0, t0, 2               /* SS_DISABLE */
    beqz    t0, .Lrv_kill_bail_raw
    /* Compute act = &cur->sig_actions[sig] = cur + 80 + sig * 24 */
    sext.w  t0, a1
    slli    t2, t0, 4
    slli    t0, t0, 3
    add     t0, t0, t2
    add     t0, t1, t0
    addi    t0, t0, 80              /* t0 = act */
    ld      t2, 0(t0)               /* act->sa_handler */
    li      t2, 2
    ld      t0, 0(t0)
    bltu    t0, t2, .Lrv_kill_bail_raw /* SIG_DFL (0) or SIG_IGN (1) */
    /* Recompute act in t0 and check !(sa_flags & (SA_ONSTACK | SA_RESETHAND)) */
    sext.w  t0, a1
    slli    t2, t0, 4
    slli    t0, t0, 3
    add     t0, t0, t2
    add     t0, t1, t0
    addi    t0, t0, 80              /* t0 = act */
    ld      t2, 8(t0)               /* act->sa_flags */
    srli    t2, t2, 27
    andi    t2, t2, 0x11            /* bit 27 (SA_ONSTACK) | bit 31 (SA_RESETHAND) */
    bnez    t2, .Lrv_kill_bail_raw
    /* Compute usp = (user_sp - 1120) & -16 and validate user range */
    csrr    t2, sscratch            /* user_sp */
    li      t0, 5216                /* 4096 + 1120 */
    bltu    t2, t0, .Lrv_kill_bail_raw
    addi    t2, t2, -1120
    andi    t2, t2, -16             /* t2 = usp */
    srli    t0, t2, 13
    addi    t0, t0, 1
    srli    t0, t0, 25
    bnez    t0, .Lrv_kill_bail_raw  /* usp >= 0x3FFFFFE000 */

    /* Allocate 48B frame (total 80B below kernel_sp; orig t0..t2 @ 48..64(sp)) */
    addi    sp, sp, -48
    csrr    t0, sepc
    sd      t0, 0(sp)
    csrr    t0, sstatus
    sd      t0, 8(sp)
    csrrw   t0, sscratch, zero
    sd      t0, 16(sp)              /* user_sp */
    sd      t1, 24(sp)              /* cur */
    sd      t2, 40(sp)              /* usp */
    /* Compute & save act at 32(sp) */
    sext.w  t0, a1
    slli    t2, t0, 4
    slli    t0, t0, 3
    add     t0, t0, t2
    add     t0, t1, t0
    addi    t0, t0, 80
    sd      t0, 32(sp)              /* act */
    ld      t2, 40(sp)              /* t2 = usp */

    la      t0, .Lrv_kill_fault
    la      t1, g_uaccess_fixup_pc
    sd      t0, 0(t1)

    /* Write linux_siginfo_t @ 0..127(usp) using ONLY t0, t1, t2 (all other regs live!) */
    sext.w  t0, a1                  /* si_signo = sig, si_errno = 0 */
    sd      t0,   0(t2)
    sd      zero, 8(t2)             /* si_code = SI_USER (0) */
    ld      t1, 24(sp)              /* cur */
    lwu     t0, 4(t1)               /* cur->tgid */
    sw      t0,  16(t2)             /* si_pid */
    lwu     t0, 1648(t1)            /* cur->uid */
    sw      t0,  20(t2)             /* si_uid */
    sd      zero,  24(t2)
    sd      zero,  32(t2)
    sd      zero,  40(t2)
    sd      zero,  48(t2)
    sd      zero,  56(t2)
    sd      zero,  64(t2)
    sd      zero,  72(t2)
    sd      zero,  80(t2)
    sd      zero,  88(t2)
    sd      zero,  96(t2)
    sd      zero, 104(t2)
    sd      zero, 112(t2)
    sd      zero, 120(t2)

    /* Write linux_ucontext_t header @ 128..303(usp) */
    sd      zero, 128(t2)           /* uc_flags */
    sd      zero, 136(t2)           /* uc_link */
    ld      t0, 1656(t1)            /* cur->sas_ss_sp */
    sd      t0, 144(t2)
    li      t0, 2                   /* SS_DISABLE */
    sd      t0, 152(t2)             /* uc_stack_flags | _stack_pad */
    ld      t0, 1664(t1)            /* cur->sas_ss_size */
    sd      t0, 160(t2)
    ld      t0, 72(t1)              /* cur->sig_mask */
    sd      t0, 168(t2)             /* uc_sigmask[0] */
    sd      zero, 176(t2)
    sd      zero, 184(t2)
    sd      zero, 192(t2)
    sd      zero, 200(t2)
    sd      zero, 208(t2)
    sd      zero, 216(t2)
    sd      zero, 224(t2)
    sd      zero, 232(t2)
    sd      zero, 240(t2)
    sd      zero, 248(t2)
    sd      zero, 256(t2)
    sd      zero, 264(t2)
    sd      zero, 272(t2)
    sd      zero, 280(t2)
    sd      zero, 288(t2)
    sd      zero, 296(t2)

    /* Write uc.mc_gregs[0..31] @ 304..559(usp): sepc+4, live user regs, a0=0 */
    ld      t0, 0(sp)
    addi    t0, t0, 4               /* return PC after ecall */
    sd      t0, 304(t2)
    sd      x1, 312(t2)
    ld      t0, 16(sp)              /* user_sp */
    sd      t0, 320(t2)
    sd      x3, 328(t2)
    sd      x4, 336(t2)
    ld      t0, 48(sp)              /* orig t0 */
    sd      t0, 344(t2)
    ld      t0, 56(sp)              /* orig t1 */
    sd      t0, 352(t2)
    ld      t0, 64(sp)              /* orig t2 */
    sd      t0, 360(t2)
    sd      x8,  368(t2)
    sd      x9,  376(t2)
    sd      zero, 384(t2)           /* saved a0 = 0 (kill return value) */
    sd      x11, 392(t2)
    sd      x12, 400(t2)
    sd      x13, 408(t2)
    sd      x14, 416(t2)
    sd      x15, 424(t2)
    sd      x16, 432(t2)
    sd      x17, 440(t2)
    sd      x18, 448(t2)
    sd      x19, 456(t2)
    sd      x20, 464(t2)
    sd      x21, 472(t2)
    sd      x22, 480(t2)
    sd      x23, 488(t2)
    sd      x24, 496(t2)
    sd      x25, 504(t2)
    sd      x26, 512(t2)
    sd      x27, 520(t2)
    sd      x28, 528(t2)
    sd      x29, 536(t2)
    sd      x30, 544(t2)
    sd      x31, 552(t2)

    /* Write magic @ 1088, saved_status @ 1096 */
    la      t0, _rv_sigframe_magic_lit
    ld      t0, 0(t0)
    sd      t0, 1088(t2)
    ld      t0, 8(sp)               /* original sstatus */
    sd      t0, 1096(t2)

    /* Commit point: disarm fixup BEFORE mutating cur->sig_mask or user regs */
    la      t0, g_uaccess_fixup_pc
    sd      zero, 0(t0)

    /* Update cur->sig_mask = (cur->sig_mask | act->sa_mask | (NODEFER ? 0 : bit)) & ~(KILL|STOP) */
    ld      t1, 24(sp)              /* cur */
    ld      t0, 32(sp)              /* act */
    ld      t2, 72(t1)              /* cur->sig_mask */
    ld      t1, 16(t0)              /* act->sa_mask */
    or      t2, t2, t1
    ld      t1, 8(t0)               /* act->sa_flags */
    srli    t1, t1, 30
    andi    t1, t1, 1               /* SA_NODEFER (0x40000000) */
    bnez    t1, 1f
    sext.w  t1, a1
    addi    t1, t1, -1
    li      t0, 1
    sll     t0, t0, t1
    or      t2, t2, t0
1:
    li      t0, 0x40100             /* SIGKILL | SIGSTOP */
    not     t0, t0
    and     t2, t2, t0
    ld      t1, 24(sp)              /* cur */
    sd      t2, 72(t1)              /* cur->sig_mask */

    /* Enter signal handler: sepc=handler, ra=USER_SIGTRAMP_VA, sp=usp, a0=sig, a1=usp, a2=usp+128 */
    ld      t0, 32(sp)              /* act */
    ld      t0, 0(t0)               /* act->sa_handler */
    csrw    sepc, t0
    ld      t0, 8(sp)
    csrr    t1, sstatus
    beq     t0, t1, 2f
    csrw    sstatus, t0
2:
    addi    t0, sp, 80
    csrw    sscratch, t0            /* restore kernel_sp */
    sext.w  a0, a1                  /* arg0 = sig */
    ld      a1, 40(sp)              /* arg1 = usp (&info) */
    addi    a2, a1, 128             /* arg2 = usp + 128 (&uc) */
    li      ra, -1
    srli    ra, ra, 38
    slli    ra, ra, 12              /* USER_SIGTRAMP_VA = 0x3FFFFFF000 */
    ld      t0, 48(sp)
    ld      t1, 56(sp)
    ld      t2, 64(sp)
    ld      sp, 40(sp)              /* sp = usp */
    sret

.Lrv_kill_fault:
    la      t0, g_uaccess_fixup_pc
    sd      zero, 0(t0)
    ld      t0, 0(sp)
    csrr    t1, sepc
    beq     t0, t1, 1f
    csrw    sepc, t0
1:
    ld      t0, 8(sp)
    csrr    t1, sstatus
    beq     t0, t1, 2f
    csrw    sstatus, t0
2:
    ld      t0, 16(sp)
    csrw    sscratch, t0
    addi    sp, sp, 48
.Lrv_kill_bail_raw:
    j       _rv_fast_bail

.balign 8
_rv_sigframe_magic_lit:
    .dword  0x516F52614D452026

/* Pure-asm leaf fast path for SYS_fstatat(a0=dirfd, a1=upath, a2=ubuf, a3=flags)
 * with AT_EMPTY_PATH and empty path on tmpfs/ext4 vnodes (Tag 9). */
.balign 16
_rv_leaf_fstatat:
    srli    t0, a3, 12
    andi    t0, t0, 1               /* AT_EMPTY_PATH (0x1000) */
    beqz    t0, .Lrv_fstatat_c_go
    li      t0, 4096
    bltu    a1, t0, .Lrv_fstatat_c_go
    srli    t0, a1, 13
    addi    t0, t0, 1
    srli    t0, t0, 25
    bnez    t0, .Lrv_fstatat_c_go   /* upath >= 0x3FFFFFE000 */
    andi    t0, a2, 7               /* 8-byte aligned ubuf */
    bnez    t0, .Lrv_fstatat_c_go
    li      t0, 4096
    bltu    a2, t0, .Lrv_fstatat_c_go
    srli    t0, a2, 13
    addi    t0, t0, 1
    srli    t0, t0, 25
    bnez    t0, .Lrv_fstatat_c_go   /* ubuf >= 0x3FFFFFE000 */
    sext.w  t0, a0                  /* dirfd */
    li      t2, 512
    bgeu    t0, t2, .Lrv_fstatat_c_go
    ld      t2, 64(t1)              /* cur->fdt */
    beqz    t2, .Lrv_fstatat_c_go
    slli    t0, t0, 4
    add     t0, t2, t0
    ld      t0, 0(t0)               /* f = fdt->entries[dirfd].file */
    beqz    t0, .Lrv_fstatat_c_go
    lwu     t2, 0(t0)               /* f->type == FILE_TYPE_VNODE (0) */
    bnez    t2, .Lrv_fstatat_c_go
    ld      t0, 24(t0)              /* vn = f->vn */
    beqz    t0, .Lrv_fstatat_c_go
    ld      t1, 80(t0)              /* vn->ops */
    la      t2, g_tmpfs_ops
    beq     t1, t2, .Lrv_fstatat_tmpfs
    la      t2, g_ext4_vnode_ops
    bne     t1, t2, .Lrv_fstatat_c_go
    ld      t1, 96(t0)              /* ed = vn->fs_data */
    beqz    t1, .Lrv_fstatat_szblk
    lwu     t2, 32(t1)              /* ed->raw.i_blocks_lo */
    j       .Lrv_fstatat_write
.Lrv_fstatat_tmpfs:
    ld      t1, 96(t0)              /* tn = vn->fs_data */
    beqz    t1, .Lrv_fstatat_szblk
    lbu     t2, 44(t1)              /* tn->uses_pages */
    beqz    t2, .Lrv_fstatat_szblk
    ld      t2, 8(t1)               /* tn->alloc_pages */
    slli    t2, t2, 3
    j       .Lrv_fstatat_write
.Lrv_fstatat_szblk:
    ld      t2, 40(t0)              /* vn->size */
    addi    t2, t2, 511
    srli    t2, t2, 9
.Lrv_fstatat_write:
    addi    sp, sp, -32             /* total 64B below kernel_sp; matches _rv_leaf_uac_ret */
    csrr    t1, sepc
    sd      t1, 0(sp)
    csrr    t1, sstatus
    sd      t1, 8(sp)
    csrrw   t1, sscratch, zero
    sd      t1, 16(sp)              /* user_sp */
    sd      t3, 24(sp)
    mv      t3, t0                  /* t3 = vn */
    la      t0, _rv_leaf_uac_efault_t3
    la      t1, g_uaccess_fixup_pc
    sd      t0, 0(t1)

    lbu     t0, 0(a1)               /* check upath[0] == '\0' */
    bnez    t0, .Lrv_fstatat_nonempty

    ld      t0, 24(t3)              /* st_dev */
    sd      t0,   0(a2)
    ld      t0,  0(t3)              /* st_ino */
    sd      t0,   8(a2)
    ld      t0,  8(t3)              /* st_mode | st_nlink */
    sd      t0,  16(a2)
    ld      t0, 16(t3)              /* st_uid | st_gid */
    sd      t0,  24(a2)
    ld      t0, 32(t3)              /* st_rdev */
    sd      t0,  32(a2)
    sd      zero, 40(a2)            /* __pad1 */
    ld      t0, 40(t3)              /* st_size */
    sd      t0,  48(a2)
    li      t0, 4096                /* st_blksize=4096 | __pad2=0 */
    sd      t0,  56(a2)
    sd      t2,  64(a2)             /* st_blocks */
    ld      t0, 48(t3)              /* st_atime_sec */
    sd      t0,  72(a2)
    sd      zero, 80(a2)
    ld      t0, 56(t3)              /* st_mtime_sec */
    sd      t0,  88(a2)
    sd      zero, 96(a2)
    ld      t0, 64(t3)              /* st_ctime_sec */
    sd      t0, 104(a2)
    sd      zero, 112(a2)
    sd      zero, 120(a2)

    sd      zero, 0(t1)             /* disarm g_uaccess_fixup_pc */
    li      a0, 0
    ld      t3, 24(sp)
    j       _rv_leaf_uac_ret

.Lrv_fstatat_nonempty:
    sd      zero, 0(t1)             /* disarm fixup */
    ld      t0, 0(sp)
    csrr    t1, sepc
    beq     t0, t1, 1f
    csrw    sepc, t0
1:
    ld      t0, 8(sp)
    csrr    t1, sstatus
    beq     t0, t1, 2f
    csrw    sstatus, t0
2:
    ld      t0, 16(sp)
    csrw    sscratch, t0
    ld      t3, 24(sp)
    addi    sp, sp, 32
.Lrv_fstatat_c_go:
    j       _rv_fast_c_go

/* Pure-asm leaf fast path for SYS_statx(a0=dirfd, a1=upath, a2=flags, a3=mask, a4=ubuf)
 * with AT_EMPTY_PATH and empty path on tmpfs/ext4 vnodes (Tag 10). */
.balign 16
_rv_leaf_statx:
    sext.w  t0, a2                  /* flags */
    srli    t2, t0, 12
    andi    t2, t2, 1               /* AT_EMPTY_PATH (0x1000) */
    beqz    t2, .Lrv_fstatat_c_go
    li      t2, 0x7900
    not     t2, t2
    and     t2, t0, t2              /* (flags & ~0x7900) == 0 */
    bnez    t2, .Lrv_fstatat_c_go
    li      t2, 0x6000
    and     t0, t0, t2
    beq     t0, t2, .Lrv_fstatat_c_go /* (flags & 0x6000) != 0x6000 */
    srli    t0, a3, 31
    andi    t0, t0, 1               /* (req_mask & 0x80000000) == 0 */
    bnez    t0, .Lrv_fstatat_c_go
    li      t0, 4096
    bltu    a1, t0, .Lrv_fstatat_c_go
    srli    t0, a1, 13
    addi    t0, t0, 1
    srli    t0, t0, 25
    bnez    t0, .Lrv_fstatat_c_go   /* upath >= 0x3FFFFFE000 */
    andi    t0, a4, 7               /* 8-byte aligned ubuf */
    bnez    t0, .Lrv_fstatat_c_go
    li      t0, 4096
    bltu    a4, t0, .Lrv_fstatat_c_go
    srli    t0, a4, 13
    addi    t0, t0, 1
    srli    t0, t0, 25
    bnez    t0, .Lrv_fstatat_c_go   /* ubuf >= 0x3FFFFFE000 */
    sext.w  t0, a0                  /* dirfd */
    li      t2, 512
    bgeu    t0, t2, .Lrv_fstatat_c_go
    ld      t2, 64(t1)              /* cur->fdt */
    beqz    t2, .Lrv_fstatat_c_go
    slli    t0, t0, 4
    add     t0, t2, t0
    ld      t0, 0(t0)               /* f = fdt->entries[dirfd].file */
    beqz    t0, .Lrv_fstatat_c_go
    lwu     t2, 0(t0)               /* f->type == FILE_TYPE_VNODE (0) */
    bnez    t2, .Lrv_fstatat_c_go
    ld      t0, 24(t0)              /* vn = f->vn */
    beqz    t0, .Lrv_fstatat_c_go
    ld      t1, 80(t0)              /* vn->ops */
    la      t2, g_tmpfs_ops
    beq     t1, t2, .Lrv_statx_tmpfs
    la      t2, g_ext4_vnode_ops
    bne     t1, t2, .Lrv_fstatat_c_go
    ld      t1, 96(t0)
    beqz    t1, .Lrv_statx_szblk
    lwu     t2, 32(t1)              /* ed->raw.i_blocks_lo */
    j       .Lrv_statx_write
.Lrv_statx_tmpfs:
    ld      t1, 96(t0)
    beqz    t1, .Lrv_statx_szblk
    lbu     t2, 44(t1)              /* tn->uses_pages */
    beqz    t2, .Lrv_statx_szblk
    ld      t2, 8(t1)               /* tn->alloc_pages */
    slli    t2, t2, 3
    j       .Lrv_statx_write
.Lrv_statx_szblk:
    ld      t2, 40(t0)              /* vn->size */
    addi    t2, t2, 511
    srli    t2, t2, 9
.Lrv_statx_write:
    addi    sp, sp, -32             /* total 64B below kernel_sp; matches _rv_leaf_uac_ret */
    csrr    t1, sepc
    sd      t1, 0(sp)
    csrr    t1, sstatus
    sd      t1, 8(sp)
    csrrw   t1, sscratch, zero
    sd      t1, 16(sp)              /* user_sp */
    sd      t3, 24(sp)
    mv      t3, t0                  /* t3 = vn */
    la      t0, _rv_leaf_uac_efault_t3
    la      t1, g_uaccess_fixup_pc
    sd      t0, 0(t1)

    lbu     t0, 0(a1)               /* check upath[0] == '\0' */
    bnez    t0, .Lrv_fstatat_nonempty

    li      t0, 4096
    slli    t0, t0, 32
    ori     t0, t0, 0x7FF           /* stx_mask=0x7FF | stx_blksize=4096 */
    sd      t0,   0(a4)
    lwu     t0, 8(t3)               /* vn->mode */
    srli    t0, t0, 12
    andi    t0, t0, 0xF
    addi    t0, t0, -8              /* S_IFREG == 8? */
    beqz    t0, 1f
    addi    t0, t0, 4               /* S_IFDIR == 4? */
    bnez    t0, 2f
1:
    lwu     t0, 112(t3)             /* vn->fs_flags */
    andi    t0, t0, 0x74
    sd      t0,   8(a4)             /* stx_attributes */
    li      t0, 0x74
    sd      t0,  56(a4)             /* stx_attributes_mask */
    j       3f
2:
    sd      zero,  8(a4)
    sd      zero, 56(a4)
3:
    lwu     t0, 12(t3)              /* vn->nlink */
    sw      t0,  16(a4)
    lwu     t0, 16(t3)              /* vn->uid */
    sw      t0,  20(a4)
    lwu     t0, 20(t3)              /* vn->gid */
    sw      t0,  24(a4)
    lhu     t0,  8(t3)              /* vn->mode (u16) | __spare0=0 */
    sw      t0,  28(a4)
    ld      t0,  0(t3)              /* stx_ino */
    sd      t0,  32(a4)
    ld      t0, 40(t3)              /* stx_size */
    sd      t0,  40(a4)
    sd      t2,  48(a4)             /* stx_blocks */
    ld      t0, 48(t3)              /* stx_atime.tv_sec */
    sd      t0,  64(a4)
    sd      zero, 72(a4)
    ld      t0, 64(t3)              /* stx_btime.tv_sec = ctime */
    sd      t0,  80(a4)
    sd      zero, 88(a4)
    sd      t0,  96(a4)             /* stx_ctime.tv_sec */
    sd      zero, 104(a4)
    ld      t0, 56(t3)              /* stx_mtime.tv_sec */
    sd      t0, 112(a4)
    sd      zero, 120(a4)
    ld      t0, 32(t3)              /* vn->rdev */
    srli    t2, t0, 8
    sw      t2, 128(a4)             /* stx_rdev_major */
    andi    t0, t0, 0xFF
    sw      t0, 132(a4)             /* stx_rdev_minor */
    ld      t0, 24(t3)              /* vn->dev */
    srli    t2, t0, 8
    sw      t2, 136(a4)             /* stx_dev_major */
    andi    t0, t0, 0xFF
    sw      t0, 140(a4)             /* stx_dev_minor */
    sd      zero, 144(a4)           /* stx_mnt_id .. __spare3[11] */
    sd      zero, 152(a4)
    sd      zero, 160(a4)
    sd      zero, 168(a4)
    sd      zero, 176(a4)
    sd      zero, 184(a4)
    sd      zero, 192(a4)
    sd      zero, 200(a4)
    sd      zero, 208(a4)
    sd      zero, 216(a4)
    sd      zero, 224(a4)
    sd      zero, 232(a4)
    sd      zero, 240(a4)
    sd      zero, 248(a4)

    sd      zero, 0(t1)             /* disarm g_uaccess_fixup_pc */
    li      a0, 0
    ld      t3, 24(sp)
    j       _rv_leaf_uac_ret

/* Pure-asm leaf fast path for SYS_pselect6(a0=nfds, a1=ur, a2=uw, a3=ue, a4=uto, a5=usig)
 * when 1 <= nfds <= 128, ue == NULL, exactly one of ur/uw is non-NULL, all set fds are vnodes,
 * and no bits >= nfds are set (Tag 11). */
.balign 16
_rv_leaf_pselect6:
    bnez    a3, .Lrv_psel_c_go      /* ue == 0 */
    beqz    a1, 10f
    bnez    a2, .Lrv_psel_c_go      /* both ur && uw non-NULL -> C */
    j       11f
10:
    beqz    a2, .Lrv_psel_c_go      /* both ur && uw NULL -> C */
11:
    sext.w  t0, a0                  /* nfds */
    addi    t2, t0, -1
    li      t0, 128
    bgeu    t2, t0, .Lrv_psel_c_go  /* require 1 <= nfds <= 128 */
    or      t2, a1, a2              /* ptr = sole non-NULL (ur or uw) */
    andi    t0, t2, 7               /* 8-byte aligned ptr */
    bnez    t0, .Lrv_psel_c_go
    li      t0, 4096
    bltu    t2, t0, .Lrv_psel_c_go
    srli    t0, t2, 13
    addi    t0, t0, 1
    srli    t0, t0, 25
    bnez    t0, .Lrv_psel_c_go      /* ptr >= 0x3FFFFFE000 */
    slli    t0, t2, 52
    srli    t0, t0, 52              /* ptr & 4095 */
    li      t2, 4080
    bgtu    t0, t2, .Lrv_psel_c_go  /* ensure [ptr, ptr+16) stays in one page */
    beqz    a4, 1f
    andi    t0, a4, 7
    bnez    t0, .Lrv_psel_c_go
    li      t0, 4096
    bltu    a4, t0, .Lrv_psel_c_go
    srli    t0, a4, 13
    addi    t0, t0, 1
    srli    t0, t0, 25
    bnez    t0, .Lrv_psel_c_go
    slli    t0, a4, 52
    srli    t0, t0, 52
    bgtu    t0, t2, .Lrv_psel_c_go
1:
    beqz    a5, 2f
    andi    t0, a5, 7
    bnez    t0, .Lrv_psel_c_go
    li      t0, 4096
    bltu    a5, t0, .Lrv_psel_c_go
    srli    t0, a5, 13
    addi    t0, t0, 1
    srli    t0, t0, 25
    bnez    t0, .Lrv_psel_c_go
    slli    t0, a5, 52
    srli    t0, t0, 52
    bgtu    t0, t2, .Lrv_psel_c_go
2:
    ld      t2, 64(t1)              /* cur->fdt */
    beqz    t2, .Lrv_psel_c_go

    /* Allocate 48B frame (total 80B below kernel_sp; orig t0..t2 @ 48..64(sp)) */
    addi    sp, sp, -48
    csrr    t0, sepc
    sd      t0, 0(sp)
    csrr    t0, sstatus
    sd      t0, 8(sp)
    csrrw   t0, sscratch, zero
    sd      t0, 16(sp)              /* user_sp */
    sd      t3, 24(sp)
    sd      t4, 32(sp)
    sd      t5, 40(sp)
    mv      t3, t2                  /* t3 = fdt */

    la      t0, .Lrv_psel_efault
    la      t1, g_uaccess_fixup_pc
    sd      t0, 0(t1)

    beqz    a5, 3f
    ld      t0, 0(a5)               /* sigarg.ss_ptr */
    bnez    t0, .Lrv_psel_c_bail_disarm
    ld      t0, 8(a5)               /* touch sigarg.ss_len for fault parity */
3:
    beqz    a4, 4f
    ld      t0, 0(a4)               /* ts.tv_sec */
    bltz    t0, .Lrv_psel_c_bail_disarm
    ld      t0, 8(a4)               /* ts.tv_nsec */
    li      t4, 1000000000
    bgeu    t0, t4, .Lrv_psel_c_bail_disarm
4:
    or      t2, a1, a2              /* ptr = sole non-NULL (ur or uw) */
    ld      t4, 0(t2)               /* w0 */
    sext.w  t0, a0                  /* nfds (1..128) */
    li      t5, 64
    bgtu    t0, t5, 5f
    li      t5, 0                   /* rw1 = 0 */
    li      t2, 64
    sub     t2, t2, t0              /* 64 - nfds (0..63) */
    li      t0, -1
    srl     t0, t0, t2              /* tm0 */
    and     t4, t4, t0              /* rw0 = w0 & tm0 */
    j       6f
5:
    ld      t5, 8(t2)               /* w1 */
    li      t2, 128
    sub     t2, t2, t0              /* 128 - nfds (0..63) */
    li      t0, -1
    srl     t0, t0, t2              /* tm1 */
    and     t5, t5, t0              /* rw1 = w1 & tm1 */
6:
    or      t0, t4, t5
    beqz    t0, .Lrv_psel_c_bail_disarm /* 0 ready fds -> C handles timeout/sleep */
    li      t0, 8192
    add     t0, t3, t0              /* &fdt->vnode_mask[0] */
    ld      t1, 0(t0)               /* vm0 */
    ld      t2, 8(t0)               /* vm1 */
    not     t1, t1
    and     t1, t4, t1
    not     t2, t2
    and     t2, t5, t2
    or      t1, t1, t2
    bnez    t1, .Lrv_psel_c_bail_disarm /* non-vnode fd present -> C fallback */

    /* Clear any trailing bits in [nfds, mask_bytes*8) inside byte ptr[nfds >> 3]
     * while g_uaccess_fixup_pc is still armed (byte-exact parity with C). */
    sext.w  t0, a0                  /* nfds (1..128) */
    andi    t1, t0, 7               /* tail_bits = nfds & 7 */
    beqz    t1, 7f
    srli    t2, t0, 3               /* byte_idx = mask_bytes - 1 */
    or      t0, a1, a2
    add     t0, t0, t2              /* &ptr[mask_bytes - 1] */
    lbu     t2, 0(t0)               /* orig_byte */
    li      t3, 1
    sll     t3, t3, t1
    addi    t3, t3, -1              /* (1 << tail_bits) - 1 */
    and     t1, t2, t3              /* masked_byte */
    beq     t1, t2, 7f
    sb      t1, 0(t0)
7:
    la      t1, g_uaccess_fixup_pc
    sd      zero, 0(t1)             /* disarm g_uaccess_fixup_pc */

    /* Pure RV64I+M 128-bit SWAR popcount(t4) + popcount(t5) */
    la      t3, _rv_swar_consts
    ld      t0, 0(t3)               /* 0x5555555555555555 */
    srli    t1, t4, 1
    and     t1, t1, t0
    sub     t4, t4, t1
    srli    t2, t5, 1
    and     t2, t2, t0
    sub     t5, t5, t2

    ld      t0, 8(t3)               /* 0x3333333333333333 */
    srli    t1, t4, 2
    and     t4, t4, t0
    and     t1, t1, t0
    add     t4, t4, t1
    srli    t2, t5, 2
    and     t5, t5, t0
    and     t2, t2, t0
    add     t5, t5, t2

    ld      t0, 16(t3)              /* 0x0F0F0F0F0F0F0F0F */
    srli    t1, t4, 4
    add     t4, t4, t1
    and     t4, t4, t0
    srli    t2, t5, 4
    add     t5, t5, t2
    and     t5, t5, t0
    add     t4, t4, t5              /* each byte <= 16, total sum <= 128 */

    ld      t0, 24(t3)              /* 0x0101010101010101 */
    mul     t4, t4, t0
    srli    a0, t4, 56
    j       .Lrv_psel_ret

.Lrv_psel_efault:
    la      t1, g_uaccess_fixup_pc
    sd      zero, 0(t1)
    li      a0, -14
.Lrv_psel_ret:
    ld      t0, 0(sp)
    addi    t0, t0, 4
    csrw    sepc, t0
    ld      t0, 8(sp)
    csrr    t1, sstatus
    beq     t0, t1, 1f
    csrw    sstatus, t0
1:
    addi    t0, sp, 80
    csrw    sscratch, t0
    ld      t3, 24(sp)
    ld      t4, 32(sp)
    ld      t5, 40(sp)
    ld      t0, 48(sp)
    ld      t1, 56(sp)
    ld      t2, 64(sp)
    ld      sp, 16(sp)
    sret

.Lrv_psel_c_bail_disarm:
    la      t1, g_uaccess_fixup_pc
    sd      zero, 0(t1)
.Lrv_psel_c_bail:
    ld      t0, 0(sp)
    csrr    t1, sepc
    beq     t0, t1, 1f
    csrw    sepc, t0
1:
    ld      t0, 8(sp)
    csrr    t1, sstatus
    beq     t0, t1, 2f
    csrw    sstatus, t0
2:
    ld      t0, 16(sp)
    csrw    sscratch, t0
    ld      t3, 24(sp)
    ld      t4, 32(sp)
    ld      t5, 40(sp)
    addi    sp, sp, 48
.Lrv_psel_c_go:
    j       _rv_fast_c_go

.balign 8
_rv_swar_consts:
    .dword  0x5555555555555555
    .dword  0x3333333333333333
    .dword  0x0F0F0F0F0F0F0F0F
    .dword  0x0101010101010101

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

    /* Fast path: already 8B-aligned OR CPU supports fast unaligned ld/sd (Zicclsm) */
    or      t2, a0, a1
    andi    t2, t2, 7
    beqz    t2, .L_uac_fast_copy
    la      t2, g_rv_has_unaligned
    lwu     t2, 0(t2)
    bnez    t2, .L_uac_fast_copy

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

.L_uac_fast_copy:
    /* 512-byte unrolled ld/sd bulk copy */
    andi    t3, a2, -512
    beqz    t3, .L_uac_aligned_128_chk
    add     t5, a0, t3
    andi    a2, a2, 511
.L_uac_aligned_512:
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
    ld      t4, 256(a1)
    sd      t4, 256(a0)
    ld      t4, 264(a1)
    sd      t4, 264(a0)
    ld      t4, 272(a1)
    sd      t4, 272(a0)
    ld      t4, 280(a1)
    sd      t4, 280(a0)
    ld      t4, 288(a1)
    sd      t4, 288(a0)
    ld      t4, 296(a1)
    sd      t4, 296(a0)
    ld      t4, 304(a1)
    sd      t4, 304(a0)
    ld      t4, 312(a1)
    sd      t4, 312(a0)
    ld      t4, 320(a1)
    sd      t4, 320(a0)
    ld      t4, 328(a1)
    sd      t4, 328(a0)
    ld      t4, 336(a1)
    sd      t4, 336(a0)
    ld      t4, 344(a1)
    sd      t4, 344(a0)
    ld      t4, 352(a1)
    sd      t4, 352(a0)
    ld      t4, 360(a1)
    sd      t4, 360(a0)
    ld      t4, 368(a1)
    sd      t4, 368(a0)
    ld      t4, 376(a1)
    sd      t4, 376(a0)
    ld      t4, 384(a1)
    sd      t4, 384(a0)
    ld      t4, 392(a1)
    sd      t4, 392(a0)
    ld      t4, 400(a1)
    sd      t4, 400(a0)
    ld      t4, 408(a1)
    sd      t4, 408(a0)
    ld      t4, 416(a1)
    sd      t4, 416(a0)
    ld      t4, 424(a1)
    sd      t4, 424(a0)
    ld      t4, 432(a1)
    sd      t4, 432(a0)
    ld      t4, 440(a1)
    sd      t4, 440(a0)
    ld      t4, 448(a1)
    sd      t4, 448(a0)
    ld      t4, 456(a1)
    sd      t4, 456(a0)
    ld      t4, 464(a1)
    sd      t4, 464(a0)
    ld      t4, 472(a1)
    sd      t4, 472(a0)
    ld      t4, 480(a1)
    sd      t4, 480(a0)
    ld      t4, 488(a1)
    sd      t4, 488(a0)
    ld      t4, 496(a1)
    sd      t4, 496(a0)
    ld      t4, 504(a1)
    sd      t4, 504(a0)
    addi    a1, a1, 512
    addi    a0, a0, 512
    bne     a0, t5, .L_uac_aligned_512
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
    li      t3, 8
    bltu    a2, t3, .L_uac_tail
    or      t2, a0, a1
    andi    t2, t2, 7
    beqz    t2, .L_uac_small_8
    la      t2, g_rv_has_unaligned
    lwu     t2, 0(t2)
    beqz    t2, .L_uac_tail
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

/* Boot-time Zicclsm (hardware unaligned ld/sd) probe: returns 1 if supported, 0 on trap */
.balign 64
.global rv_probe_unaligned
rv_probe_unaligned:
    la      t0, .L_probe_unalign_fail
    la      t1, g_uaccess_fixup_pc
    sd      t0, 0(t1)
    ld      t2, 1(a0)
    li      t3, 0xA50000000000005A
    sd      t3, 1(a0)
    ld      t4, 1(a0)
    sd      zero, 0(t1)
    xor     t4, t4, t3
    seqz    a0, t4
    ret
.L_probe_unalign_fail:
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

/* Fast arbitrary-length zeroing via Zicboz (cbo.zero 64B cache blocks).
 * Caller guarantees g_rv_has_cboz != 0. Returns original dst in a0. */
.balign 64
.global arch_fast_zero
arch_fast_zero:
    mv      t5, a0
    beqz    a1, .L_rv_fz_ret
    /* Head align a0 up to 64-byte boundary */
    andi    t0, a0, 63
    beqz    t0, .L_rv_fz_blk256
    li      t1, 64
    sub     t0, t1, t0
    bgeu    a1, t0, 1f
    mv      t0, a1
1:
    sub     a1, a1, t0
    andi    t1, a0, 7
    beqz    t1, .L_rv_fz_head8
    li      t1, 8
    andi    t2, a0, 7
    sub     t2, t1, t2
    bgeu    t0, t2, 2f
    mv      t2, t0
2:
    sub     t0, t0, t2
.L_rv_fz_hb:
    sb      zero, 0(a0)
    addi    a0, a0, 1
    addi    t2, t2, -1
    bnez    t2, .L_rv_fz_hb
.L_rv_fz_head8:
    andi    t2, t0, -8
    beqz    t2, .L_rv_fz_hb_tail
    add     t3, a0, t2
    andi    t0, t0, 7
.L_rv_fz_h8_loop:
    sd      zero, 0(a0)
    addi    a0, a0, 8
    bne     a0, t3, .L_rv_fz_h8_loop
.L_rv_fz_hb_tail:
    beqz    t0, .L_rv_fz_blk256
.L_rv_fz_ht_loop:
    sb      zero, 0(a0)
    addi    a0, a0, 1
    addi    t0, t0, -1
    bnez    t0, .L_rv_fz_ht_loop

.L_rv_fz_blk256:
    li      t1, 256
    bltu    a1, t1, .L_rv_fz_blk64
.L_rv_fz_256_loop:
    .word   0x0045200f              /* cbo.zero 0(a0) */
    addi    a0, a0, 64
    .word   0x0045200f
    addi    a0, a0, 64
    .word   0x0045200f
    addi    a0, a0, 64
    .word   0x0045200f
    addi    a0, a0, 64
    addi    a1, a1, -256
    bgeu    a1, t1, .L_rv_fz_256_loop

.L_rv_fz_blk64:
    li      t1, 64
    bltu    a1, t1, .L_rv_fz_tail8
.L_rv_fz_64_loop:
    .word   0x0045200f              /* cbo.zero 0(a0) */
    addi    a0, a0, 64
    addi    a1, a1, -64
    bgeu    a1, t1, .L_rv_fz_64_loop

.L_rv_fz_tail8:
    andi    t2, a1, -8
    beqz    t2, .L_rv_fz_tail1
    add     t3, a0, t2
    andi    a1, a1, 7
.L_rv_fz_t8_loop:
    sd      zero, 0(a0)
    addi    a0, a0, 8
    bne     a0, t3, .L_rv_fz_t8_loop

.L_rv_fz_tail1:
    beqz    a1, .L_rv_fz_ret
.L_rv_fz_t1_loop:
    sb      zero, 0(a0)
    addi    a0, a0, 1
    addi    a1, a1, -1
    bnez    a1, .L_rv_fz_t1_loop

.L_rv_fz_ret:
    mv      a0, t5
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
    li      t2, 256
    bltu    a1, t2, .L_uaz_loop128_chk
    /* Quick 1st-word early exit for non-zero buffers */
    ld      t0, 0(a0)
    bnez    t0, .L_uaz_false
    andi    t3, a1, -256
    add     t5, a0, t3
    andi    a1, a1, 255
    j       .L_uaz_loop256_after0
.L_uaz_loop256:
    ld      t0,   0(a0)
.L_uaz_loop256_after0:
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
    ld      t2, 128(a0)
    or      t0, t0, t2
    ld      t2, 136(a0)
    or      t0, t0, t2
    ld      t2, 144(a0)
    or      t0, t0, t2
    ld      t2, 152(a0)
    or      t0, t0, t2
    ld      t2, 160(a0)
    or      t0, t0, t2
    ld      t2, 168(a0)
    or      t0, t0, t2
    ld      t2, 176(a0)
    or      t0, t0, t2
    ld      t2, 184(a0)
    or      t0, t0, t2
    ld      t2, 192(a0)
    or      t0, t0, t2
    ld      t2, 200(a0)
    or      t0, t0, t2
    ld      t2, 208(a0)
    or      t0, t0, t2
    ld      t2, 216(a0)
    or      t0, t0, t2
    ld      t2, 224(a0)
    or      t0, t0, t2
    ld      t2, 232(a0)
    or      t0, t0, t2
    ld      t2, 240(a0)
    or      t0, t0, t2
    ld      t2, 248(a0)
    or      t0, t0, t2
    bnez    t0, .L_uaz_false
    addi    a0, a0, 256
    bne     a0, t5, .L_uaz_loop256

.L_uaz_loop128_chk:
    li      t2, 128
    bltu    a1, t2, .L_uaz_loop64_chk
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
    addi    a1, a1, -128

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
    slli    t2, a0, 52
    srli    t2, t2, 52
    add     t2, t2, a2
    li      t3, 4096
    bgtu    t2, t3, .L_umdl_miss_nofix

    la      t0, .L_umdl_fault
    la      t1, g_uaccess_fixup_pc
    sd      t0, 0(t1)

    li      t6, 8
.L_umdl_cmp8:
    bltu    a2, t6, .L_umdl_cmp4
    ld      t2, 0(a0)
    ld      t3, 0(a1)
    bne     t2, t3, .L_umdl_miss
    addi    a0, a0, 8
    addi    a1, a1, 8
    addi    a2, a2, -8
    j       .L_umdl_cmp8

.L_umdl_cmp4:
    li      t6, 4
    bltu    a2, t6, .L_umdl_cmp1
    lwu     t2, 0(a0)
    lwu     t3, 0(a1)
    bne     t2, t3, .L_umdl_miss
    addi    a0, a0, 4
    addi    a1, a1, 4
    addi    a2, a2, -4

.L_umdl_cmp1:
    beqz    a2, .L_umdl_leaf_prep
.L_umdl_cmp1_loop:
    lbu     t2, 0(a0)
    lbu     t3, 0(a1)
    bne     t2, t3, .L_umdl_miss
    addi    a0, a0, 1
    addi    a1, a1, 1
    addi    a2, a2, -1
    bnez    a2, .L_umdl_cmp1_loop

.L_umdl_leaf_prep:
    /* SWAR 1..8B leaf fast path when [a0, a0 + 8] stays in one 4 KiB page */
    slli    t2, a0, 52
    srli    t2, t2, 52
    li      t3, 4087
    bgtu    t2, t3, .L_umdl_leaf_slow
    ld      t2, 0(a0)
    li      t4, 0x01010101
    slli    t5, t4, 32
    or      t4, t4, t5              /* 0x0101010101010101 */
    slli    t5, t4, 7               /* 0x8080808080808080 */
    sub     t6, t2, t4
    not     t3, t2
    and     t6, t6, t3
    and     t6, t6, t5              /* zero_mask */
    bnez    t6, 1f
    lbu     t3, 8(a0)
    bnez    t3, .L_umdl_leaf_slow   /* leaf len > 8 -> slow byte loop */
    li      a5, 8                   /* nlen = 8, w0 = t2 */
    j       2f
1:
    neg     t3, t6
    and     t3, t6, t3              /* lsb */
    srli    t3, t3, 7
    addi    t3, t3, -1              /* mask = (lsb >> 7) - 1 */
    beqz    t3, .L_umdl_miss        /* empty leaf */
    and     t2, t2, t3              /* w0 = raw8 & mask */
    and     a5, t3, t4
    mul     a5, a5, t4
    srli    a5, a5, 56              /* nlen (1..7) */
2:
    /* Reject '/' in leaf */
    li      t6, 0x2F
    mul     t6, t4, t6
    xor     t6, t2, t6
    sub     t3, t6, t4
    not     t6, t6
    and     t3, t3, t6
    and     t3, t3, t5
    bnez    t3, .L_umdl_miss
    sd      zero, 0(t1)             /* disarm fixup */
    sd      t2, 0(a3)               /* store zero-padded leaf_out[0..7] */
    sb      zero, 8(a3)             /* NUL-terminate if nlen == 8 */
    srli    t4, t2, 32
    xor     t4, t2, t4
    li      t3, 0x27D4EB2D
    mul     t4, t4, t3
    srli    t4, t4, 20
    srli    t3, t4, 8
    xor     t4, t4, t3
    sw      t4, 0(a4)
    mv      a0, a5
    ret

.L_umdl_leaf_slow:
    mv      t0, a3                  /* save base leaf_out for <=8B tmpfs_hash_w0 */
    li      t3, 47                  /* '/' */
    sd      zero, 0(a3)             /* Pre-zero leaf_out[0..7] for name_w0 fast compare */
    li      t4, 0x811c9dc5          /* FNV1a offset basis (low 32 bits exact) */
    li      t5, 0x01000193          /* FNV1a prime */
    li      a5, 0
    li      t6, 31
.L_umdl_leaf:
    lbu     t2, 0(a0)
    beqz    t2, .L_umdl_leaf_end
    beq     t2, t3, .L_umdl_miss    /* '/' in leaf -> nested subdir, fallback */
    sb      t2, 0(a3)
    xor     t4, t4, t2
    mul     t4, t4, t5
    addi    a0, a0, 1
    addi    a3, a3, 1
    addi    a5, a5, 1
    bltu    a5, t6, .L_umdl_leaf
    j       .L_umdl_miss

.L_umdl_leaf_end:
    beqz    a5, .L_umdl_miss
    sb      zero, 0(a3)
    sd      zero, 0(t1)
    li      t2, 8
    bgtu    a5, t2, 3f
    ld      t2, 0(t0)               /* page-straddling <=8B leaf: use tmpfs_hash_w0 */
    srli    t4, t2, 32
    xor     t4, t2, t4
    li      t3, 0x27D4EB2D
    mul     t4, t4, t3
    srli    t4, t4, 20
    srli    t3, t4, 8
    xor     t4, t4, t3
3:
    sw      t4, 0(a4)
    mv      a0, a5
    ret

.L_umdl_miss:
    sd      zero, 0(t1)
.L_umdl_miss_nofix:
    li      a0, -1
    ret

.L_umdl_fault:
    la      t1, g_uaccess_fixup_pc
    sd      zero, 0(t1)
    li      a0, -14
    ret

/*
 * int arch_sigframe_write(void *usp, const trapframe_t *tf, const uint64_t meta[9])
 * Directly writes Linux RV64 rt_sigframe + kernel metadata to user stack in one pass.
 * meta[0..3] = info words 0..3; meta[4..7] = uc_stack_{sp,flags,size}, uc_sigmask[0];
 * meta[8]    = SIGFRAME_MAGIC.
 * Returns 0 on success, -14 (-EFAULT) on user page fault.
 */
.balign 64
.global arch_sigframe_write
arch_sigframe_write:
    la      t0, .L_sfw_fault
    la      t1, g_uaccess_fixup_pc
    sd      t0, 0(t1)

    /* linux_siginfo_t @ +0..+127 */
    ld      t2,  0(a2)
    sd      t2,  0(a0)
    ld      t2,  8(a2)
    sd      t2,  8(a0)
    ld      t2, 16(a2)
    sd      t2, 16(a0)
    ld      t2, 24(a2)
    sd      t2, 24(a0)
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

    /* linux_ucontext_t header @ +128..+303 */
    sd      zero, 128(a0)           /* uc_flags */
    sd      zero, 136(a0)           /* uc_link */
    ld      t2, 32(a2)
    sd      t2, 144(a0)             /* uc_stack_sp */
    ld      t2, 40(a2)
    sd      t2, 152(a0)             /* uc_stack_flags | _stack_pad */
    ld      t2, 48(a2)
    sd      t2, 160(a0)             /* uc_stack_size */
    ld      t2, 56(a2)
    sd      t2, 168(a0)             /* uc_sigmask[0] */
    sd      zero, 176(a0)
    sd      zero, 184(a0)
    sd      zero, 192(a0)
    sd      zero, 200(a0)
    sd      zero, 208(a0)
    sd      zero, 216(a0)
    sd      zero, 224(a0)
    sd      zero, 232(a0)
    sd      zero, 240(a0)
    sd      zero, 248(a0)
    sd      zero, 256(a0)
    sd      zero, 264(a0)
    sd      zero, 272(a0)
    sd      zero, 280(a0)
    sd      zero, 288(a0)
    sd      zero, 296(a0)           /* _mcontext_pad */

    /* uc.mc_gregs[0..31] @ +304..+559: [0]=sepc, [1..31]=tf->regs[1..31] */
    ld      t2, (32*8)(a1)
    sd      t2, 304(a0)
    ld      t2,  (1*8)(a1)
    sd      t2, 312(a0)
    ld      t2,  (2*8)(a1)
    sd      t2, 320(a0)
    ld      t2,  (3*8)(a1)
    sd      t2, 328(a0)
    ld      t2,  (4*8)(a1)
    sd      t2, 336(a0)
    ld      t2,  (5*8)(a1)
    sd      t2, 344(a0)
    ld      t2,  (6*8)(a1)
    sd      t2, 352(a0)
    ld      t2,  (7*8)(a1)
    sd      t2, 360(a0)
    ld      t2,  (8*8)(a1)
    sd      t2, 368(a0)
    ld      t2,  (9*8)(a1)
    sd      t2, 376(a0)
    ld      t2, (10*8)(a1)
    sd      t2, 384(a0)
    ld      t2, (11*8)(a1)
    sd      t2, 392(a0)
    ld      t2, (12*8)(a1)
    sd      t2, 400(a0)
    ld      t2, (13*8)(a1)
    sd      t2, 408(a0)
    ld      t2, (14*8)(a1)
    sd      t2, 416(a0)
    ld      t2, (15*8)(a1)
    sd      t2, 424(a0)
    ld      t2, (16*8)(a1)
    sd      t2, 432(a0)
    ld      t2, (17*8)(a1)
    sd      t2, 440(a0)
    ld      t2, (18*8)(a1)
    sd      t2, 448(a0)
    ld      t2, (19*8)(a1)
    sd      t2, 456(a0)
    ld      t2, (20*8)(a1)
    sd      t2, 464(a0)
    ld      t2, (21*8)(a1)
    sd      t2, 472(a0)
    ld      t2, (22*8)(a1)
    sd      t2, 480(a0)
    ld      t2, (23*8)(a1)
    sd      t2, 488(a0)
    ld      t2, (24*8)(a1)
    sd      t2, 496(a0)
    ld      t2, (25*8)(a1)
    sd      t2, 504(a0)
    ld      t2, (26*8)(a1)
    sd      t2, 512(a0)
    ld      t2, (27*8)(a1)
    sd      t2, 520(a0)
    ld      t2, (28*8)(a1)
    sd      t2, 528(a0)
    ld      t2, (29*8)(a1)
    sd      t2, 536(a0)
    ld      t2, (30*8)(a1)
    sd      t2, 544(a0)
    ld      t2, (31*8)(a1)
    sd      t2, 552(a0)

    /* magic @ +1088, saved_status @ +1096 */
    ld      t2, 64(a2)
    sd      t2, 1088(a0)
    ld      t2, (33*8)(a1)
    sd      t2, 1096(a0)

    sd      zero, 0(t1)
    li      a0, 0
    ret

.L_sfw_fault:
    la      t1, g_uaccess_fixup_pc
    sd      zero, 0(t1)
    li      a0, -14
    ret

/*
 * int arch_sigframe_read(const void *usp, trapframe_t *tf, uint64_t out_hdr[5])
 * On entry: out_hdr[0] holds expected SIGFRAME_MAGIC.
 * On success: restores tf->sepc and tf->regs[0..31], fills out_hdr[0..4] =
 *   {uc_stack_sp, uc_stack_flags, uc_stack_size, uc_sigmask[0], saved_status}, returns 0.
 * Returns -14 (-EFAULT) on fault or bad magic.
 */
.balign 64
.global arch_sigframe_read
arch_sigframe_read:
    la      t0, .L_sfr_fault
    la      t1, g_uaccess_fixup_pc
    sd      t0, 0(t1)

    ld      t2, 1088(a0)
    ld      t3, 0(a2)
    bne     t2, t3, .L_sfr_bad
    ld      t2, 1096(a0)
    sd      t2, 32(a2)              /* out_hdr[4] = saved_status */

    ld      t2, 144(a0)
    sd      t2,  0(a2)              /* out_hdr[0] = uc_stack_sp */
    ld      t2, 152(a0)
    sd      t2,  8(a2)              /* out_hdr[1] = uc_stack_flags */
    ld      t2, 160(a0)
    sd      t2, 16(a2)              /* out_hdr[2] = uc_stack_size */
    ld      t2, 168(a0)
    sd      t2, 24(a2)              /* out_hdr[3] = uc_sigmask[0] */

    ld      t2, 304(a0)
    sd      t2, (32*8)(a1)          /* tf->sepc */
    sd      zero, 0(a1)             /* tf->regs[0] = 0 */
    ld      t2, 312(a0)
    sd      t2,  (1*8)(a1)
    ld      t2, 320(a0)
    sd      t2,  (2*8)(a1)
    ld      t2, 328(a0)
    sd      t2,  (3*8)(a1)
    ld      t2, 336(a0)
    sd      t2,  (4*8)(a1)
    ld      t2, 344(a0)
    sd      t2,  (5*8)(a1)
    ld      t2, 352(a0)
    sd      t2,  (6*8)(a1)
    ld      t2, 360(a0)
    sd      t2,  (7*8)(a1)
    ld      t2, 368(a0)
    sd      t2,  (8*8)(a1)
    ld      t2, 376(a0)
    sd      t2,  (9*8)(a1)
    ld      t2, 384(a0)
    sd      t2, (10*8)(a1)
    ld      t2, 392(a0)
    sd      t2, (11*8)(a1)
    ld      t2, 400(a0)
    sd      t2, (12*8)(a1)
    ld      t2, 408(a0)
    sd      t2, (13*8)(a1)
    ld      t2, 416(a0)
    sd      t2, (14*8)(a1)
    ld      t2, 424(a0)
    sd      t2, (15*8)(a1)
    ld      t2, 432(a0)
    sd      t2, (16*8)(a1)
    ld      t2, 440(a0)
    sd      t2, (17*8)(a1)
    ld      t2, 448(a0)
    sd      t2, (18*8)(a1)
    ld      t2, 456(a0)
    sd      t2, (19*8)(a1)
    ld      t2, 464(a0)
    sd      t2, (20*8)(a1)
    ld      t2, 472(a0)
    sd      t2, (21*8)(a1)
    ld      t2, 480(a0)
    sd      t2, (22*8)(a1)
    ld      t2, 488(a0)
    sd      t2, (23*8)(a1)
    ld      t2, 496(a0)
    sd      t2, (24*8)(a1)
    ld      t2, 504(a0)
    sd      t2, (25*8)(a1)
    ld      t2, 512(a0)
    sd      t2, (26*8)(a1)
    ld      t2, 520(a0)
    sd      t2, (27*8)(a1)
    ld      t2, 528(a0)
    sd      t2, (28*8)(a1)
    ld      t2, 536(a0)
    sd      t2, (29*8)(a1)
    ld      t2, 544(a0)
    sd      t2, (30*8)(a1)
    ld      t2, 552(a0)
    sd      t2, (31*8)(a1)

    sd      zero, 0(t1)
    li      a0, 0
    ret

.L_sfr_bad:
    sd      zero, 0(t1)
    li      a0, -14
    ret

.L_sfr_fault:
    la      t1, g_uaccess_fixup_pc
    sd      zero, 0(t1)
    li      a0, -14
    ret

/*
 * Fast single-byte / 32-bit user memory access helpers (pipe, AT_EMPTY_PATH, etc.)
 * Caller validates user pointer bounds [PAGE_SIZE, USER_VA_MAX).
 */
.balign 16
.global arch_uaccess_read_u8
arch_uaccess_read_u8:
    la      t0, .L_uac_tiny_fault
    la      t1, g_uaccess_fixup_pc
    sd      t0, 0(t1)
    lbu     a0, 0(a0)
    sd      zero, 0(t1)
    ret

.balign 16
.global arch_uaccess_write_u8
arch_uaccess_write_u8:
    la      t0, .L_uac_tiny_fault
    la      t1, g_uaccess_fixup_pc
    sd      t0, 0(t1)
    sb      a1, 0(a0)
    sd      zero, 0(t1)
    li      a0, 0
    ret

.balign 16
.global arch_uaccess_read_u32
arch_uaccess_read_u32:
    la      t0, .L_uac_tiny_fault
    la      t1, g_uaccess_fixup_pc
    sd      t0, 0(t1)
    lwu     t2, 0(a0)
    sd      zero, 0(t1)
    sw      t2, 0(a1)
    li      a0, 0
    ret

.balign 16
.global arch_uaccess_write_u32
arch_uaccess_write_u32:
    la      t0, .L_uac_tiny_fault
    la      t1, g_uaccess_fixup_pc
    sd      t0, 0(t1)
    sw      a1, 0(a0)
    sd      zero, 0(t1)
    li      a0, 0
    ret

.L_uac_tiny_fault:
    la      t1, g_uaccess_fixup_pc
    sd      zero, 0(t1)
    li      a0, -14
    ret

/*
 * int arch_uaccess_copy_pages_to_user(void *udst, const paddr_t *ring,
 *                                     uint32_t head, uint32_t mask,
 *                                     uint32_t head_off, size_t len)
 * Multi-page direct-map -> user copy with a single fixup arm/disarm.
 * Returns 0 on success, -14 (-EFAULT) on fault, -1 if unaligned without Zicclsm.
 */
.balign 16
.global arch_uaccess_copy_pages_to_user
arch_uaccess_copy_pages_to_user:
    beqz    a5, .L_uacp_ok_ret
    slli    a3, a3, 32
    srli    a3, a3, 32              /* zero-extend mask */
    and     a2, a2, a3              /* head &= mask */
    slli    a4, a4, 52
    srli    a4, a4, 52              /* head_off &= 4095 */

    or      t0, a0, a4
    andi    t0, t0, 7
    beqz    t0, .L_uacp_go
    la      t0, g_rv_has_unaligned
    lwu     t0, 0(t0)
    bnez    t0, .L_uacp_go
    li      a0, -1                  /* let caller fall back to arch_uaccess_copy */
    ret

.L_uacp_go:
    li      a6, -1
    slli    a6, a6, 38              /* KERNEL_VBASE = 0xFFFFFFC000000000 */
    la      t0, .L_uacp_fault
    la      a7, g_uaccess_fixup_pc
    sd      t0, 0(a7)

.L_uacp_page:
    slli    t0, a2, 3
    add     t0, a1, t0
    ld      t0, 0(t0)               /* pa = ring[head] */
    or      t0, t0, a6              /* pa_to_va(pa) */
    add     t0, t0, a4              /* src = kva + off */
    li      t1, 4096
    sub     t1, t1, a4              /* chunk = 4096 - off */
    bgeu    a5, t1, 1f
    mv      t1, a5                  /* chunk = min(rem, 4096 - off) */
1:
    sub     a5, a5, t1              /* rem -= chunk */
    li      a4, 0                   /* off = 0 for subsequent pages */
    addi    a2, a2, 1
    and     a2, a2, a3              /* head = (head + 1) & mask */

    /* 512-byte unrolled loop */
    andi    t2, t1, -512
    beqz    t2, .L_uacp_64_chk
    add     t3, a0, t2
    andi    t1, t1, 511
.L_uacp_512:
    ld      t4,   0(t0)
    sd      t4,   0(a0)
    ld      t4,   8(t0)
    sd      t4,   8(a0)
    ld      t4,  16(t0)
    sd      t4,  16(a0)
    ld      t4,  24(t0)
    sd      t4,  24(a0)
    ld      t4,  32(t0)
    sd      t4,  32(a0)
    ld      t4,  40(t0)
    sd      t4,  40(a0)
    ld      t4,  48(t0)
    sd      t4,  48(a0)
    ld      t4,  56(t0)
    sd      t4,  56(a0)
    ld      t4,  64(t0)
    sd      t4,  64(a0)
    ld      t4,  72(t0)
    sd      t4,  72(a0)
    ld      t4,  80(t0)
    sd      t4,  80(a0)
    ld      t4,  88(t0)
    sd      t4,  88(a0)
    ld      t4,  96(t0)
    sd      t4,  96(a0)
    ld      t4, 104(t0)
    sd      t4, 104(a0)
    ld      t4, 112(t0)
    sd      t4, 112(a0)
    ld      t4, 120(t0)
    sd      t4, 120(a0)
    ld      t4, 128(t0)
    sd      t4, 128(a0)
    ld      t4, 136(t0)
    sd      t4, 136(a0)
    ld      t4, 144(t0)
    sd      t4, 144(a0)
    ld      t4, 152(t0)
    sd      t4, 152(a0)
    ld      t4, 160(t0)
    sd      t4, 160(a0)
    ld      t4, 168(t0)
    sd      t4, 168(a0)
    ld      t4, 176(t0)
    sd      t4, 176(a0)
    ld      t4, 184(t0)
    sd      t4, 184(a0)
    ld      t4, 192(t0)
    sd      t4, 192(a0)
    ld      t4, 200(t0)
    sd      t4, 200(a0)
    ld      t4, 208(t0)
    sd      t4, 208(a0)
    ld      t4, 216(t0)
    sd      t4, 216(a0)
    ld      t4, 224(t0)
    sd      t4, 224(a0)
    ld      t4, 232(t0)
    sd      t4, 232(a0)
    ld      t4, 240(t0)
    sd      t4, 240(a0)
    ld      t4, 248(t0)
    sd      t4, 248(a0)
    ld      t4, 256(t0)
    sd      t4, 256(a0)
    ld      t4, 264(t0)
    sd      t4, 264(a0)
    ld      t4, 272(t0)
    sd      t4, 272(a0)
    ld      t4, 280(t0)
    sd      t4, 280(a0)
    ld      t4, 288(t0)
    sd      t4, 288(a0)
    ld      t4, 296(t0)
    sd      t4, 296(a0)
    ld      t4, 304(t0)
    sd      t4, 304(a0)
    ld      t4, 312(t0)
    sd      t4, 312(a0)
    ld      t4, 320(t0)
    sd      t4, 320(a0)
    ld      t4, 328(t0)
    sd      t4, 328(a0)
    ld      t4, 336(t0)
    sd      t4, 336(a0)
    ld      t4, 344(t0)
    sd      t4, 344(a0)
    ld      t4, 352(t0)
    sd      t4, 352(a0)
    ld      t4, 360(t0)
    sd      t4, 360(a0)
    ld      t4, 368(t0)
    sd      t4, 368(a0)
    ld      t4, 376(t0)
    sd      t4, 376(a0)
    ld      t4, 384(t0)
    sd      t4, 384(a0)
    ld      t4, 392(t0)
    sd      t4, 392(a0)
    ld      t4, 400(t0)
    sd      t4, 400(a0)
    ld      t4, 408(t0)
    sd      t4, 408(a0)
    ld      t4, 416(t0)
    sd      t4, 416(a0)
    ld      t4, 424(t0)
    sd      t4, 424(a0)
    ld      t4, 432(t0)
    sd      t4, 432(a0)
    ld      t4, 440(t0)
    sd      t4, 440(a0)
    ld      t4, 448(t0)
    sd      t4, 448(a0)
    ld      t4, 456(t0)
    sd      t4, 456(a0)
    ld      t4, 464(t0)
    sd      t4, 464(a0)
    ld      t4, 472(t0)
    sd      t4, 472(a0)
    ld      t4, 480(t0)
    sd      t4, 480(a0)
    ld      t4, 488(t0)
    sd      t4, 488(a0)
    ld      t4, 496(t0)
    sd      t4, 496(a0)
    ld      t4, 504(t0)
    sd      t4, 504(a0)
    addi    t0, t0, 512
    addi    a0, a0, 512
    bne     a0, t3, .L_uacp_512
    beqz    t1, .L_uacp_next_page

.L_uacp_64_chk:
    andi    t2, t1, -64
    beqz    t2, .L_uacp_8_chk
    add     t3, a0, t2
    andi    t1, t1, 63
.L_uacp_64:
    ld      t4,   0(t0)
    sd      t4,   0(a0)
    ld      t4,   8(t0)
    sd      t4,   8(a0)
    ld      t4,  16(t0)
    sd      t4,  16(a0)
    ld      t4,  24(t0)
    sd      t4,  24(a0)
    ld      t4,  32(t0)
    sd      t4,  32(a0)
    ld      t4,  40(t0)
    sd      t4,  40(a0)
    ld      t4,  48(t0)
    sd      t4,  48(a0)
    ld      t4,  56(t0)
    sd      t4,  56(a0)
    addi    t0, t0, 64
    addi    a0, a0, 64
    bne     a0, t3, .L_uacp_64
    beqz    t1, .L_uacp_next_page

.L_uacp_8_chk:
    andi    t2, t1, -8
    beqz    t2, .L_uacp_1_chk
    add     t3, a0, t2
    andi    t1, t1, 7
.L_uacp_8:
    ld      t4, 0(t0)
    sd      t4, 0(a0)
    addi    t0, t0, 8
    addi    a0, a0, 8
    bne     a0, t3, .L_uacp_8

.L_uacp_1_chk:
    beqz    t1, .L_uacp_next_page
    add     t3, a0, t1
.L_uacp_1:
    lbu     t4, 0(t0)
    sb      t4, 0(a0)
    addi    t0, t0, 1
    addi    a0, a0, 1
    bne     a0, t3, .L_uacp_1

.L_uacp_next_page:
    bnez    a5, .L_uacp_page
    sd      zero, 0(a7)             /* disarm g_uaccess_fixup_pc */
.L_uacp_ok_ret:
    li      a0, 0
    ret

.L_uacp_fault:
    la      a7, g_uaccess_fixup_pc
    sd      zero, 0(a7)
    li      a0, -14
    ret
