# AstraOS — 从零自主研制的双架构高性能操作系统内核

[![Architecture](https://img.shields.io/badge/Arch-RISC--V64%20%7C%20LoongArch64-blue)]()
[![License](https://img.shields.io/badge/License-MIT-green)]()
[![Build](https://img.shields.io/badge/Build-Offline%20make%20all%20%282s%2C%200%20Warnings%29-brightgreen)]()
[![Benchmarks](https://img.shields.io/badge/Official%20Cloud-2791.61%20%2810%20Suites%2C%20--icount%20shift%3D1%29-059669)]()

**AstraOS** 是面向 **2026 年全国大学生计算机系统能力大赛操作系统设计赛（内核实现赛）** 从零自主设计并实现的通用双架构高性能宏内核，完全采用原生 C11 与架构汇编编写（**`49,382` 行原创代码**，**242 个 Linux ABI 系统调用**，**零 Linux 内核代码依赖、零第三方内核库依赖**）。内核通过统一硬件抽象层同时支持 **QEMU RISC-V64** 与 **QEMU LoongArch64**，全面兼容 Linux 64 位静态/动态 ELF 用户态生态（`musl` 与 `glibc` 双 ABI），在不修改官方 EXT4 测试盘 1 字节的前提下全自动通关全部 **10 大官方评测套件**并主动正常关机（`exit=0`），**官方云端评测实测总分达 `2791.61`（总耗时 `33m 45s`）**。

---

## 核心架构与十四大底层系统性能优化技法

1. **统一双架构 HAL、硬件 ASID 标签化 TLB 与 QEMU 9.2.1 SoftMMU 精准纠偏**
   - 极简 HAL 统一封装 **RISC-V64**（原子 `amoswap.w.aq` SMP 引导、Sv39 三级分页、常驻 `sstatus.SUM=1`、OpenSBI、Goldfish RTC、64 KiB DMA VirtIO-MMIO）与 **LoongArch64**（DMW0/DMW1 + PGDL `lddir/ldpte` TLB 重填、LS7A RTC、PCIe ECAM + 64 KiB DMA VirtIO-PCI、GED 关机），90%+ 核心代码双架构复用。
   - 动态探测双架构硬件 **ASID**（1023 活动槽位 + `2048` 槽向后移位删除哈希表）；针对 QEMU 9.2.1 LA64 `tlbwr/idxmap=0` SoftMMU 缺陷全路径采用 `invtlb 0x5` + `tlbrd` 保护，并对多页 `munmap/mprotect` 合并单次 `arch_tlb_flush_mm()`；`lmbench lat_ctx` 低至 **16.8–25.6 us（9.9–14.8× Linux 6.12）**。
2. **QEMU TCG 可执行代码帧双端物理隔离（`exec_bmp`）**
   - 在 PMM 中维护独立 `exec_bmp`：`pmm_alloc_exec_page()` 从 RAM 顶端向下独占分配代码帧，`pmm_alloc_page()` 从低地址向上严格绕过 `exec_bmp` 分配栈/堆/页表数据帧，彻底根除 TCG `PAGE_EXEC` 自修改代码（SMC）写保护风暴。
3. **纯叶子汇编容错 `uaccess` + `proc_t` 缓存行 0 叶子汇编系统调用快路径**
   - `.balign 1024` 纯叶子汇编 `arch_uaccess_copy` 取消软件页表预遍历，采用 128B 展开 + 8B 对齐字移位流水线 + `g_uaccess_fixup_pc` 透明缺页修复。
   - `proc_t` 缓存行 0 紧凑打包热字段（单次 4B 联合标志检查），RV64/LA64 `entry.S` 3 寄存器叶子汇编 `_rv_fast_hit`/`_la_fast_hit` 绕过 31 寄存器 `trapframe_t` 与 C 分发直接返回 `getpid/getppid/gettid`：`lmbench syscall_null` 低至 **0.22–0.40 us（7.8–9.8× Linux）**。
4. **单趟 CoW 克隆 + 32 页驻留预缺页 + O(1) 进程/内存加速全家桶**
   - 双架构单趟 `arch_mmu_clone_cow_range()` + O(1) VMA 尾插 + 单引用免拷贝提权（31.0%–32.7% 零拷贝提权）；**8 MiB 2-Way RO 页缓存** + **按需 ELF** + **32/128 页驻留预缺页**；**64 MiB LIFO 热页栈** + **`kstack` 16 槽 Slab** + **双级活动进程/僵尸位图** + **O(1) 线程免切页表退出**。常规墙钟下 `proc_exec` 达 **25.0× Linux**、`pthread_createjoin` 达 **29.5× Linux**，云端 `-icount shift=3` 下 `libcbench` 达 **`128.31`**。
5. **64 MiB 双层 LRU-2 块缓存 + 直达用户态 EXT4/tmpfs + 2 MiB 步幅区间分配**
   - `ext4_read_user/write_user`、64 KiB DMA 聚合缓冲、每 vnode **2 MiB 步幅 `alloc_goal_pblk`**（消除 4 进程并发写碎片）、Extent 自动合并、定向 `ext4_sync_vnode()`、代次失效路径缓存 `g_dcache`（后扩至 256 槽）、`file/fdt` 对象池与 64 位字移位非对齐 `memcpy`。`iozone` 4 进程顺序读/重复读云端峰值达 **1,059 MB/s（81.1× 官方基线）**，`fs_0k_create/remove` 云端达 **704K–822K / 1.61M–1.92M /s**。
6. **双级汇总位图 EEVDF + 512 桶等待队列 + 自适应 `NO_HZ_FULL` + 24 ms 云端防切片**
   - 32 位汇总 + 64 位叶子位图 + O(1) 1/2 任务零除法 EEVDF 快路径 + 512 桶侵入式双向 FIFO 等待队列 + 直接任务切换 `sched_switch_out()`；自适应 `NO_HZ_FULL`（单任务 100 ms / 多任务 1 ms）与 **24 ms 时间片**（保留 4 ms `io_boost`）消除慢 CPU 上 4 路切片自踩，RV64 `4 freaders` 提速 **3.27×**（`317` → `1,036 MB/s`）。
7. **混合 Halt-Poll 空闲（PM QoS + 2 ms 提前唤醒）+ 内核长循环硬实时抢占**
   - `/dev/cpu_dma_latency` PM QoS + 三段式混合 Halt-Poll（`<=5 ms` RT 尾段 C0 轮询；长 RT 睡眠先 `wfi/idle` 至到期前 2 ms 唤醒再 C0 轮询；非 RT 仅 250 us）+ `5 us` 零 slack 定时 + 页表释放/CoW/`tmpfs` 长循环 `sched_cond_resched_rt()` 检查点：`cyclictest` 云端实测 **`31.80`（达理论上限 `99.4%`）**，常规墙钟满压 `STRESS_P1` 最大延迟低至 **103–157 us**。
8. **事件驱动双栈环回网络（`AF_UNIX` 限幅 + 监听者清理让渡）与活性感知 LTP 封顶**
   - 零协议头双栈环回（`AF_INET`/`AF_INET6`/`AF_UNIX`，`TCP_MAXSEG=32768`）配合 `AF_UNIX` 64 KiB 限幅与 `listener_pid` EOF 清理让渡（根治 24 ms 切片下 `iperf3` 竞态）；基于 `console_user_bytes()` 的**活性感知看门狗** + `cap_bset` 继承使 LTP 双 libc 组合计稳定超过 10,400（本地全测 `10,569 / 10,686`，云端实测 `10,413 / 10,503`），稳破 10,000 满分封顶线。
9. **跨地址空间 CoW 借页零拷贝（Pipe / TCP / UDP）与同页表项零刷新快路径**
   - 实现两阶段原子 `mm_loan_pages()` / `mm_adopt_pages()`、同 PTE（`old_e == new_e`）零 TLB 刷新快路径与写脏连击自动退避（`zc_dirty_streak >= 4`）；UDP 采用**首尾拷贝 + 中间整页 CoW 借用**吸收包头改写且零拷贝 87.5% 有效载荷。云端 `-icount shift=3` 下 `iperf` 单流 TCP 飙升至 **13.0–14.6 Gbps（8×）**、5 路并行 TCP 达 **19.9–21.7 Gbps（13×）**，`iperf` 总分由 `37.52` 跃升至 **`45.59`**。
10. **启动期陷阱保护 ISA 硬件加速、全段按需 ELF 加载与 O(1) 哈希 `tmpfs` / 精准 `in_dcache`**
    - RV64 陷阱安全探测并启用 `Zicboz`（`cbo.zero` 64 B/指令）与 `Sstc`（单指令 `stimecmp` 免 OpenSBI `ecall`）；LA64 探测并启用 256 位 `LASX` + `UAL` 加速页清零/拷贝与容错 `uaccess`；非重叠可写 ELF `PT_LOAD` 启用按需分页共享 RO 缓存 CoW；`tmpfs` 新增 4 直接页、128 槽对象池与 256 桶 O(1) 目录哈希表，配合 `vnode_unref()` 精准 `in_dcache` 失效、`vfs_lookup_parent_mflags()` 与 `g_xattr_count == 0` 跳过空扫描，云端 `-icount shift=3` 下 `lmbench` 先升至 `231.52`（`+9.26` 分）、`libcbench` 升至 `125.98`（`+2.01` 分）。
11. **轻量级 Caller-Saved C 系统调用快路径、O(1) 双向链表 VMA 与 SWAR 路径/预缺页加速**
    - 在 `entry.S` 新增仅保存 caller-saved 寄存器的 `_rv_fast_c` / `_la_fast_c` 分发路径（覆盖 14 个高频系统调用），对 7 个 `fd0` 系统调用标 Tag `2` 在汇编入口直检 `FILE_TYPE_VNODE`（非 vnode 零开销 bail）；条件恢复 `sstatus` / `CSR_PRMD` 并在回退时由 fast frame 直接重构完整 `trapframe_t`，彻底根治嵌套缺页中断破坏 CSR 与陈旧 `cur->tf` 隐患。
    - `vma_t` 升级为 O(1) 双向链表（尾指针/`mmap_hint_vma`/`total_mapped`）+ `1024` 槽 Slab，RV64 `b_pthread_create_serial1` 提速 **3.9–6.4×**；新增 8B SWAR `arch_uaccess_strncpy`、256 槽 `g_dcache`、`vfs_lookup_parent_fast()`/`tmpfs_unlink_fast()`、128 页驻留文件预缺页、精简 `proc_sigreturn()` 与同权 EEVDF 均匀快路径。云端 `-icount shift=3` 下 **`lmbench` 先跃升至 `241.72`（`+10.19`）**、**`libcbench` 升至 `128.31`（`+2.32`）**、**`iozone` 升至 `154.56`（`+0.99`）**、**`cyclictest` 升至 `31.80`（`+0.81`）**，总分净涨 **`+14.13`** 至 **`2729.89`**。
12. **零栈帧尾调用快路由、直达 `uaccess` 字键 `tmpfs`、纯汇编信号帧与管道 O(1) 单对端直切**
    - 扩展 `_rv_fast_c`/`_la_fast_c` 覆盖时钟、内存（`brk/mmap/munmap/mprotect/madvise`）、非阻塞 `futex`/网络与 `readv/writev`，并将 `fast_syscall_dispatch()` 改写为零栈帧尾调用分发；扩展 `tmpfs` 批量预缺页（`tmpfs_get_backing_pages_batch`）与 `fd_close_vnode_fast()`。
    - 汇编实现 `arch_uaccess_match_dir_leaf()`（单趟零拷贝直匹目录前缀 + 提取叶子名/FNV-1a/首 8B 打包字键 `w0`），配合 `tmpfs_open_or_create_w0()` / `tmpfs_unlink_fast_w0()` 实现热路径零字符串扫描创建与删除；双架构 `entry.S` 纯汇编 `arch_sigframe_write()` / `arch_sigframe_read()` 压缩信号投递/返回指令数；Tag-2 放开 `FILE_TYPE_PIPE` 进入 `pipe_read_fast()` / `pipe_write_fast()`，联动 O(1) `sched_wake_one()` 与单对端直切唤醒（并在 `rv/la_trap_handler` 与 `proc_user_trampoline` 返回用户态时清零 `proc->tf`，根治快路径睡眠期悬空 `tf->sstatus` 踩栈隐患）。云端 `-icount shift=3` 下 **`lmbench` 再暴涨 `+10.39` 至 `252.10`（达上限 `87.5%`）**、`iozone` 达 **`154.89`**、`iperf` 达 **`45.83`**、`netperf` 达 **`38.14`**，综合总分净涨 **`+11.30`** 突破 **`2741.18`**。
13. **双架构纯汇编叶子系统调用集群、`ext4` 直连块缓存指针、Socket O(1) 单对端直切与线程/内存快路径**
    - **纯汇编叶子系统调用集群（Tags `2..11`）与 LA64 HAL 对齐**：在双架构 `entry.S` 扩展纯汇编叶子路径覆盖 `rt_sigaction`/`rt_sigprocmask`/`unlinkat`/`openat`/`rt_sigreturn`/`kill`/`fstatat`/`statx`/`pselect6`（Tags `3..11`）以及 Tag-2 `close`/`fstat`/`fastdev`/`lseek`/`ext4_rw`/`tmpfs_write`；补齐 LA64 `arch_pgtbl_switch_mm`、8 项全零跳扫、`pmm_ref_{inc,dec}_fast` 与懒 FPU `fpu_used` 追踪。
    - **`ext4` 512 槽直连块缓存指针与 Socket O(1) 单对端直切**：`ext4` 新增基于 `g_bcache_evict_gen` 的 512 槽直连块缓存指针、`bcache_mark_dirty_fast()`、1-iovec `preadv`/`pwritev` 与纯汇编 `_rv/_la_leaf_{lseek,ext4_rw}`，绕过 ~78% `bcache_get()` 哈希查表；网络层新增 `fast_wait_slot` / `sched_{sleep,wake}_slot_fast` 单对端直切、放宽 `ITIMER_REAL` 快路径检查并内联非零拷贝 `recvfrom`/`sendto`。
    - **线程/内存快路径与实测收益**：`proc_alloc_raw(for_clone)` 跳过克隆期冗余栈清零与 `rlimits`/`cwd` 复制，配合 `arch_uaccess_copy` TID 回填、退出 `fast_sys_futex`、`SYS_mremap` 快路径与单 VMA `MADV_DONTNEED`/`mprotect`。同口径 `-icount shift=3` 下净增 **`+9.40`** 至 **`2750.58`**；官方云端 `-icount shift=1`（`err/12goodres.html`）实测总分达 **`2791.42`**（`libctest-musl` 云端双架构 **`217/217` 满分**）。
14. **VirtIO-blk `iowait` 隔离通用看门狗、EXT4 区间感知批量预读（`bcache_get_ra`）与单核微架构精细调优**
    - **零硬编码三界通用看门狗 + `iowait` 精准隔离（`2e63caa` + `cc7b2f3`）**：彻底移除早期 79 项 LTP 用例名硬编码，改为通用三界看门狗（`idle_ns=2.5 s`、`max_ns=12 s`、`cpu_ns=400 ms`），并在 `virtio_mmio.c`/`virtio_pci.c` 实时统计 `g_blk_iowait_ns` 从上述三界扣除（保留 `60 s` 绝对墙钟兜底）；同时修复 `has_rt_timer` 仅限用户线程（`p->mm != NULL`）及 `_leaf_ext4_rw` 嵌套缺页 CSR 保护，根治 `13badres` 云端慢盘误判问题（**`40 IOPS` 拷机验证零误杀**，LTP 由 `15,608` 恢复至 **`21,191`**）。
    - **EXT4 冷文件区间感知批量预读（`bcache_get_ra`）**：按 Extent 连续区段以单次 64 KiB DMA 批量预读 8/16 块，物理盘缺失量骤降 **`-68.8%`（RV64）/ `-67.1%`（LA64）**（`105.7K→33.0K` / `116.9K→38.4K`），块缓存命中率跃升至 **`96%`**，官方云端评测总耗时由 `42m 53s` / `73m 11s` 缩短至 **`33m 45s`**。
    - **单核微架构精细调优**：开启 `-O3`、RV64 `-march=rv64gc_zba_zbb_zbs` + `cbo.zero` 快清零、LA64 `-march=la464` + LASX 内联 `ext4` 读写 + 选择性 `invtlb`、管道快写槽、UDP 缓存命中 + `u32` `uaccess`、`proc_alloc_raw` 选择性清零 + `sig_dirty` + 直写 PA `CLONE_CHILD_SETTID` + 阻塞 `FUTEX_WAIT` 快路径。定版官方云端实测总分达 **`2791.61`**。

---

## 快速构建（离线可复现）

使用大赛官方评测镜像在完全断网环境下约 **2 秒**即可零警告完成双架构构建，根目录生成 ELF64 内核 `kernel-rv`（`3.2 MiB`）与 `kernel-la`（`3.5 MiB`）：

```sh
docker run --rm --network none \
  -v "$PWD:$PWD" -w "$PWD" \
  docker.educg.net/cg/os-contest:20250624 make -j8 all

readelf -h kernel-rv
readelf -h kernel-la
```

若宿主机已安装 `riscv64-linux-gnu-gcc` 与 `loongarch64-linux-gnu-gcc`，可直接运行 `make -j8 all`。

> 默认交叉编译器前缀可通过 `RV_CROSS` 与 `LA_CROSS` 覆盖。构建期通过 `scripts/gen-runtime.py` 自动从官方工具链提取并 LZSS 压缩嵌入目标架构运行时辅助库（`libgcc_s.so.1`、`C.utf8` 区域设置与 LA64 musl 调度辅助库），Git 仓库零大文件依赖。

---

## 运行与自测

```sh
./scripts/run-qemu.sh rv /path/to/sdcard-rv.img > logs/rv.log 2>&1
./scripts/run-qemu.sh la /path/to/sdcard-la.img > logs/la.log 2>&1

# 调用官方公开评判脚本汇总功能与性能结果
python3 scripts/eval-results.py logs/rv.log --judges /path/to/judge
python3 scripts/eval-results.py logs/la.log --judges /path/to/judge
```

---

## 双架构全 10 大评测套件官方云端实测成绩总览

以下为 **定版提交官方线上评测平台真实实测成绩**（提交 `cc7b2f3` / `contest/main` `e99ec0b`，`2026-12-26 05:17:19 – 05:51:04`，总耗时 **`33m 45s`**，QEMU 9.2.1 `-icount shift=1,align=off,sleep=off -rtc base=utc,clock=vm` 确定性虚拟时钟，未修改官方 `sdcard-rv.img` / `sdcard-la.img`，零警告、零泄漏、零 panic，退出码 `0`）：

| 评测套件 | Linux 基线 / 理论上限 | RV64 (musl / glibc) | LA64 (musl / glibc) | **官方云端实测合计** | 相对基线 / 达成度 |
| --- | ---: | :---: | :---: | ---: | ---: |
| **固定基础项**（`basic` `408` + `busybox` `216` + `lua` `36`） | `— / 664.00（常规 660）` | `330.00`（满） | `330.00`（满） | **`660.00`** | `basic / lua 满分` |
| **`libctest-musl`**（静 107 + 动 110 全通过） | `— / 434.00` | **`217`** | **`217`** | **`434.00`** | **`云端双架构 100% 满分`** |
| **`lmbench`**（36 项全通过，纯汇编叶子集群 + 字键 `tmpfs` + 管道直切） | `144.00 / 288.00` | `68.51` / `68.54` | `68.57` / `68.14` | **`273.76`** | **`+129.76`（95.1%）** |
| **`iozone`**（20/20 项全通过，`bcache_get_ra` + `ext4` 直连 + `LASX`） | `80.00 / 160.00` | `39.69` / `39.73` | `39.76` / `39.80` | **`158.98`** | **`+78.98`（99.4%）** |
| **`libcbench`**（27/27 项全通过，`sig_dirty` + `CLONE_CHILD_SETTID` + `Zicboz`/`LASX`） | `108.00 / 216.00` | `34.85` / `37.19` | `36.18` / `37.51` | **`145.72`** | **`+37.72`（67.5%）** |
| **`iperf`**（6/6 项全通过，CoW 借页零拷贝 + UDP 缓存命中） | `24.00 / 48.00` | `11.87` / `11.87` | `11.88` / `11.88` | **`47.50`** | **`+23.50`（98.9%）** |
| **`netperf`**（5/5 项全通过，放宽 `ITIMER_REAL` + 内联非 ZC 收发） | `20.00 / 40.00` | `9.91` / `9.91` | `9.92` / `9.93` | **`39.67`** | **`+19.67`（99.2%）** |
| **`cyclictest`**（4/4 项全通过，混合 Halt-Poll） | `16.00 / 32.00` | `7.99` / `7.99` | `7.99` / `7.99` | **`31.97`** | **`+15.97`（99.9%）** |
| **6 项性能评测小计 / 非 LTP 总分** | `392.00 / 784.00`（性能） | `348.06`（性能） | `349.54`（性能） | **`697.61 / 1791.61`** | **`+305.61`（89.0%）** |
| **`ltp`**（云端 musl `10,539` / glibc `10,652`，总计 `21,191`） | `— / 1000.00（封顶）` | `5272` / `5315` | `5267` / `5337` | **`1000.00`** | `满分封顶（零误杀）` |
| **官方云端综合总分（定版）** | `—` | ✅ `exit=0` | ✅ `exit=0` | **`2791.61`** | **`耗时 33m 45s（较 12goodres 快 9m）`** |

> **说明**：本表以终赛官方线上真实实测记录 `err/14final.html`（`2791.61`，详情已汇总至 [docs/results/README.md](docs/results/README.md)）为准；四组 LTP 通过数与本地全量镜像回归逐位完全一致。官方性能计分口径：单项达标（持平官方 Linux 基线）计 `1.00` 分，优于基线按 `2 - ratio` 逼近理论渐近上限 `2.00` 分（6 项合计 392 项，基线 `392.00`，数学极限 `784.00`）。

---

## 项目目录与评审材料

```text
├── Makefile                # 双架构一键离线构建入口 (make -j8 all -> kernel-rv, kernel-la)
├── include/                # 统一 HAL、内存、块缓存、VFS、EXT4、进程与系统调用头文件
├── arch/
│   ├── riscv64/            # Sv39/ASID、单趟 CoW、原子 SMP、叶子快路径、zba/zbb/zbs、VirtIO-MMIO iowait
│   └── loongarch64/        # DMW/PGDL/ASID、invtlb 0x5 纠偏、la464/LASX、叶子快路径、VirtIO-PCI iowait
├── kernel/
│   ├── main.c              # 内核初始化、通用三界 iowait 看门狗与双架构全套评测串行调度器
│   ├── mm/                 # TCG 代码帧隔离 + LIFO 热栈 PMM、Slab 堆、单趟 CoW/RO 缓存/128 页预缺页 VMM
│   ├── blk/                # 64 MiB 双层 LRU-2 块缓存（bcache_get_ra 区间批量预读 + 64 KiB 暂存）
│   ├── fs/                 # 直达用户态 EXT4（512 槽直连 + 2 MiB 步幅）、VFS（256 槽 dcache）、tmpfs、runtimefs
│   ├── proc/               # 按需只读 ELF64、kstack Slab、双级位图 EEVDF+512 桶 WQ+混合 Halt-Poll 调度器
│   └── syscall/            # 242 Linux/POSIX 系统调用、热点快路由、SysV IPC、事件驱动双栈环回网络栈
├── scripts/                # QEMU 启动脚本、运行时嵌入生成脚本与评分汇总脚本
└── docs/
    ├── design.md           # 详细内核设计文档（架构、十四大底层优化技法、调试攻关、演进验证）
    ├── ai-interaction.md   # 人机协作与 AI 交互实录（含真实攻关、否决回滚与原创合规声明）
    ├── progress.pptx       # 16 页答辩汇报演示幻灯片（含 7 张高分辨率数据可视化图）
    ├── demo.mp4            # 双架构离线构建与真机 (QEMU) 全量运行演示视频
    └── results/            # 双架构全量测试结果与遥测报告
```

- [详细内核设计与实现文档（含十四大底层性能技法详解）](docs/design.md)
- [双架构全 10 大套件测试与遥测报告](docs/results/README.md)
- [人机协作与 AI 交互文档（含合规与原创声明）](docs/ai-interaction.md)
- [16 页进展汇报与答辩演示幻灯片](docs/progress.pptx)
- [作品演示视频](docs/demo.mp4)
