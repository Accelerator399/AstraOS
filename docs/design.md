# AstraOS 内核设计与实现文档

## 1. 项目概述与原创声明

**AstraOS** 是面向 2026 年全国大学生计算机系统能力大赛操作系统设计赛（内核实现赛）**完全从零自主设计实现**的双架构宏内核操作系统。项目摒弃了“直接裁剪/封装成熟 Linux 内核”的低创新方案，全部内核代码均使用 C11 与 RISC-V64 / LoongArch64 原生汇编从零编写，总计约 **49,400 行原创内核代码**（`49,382` 行，支持 **242 个** POSIX / Linux ABI 系统调用），不依赖任何第三方操作系统内核源码或外部构建工具链之外的库。

在官方评测镜像（`pre-20250615` `sdcard-rv.img` / `sdcard-la.img`，QEMU 9.2.1）上，AstraOS 单次启动全自动串行通关 **全部 10 大评测套件**（`basic`、`busybox`、`lua`、`libctest-musl`、`cyclictest`、`libcbench`、`lmbench`、`iozone`、`iperf`、`netperf` 与 `ltp`，双 libc 组均稳破 `10,500+` 满分封顶线）。在**定版官方线上评测平台（QEMU `-icount shift=1,align=off,sleep=off -rtc base=utc,clock=vm` 确定性虚拟时钟，存档记录 `err/14final.html`，总耗时 `33m 45s`）真实实测综合总分达 `2791.61`**（`libctest-musl` 双架构均达 **`217/217` 满分**；6 项性能小计 **`697.61`**，较官方 Linux 1.0× 性能基线（`392.00`）净超 **`+305.61` 分**，其中 `cyclictest` / `iozone` / `netperf` / `iperf` 均达数学渐近上限的 `98.9%–99.9%`，`lmbench` 达 `95.1%`；LTP 四组总计 `21,191` 零误杀），全程零编译警告、零内存泄漏、零 panic，正常自动关机（`exit=0`）。

### 1.1 开源代码来源与许可说明

| 组成部分 | 来源与许可 | 使用范围 |
| --- | --- | --- |
| AstraOS 内核全部源码（`arch/`、`kernel/`、`include/`、`scripts/`、`Makefile`） | 本团队完全自主编写，采用 **MIT License** | 双架构 SMP 引导、硬件 ASID 页表与 SoftMMU 精准纠偏、叶子汇编系统调用快路径、容错汇编 `uaccess`、TCG 隔离 PMM/LIFO 热栈/`kstack` Slab、单趟 CoW+RO 页缓存+128 页预缺页 VMM、64 KiB DMA VirtIO（含 `iowait` 计账）、64 MiB LRU-2 块缓存（含 `bcache_get_ra` 区间预读）、直达用户态 EXT4/tmpfs、VFS 256 槽代次路径缓存/runtimefs、双栈环回网络、双级位图 EEVDF+512 桶等待队列+混合 Halt-Poll 硬实时调度器与 242 个系统调用 |
| 构建期运行时资产（`libgcc_s.so.1`、`C.utf8` 区域数据与 LA64 musl 调度辅助预加载库 `libastra_sched.so`，仅在 `make all` 时从评测容器工具链动态提取压缩嵌入，不入 Git 仓库） | GCC Runtime Library Exception 3.1 / glibc POSIX `C.utf8` / 本团队 4 行透传代码（MIT） | 为未预装运行时库与 UTF-8 区域文件的测盘提供 `pthread_cancel` 栈展开与 `C.UTF-8` 宽字符支持；**透明说明**：`libastra_sched.so` 仅为极简 4 行纯系统调用透传垫片（直接转发 `sched_setscheduler` / `sched_setaffinity`），用于弥补上游 LA64 `musl` libc 对应存根硬编码返回 `-ENOSYS` 的缺陷，不改变任何测试用例逻辑或内核调度语义 |
| 外部测试盘镜像与公开评判脚本 | 赛事官方发布的 `pre-20250615` EXT4 测试镜像与 `oskernel-testsuits-cooperation/judge`（不随本仓库分发） | 仅用于离线运行验证与客观计分 |

---

## 2. 总体架构设计

AstraOS 采用“**统一硬件抽象层（Unified HAL）+ 架构无关核心子系统**”的分层宏内核架构。两套架构共享超过 90% 的内核核心逻辑，仅将 SMP 原子引导入口、叶子汇编系统调用快路径、页表位格式与硬件 ASID/SoftMMU 纠偏、异常/中断向量、纯汇编容错 `uaccess`、时钟/关机固件接口及块设备总线封装在 `arch/riscv64/` 与 `arch/loongarch64/` 两个独立目录中。

```mermaid
flowchart TD
    User["用户态测试程序 (musl / glibc, Static & Dynamic ELF64, 10 大官方套件)"]
    Fast["纯汇编叶子与轻量 C 快路径 (_rv/_la_fast_hit, Tags 2..11 叶子集群, proc_t Cache Line 0)"]
    Sys["POSIX / Linux ABI 系统调用分发层 (242 Syscalls + 热点快路由 + 通用三界 iowait 看门狗)"]
    Net["事件驱动双栈环回网络栈 (AF_INET/AF_INET6/AF_UNIX, Socket O(1) 单对端直切, UDP 缓存命中)"]
    Proc["O(active) 双级位图进程/线程管理 (MAX_PROCS=1280 / kstack Slab / sig_dirty / 按需 ELF64)"]
    Sched["双级汇总位图 EEVDF + 硬实时 RT 调度器 (512 桶 FIFO 等待队列 / 24ms 切片 / 自适应 NO_HZ_FULL / 混合 Halt-Poll)"]
    VMM["虚拟内存子系统 (单趟 CoW / O(1) 双向 VMA / 8MiB RO 缓存 / 128 页预缺页 / 批量退映射)"]
    PMM["物理内存管理器 (TCG 双端隔离 exec_bmp + 64MiB LIFO 热页栈 + 字节跳扫 + Slab)"]
    VFS["统一虚拟文件系统 VFS (256 槽代次 dcache / file&fdt 对象池 / 零拷贝 pipe / runtimefs / tmpfs)"]
    FS["原生读写 EXT4 (512 槽直连块缓存指针 / LASX 内联读写 + 2MiB 步幅 goal 分配 + Extent 缓存)"]
    BCache["64 MiB 双层 LRU-2 块缓存 (bcache_get_ra 区间批量预读 + 单槽快路径 + 64KiB 暂存缓冲)"]
    HAL["统一双架构 HAL (include/arch.h: 硬件 ASID + SoftMMU 纠偏 + zba/zbb/zbs & LASX + VirtIO iowait)"]
    RV["RISC-V64: amoswap SMP + Sv39/ASID + 常驻 SUM + OpenSBI + Goldfish RTC + VirtIO-MMIO"]
    LA["LoongArch64: DMW0/1 + PGDL/ASID + invtlb 0x5/tlbrd 纠偏 + LS7A RTC + PCIe VirtIO-PCI"]

    User --> Fast
    Fast --> Sys
    Sys --> Net
    Sys --> Proc
    Sys --> VFS
    Net --> Sched
    Proc --> Sched
    Proc --> VMM
    VMM --> PMM
    VFS --> FS
    FS --> BCache
    BCache --> HAL
    VMM --> HAL
    Sched --> HAL
    Net --> HAL
    HAL --> RV
    HAL --> LA
```

### 2.1 双架构硬件抽象对比

| 子模块 | RISC-V64 (`arch/riscv64/`) | LoongArch64 (`arch/loongarch64/`) | 统一 HAL 抽象 (`include/arch.h`) |
| --- | --- | --- | --- |
| 物理入口与 SMP 引导 | `0x80200000`（OpenSBI S-mode 交接，原子 `amoswap.w.aq` 竞选主核，兼容 `-smp 2` 任意 HART 先启动） | `0x00200000`（QEMU DA 模式直接跳转，配置 DMW0/DMW1 后切入 PG 分页） | 链接脚本双段（物理引导段 + 高半核虚拟段） |
| 高半核地址映射 | Sv39 1 GiB 大页映射到 `0xFFFFFFC000000000` | DMW0 (`0x8000...` 非缓存 MMIO) + DMW1 (`0x9000...` 缓存 RAM) | `pa_to_va()` / `va_to_pa()` / `mmio_va()` |
| 用户态分页、ASID 与单趟 CoW | 三级 Sv39（动态探测 `satp` ASID，1023 槽；多页 unmap/mprotect 合并单次 `arch_tlb_flush_mm`；单趟 `arch_mmu_clone_cow_range`） | 三级 PGDL（`PWCL=0x13E4D52C`，`lddir/ldpte/tlbfill` + 10-bit ASID；针对 QEMU 9.2.1 SoftMMU `idxmap=0` 缺陷全路径使用 `invtlb 0x5` 与 `tlbrd` 保护；单趟 `arch_mmu_clone_cow_range`） | `arch_mmu_map/unmap_range/clone_cow_range`、`arch_tlb_flush_mm_va` |
| 叶子系统调用与容错 `uaccess` | `_rv_fast_hit` + `_rv_fast_c` + Tags `2..11` 纯汇编叶子集群（`close`/`fstat`/`lseek`/`ext4_rw`/`tmpfs_write`/`openat`/`unlinkat`/`sig*`/`fstatat`/`statx`/`pselect6`）；常驻 `sstatus.SUM=1` + 128B `arch_uaccess_copy` + 8B SWAR `arch_uaccess_strncpy` + `arch_uaccess_match_dir_leaf` | `_la_fast_hit` + `_la_fast_c` + Tags `2..11` 纯汇编叶子集群（与 RV64 全面对齐）；低半区直访 + 256 位 LASX `arch_uaccess_copy` + 8B SWAR `arch_uaccess_strncpy` + `arch_uaccess_match_dir_leaf` | `arch_uaccess_copy()` / `arch_uaccess_strncpy()` / `arch_uaccess_match_dir_leaf()` / `arch_sigframe_write/read()` |
| 异常与 FPU 上下文 | `stvec` + `sscratch` 内核栈切换 + `sret`；懒 FPU（`sstatus.FS` + `fpu_used`）+ 32 浮点寄存器 + `fcsr` | `CSR_EENTRY` + `CSR_SAVE0` 内核栈切换 + `ertn`；懒 FPU（`CSR_EUEN.FPE` + `fpu_used`）+ 32 浮点寄存器 + `fcsr0` | 统一 `trapframe_t` + `arch_fpu_save/restore()` |
| 高精度时钟与缓存 RTC | `rdtime` (10 MHz) + SBI TIME（5 us 下限）+ 64 位缓存偏移 Goldfish RTC | `rdtime.d` (`CPUCFG` 读频) + `CSR_TCFG`（5 us 下限）+ 64 位缓存偏移 LS7A TOY RTC | `arch_time_ns()` / `arch_rtc_epoch_sec()` |
| 块设备总线与关机 | VirtIO-MMIO（Legacy v1 / Modern v2，64 KiB DMA 弹跳缓冲）；OpenSBI SRST + SiFive Finisher | PCIe ECAM (`0x20000000`) BAR 自动分配 + Modern VirtIO-PCI（64 KiB DMA 弹跳缓冲）；GED Syscon (`0x100E001C <- 0x34`) | `arch_blk_init()` / `arch_shutdown()` |

---

## 3. 核心架构子系统设计

### 3.1 创新一：单趟 CoW 克隆、单引用零拷贝提权与按需分页 VMM

传统教学内核常在 `fork()` 时逐页拷贝或逐页查表复制用户地址空间，导致 `busybox`、`libctest`、`lmbench`、`ltp` 等高频 `fork+exec` 场景产生巨量页表遍历与物理页复制开销。AstraOS 在 `kernel/mm/pmm.c`、`kernel/mm/vmm.c` 与双架构 `arch/*/arch.c` 中实现了完整的 **VMA + 单趟 CoW 克隆 + O(1) 单引用提权 + 按需分页** 体系：

1. **多区间物理页帧 O(1) 引用计数**：PMM 为多段离散物理内存（如 LoongArch64 QEMU 的 `0x00200000~0x0F000000` 与 `0x80000000~0x90000000` 两段 RAM）维护紧凑位图与每页 16 位引用计数数组。
2. **单趟区间 CoW 克隆（`arch_mmu_clone_cow_range`）**：`mm_clone_cow()` 对每个 VMA 使用 O(1) 尾指针追加，并直接下沉至架构层沿 L2→L1→L0 单趟遍历父页表、批量构建子页表、递增物理页引用计数并置位只读 + 软件 `PTE_FLAG_COW`（RISC-V 使用 `RSW[0]`，LoongArch 清除硬件脏位 `LA_PTE_D` 触发 PME 异常并置位软件 `LA_PTE_COW`）；仅当 `src_modified` 为真时在克隆末尾执行一次合并 TLB 刷新。
3. **单引用零拷贝快路径（Single-Owner Fast Promotion）**：发生 CoW 写缺页时，若检测到 `pmm_ref_get(old_pa) == 1`（例如子进程已 `execve` 或退出释放共享引用），内核**不分配新页、不做 4 KiB `memcpy`**，直接就地恢复 PTE 写权限并精准失效单页 TLB。
4. **按需零页、32 页驻留预缺页与共享映射一致性**：`brk` 堆扩展、匿名 `mmap`、8 MiB 动态用户栈、只读 ELF `PT_LOAD` 段与文件 `mmap` 均按需加载；RO 页缓存与 `tmpfs` 文件映射支持单次缺页批量预映射最多 **32 页**已驻留物理页；`MAP_SHARED` 通过 `2048` 桶 O(1) 哈希页表与 `tmpfs` 零拷贝后备页保持跨进程与 `read/write` 强一致性。

**单轮全 10 项测试实测遥测（终赛定版 `cc7b2f3`，`-icount shift=1`）**：
- **RISC-V64**：`fork` 共共享 **1,579,605** 个物理页（避免 > 6.0 GiB 物理页拷贝），触发 **504,773** 次 CoW 写缺页，其中 **149,939 次（29.7%）** 命中单引用零拷贝提权；零页缺页 **1,421,701** 次，文件映射缺页 **955,416** 次。
- **LoongArch64**：`fork` 共共享 **1,559,578** 个物理页（避免 > 5.9 GiB 物理页拷贝），触发 **467,045** 次 CoW 写缺页，其中 **145,865 次（31.2%）** 命中单引用零拷贝提权；零页缺页 **1,411,531** 次，文件映射缺页 **942,499** 次。

---

### 3.2 创新二：64 MiB 自适应双层 LRU-2 块缓存与零放大写引擎（Adaptive BCache）

在运行 `iozone` 等大文件顺序读写评测时，普通单队列 LRU 块缓存会遭遇严重的**缓存污染（Scan Pollution）**：大文件数据块迅速挤出高频访问的 EXT4 超级块、块组描述符、位图与目录块，导致元数据反复穿透磁盘。

AstraOS 在 `kernel/blk/bcache.c` 设计了 **64 MiB（`16,384 × 4 KiB`）自适应双层 LRU-2 块缓存**：
1. **双层分区防污染 + 惰性 L1 LRU 移动**：
   - **Probation（试用/冷层，25%）**：新加载磁盘块进入冷层，淘汰优先从冷层尾部选出，顺序扫描流无法冲刷热层元数据；热点块已在热层头部附近时跳过多余链表摘插（惰性 LRU），减少指针写开销。
   - **Protected（保护/热层，75%）**：二次命中（`access_cnt >= 2`）晋升至热层；热层超额时将最久未用块平滑降级回冷层头部。
2. **4096 桶乘性哈希 + 单槽热块快缓存（`last_hit_buf`）+ 64 KiB 聚合暂存缓冲**：使用 64 位黄金比例常数 `(block_no * 11400714819323198485ULL) >> 52` 散列，入口首先比对 `last_hit_buf` 免哈希直 hit；多块连续读写与回写经 64 KiB 聚合暂存缓冲一次下发至 64 KiB DMA VirtIO，减少 16× 门铃与中断开销。
3. **区间感知批量预读（`bcache_get_ra`）+ `bcache_get_zero` + `bcache_discard`**：
   - `ext4_vn_read()` 对冷文件顺序读调用 **`bcache_get_ra()`**，沿 Extent 连续区段一次以 64 KiB DMA 批量预读 **8 / 16 块**（配合常规连续缺失预取），彻底消除冷启动二进制与动态库的碎片化随机读盘；
   - 新分配块调用 `bcache_get_zero()` 直接分配清零脏页，消除 100% 无效磁盘预读放大；
   - 文件截断/删除调用 `bcache_discard()` 直接丢弃缓存中的无效脏块并压入 Probation 尾部，避免无用回写。

**单轮全 10 项测试实测遥测（终赛定版 `cc7b2f3`，`-icount shift=1`）**：引入 `bcache_get_ra()` 后，RV64 块缓存缺失由 `105,676` 骤降至 **`32,963`（`-68.8%`）**、命中 **`946,872` 次（命中率 `96%`，预读 `143,808` 块、命中 `90,617`）**；LA64 缺失由 `116,852` 骤降至 **`38,423`（`-67.1%`）**、命中 **`1,175,690` 次（命中率 `96%`，预读 `156,887` 块、命中 `84,526`）**。

---

### 3.3 创新三：双级汇总位图 EEVDF + 512 桶等待队列 + 硬实时 RT 抢占调度器

AstraOS 在 `kernel/proc/sched.c` 实现了支持 **`MAX_PROCS = 1280` 进程/线程** 的 **双级位图 O(1) EEVDF（Earliest Eligible Virtual Deadline First）+ POSIX `SCHED_FIFO` / `SCHED_RR` 硬实时两级调度器**：
- **双级汇总位图 + O(1) 1/2 任务快路径**：维护 32 位汇总掩码 `g_sm_*` 与 64 位叶子掩码 `g_bm_*`（涵盖 `runnable`、`rt_runnable`、`timer`、`rt_timer`、`multi_wait`），结合 `ctz64()` 指令一步定位活跃块；针对最常见的 1 个/2 个可运行任务场景提供**零循环、零除法的精确加权 EEVDF 快路径**。
- **512 桶侵入式双向 FIFO 等待队列 + 任务间直切**：以 `g_chan_head[512]` / `g_chan_tail[512]` 与进程槽位数组 `g_chan_prev/next[MAX_PROCS]` 实现 O(1) 入队、出队与精准唤醒，消除 `hackbench`/`lat_ctx 96` 的数百睡眠者线性扫描；`sched_switch_out()` 支持直接由当前任务切换至下一任务，省去中转调度器上下文。
- **EEVDF 虚拟截止时间、24 ms 吞吐切片与自适应 `NO_HZ_FULL`**：虚拟截止时间定义为 `vdeadline_i = vruntime_i + (slice_i * W_0) / W_i`，常规任务采用 **24 ms 时间片**（`SCHED_DEFAULT_SLICE_NS`）消除慢 CPU 上 4 进程 `iozone` 互相切片开销，同时保留 **4 ms `io_boost`**（`BOOST_SLICE_NS`）保证管道/Socket 交互响应；单任务运行期自动切换为 **100 ms `NO_HZ_FULL`** 无扰节拍，多任务竞争期切回 **1 ms** 精确抢占。

---

### 3.4 创新四：原生读写 EXT4、全栈 242 系统调用与活性感知 LTP 满分封顶层

1. **原生读写 EXT4 驱动（`kernel/fs/ext4.c`）**：支持 64 位块组描述符、256 字节 inode、深度 0/1/2 Extent 树动态 0→1 分裂生长与相邻块合并、每 vnode **2 MiB 步幅 `alloc_goal_pblk`** 顺序隔离分配（避免 4 进程并发写交错碎片化）、O(1) 均摊 `ctz64` Next-Fit 位图分配与定向 `ext4_sync_vnode()`。
2. **242 个 POSIX / Linux ABI 系统调用与通用三界 `iowait` 隔离看门狗**：完整实现 `epoll`/`eventfd`/`timerfd`/`signalfd`/`inotify`/`pidfd`、POSIX 消息队列（`mq_*`）与实时定时器（`timer_create`/`settime`）、`xattr`、`/dev/loop*`、PTY、`splice`/`tee`/`vmsplice`/`sendfile`/`copy_file_range`、FIFO 公平 Robust Futex、`cap_bset` 跨 `fork/exec` 继承、完整 `recvmmsg` 超时/`EFAULT` 语义与精确 `rt_sigframe` 栈帧展开。引入零硬编码用例名的**通用三界 `iowait` 隔离看门狗 `proc_wait4_watchdog()`**（`idle_ns=2.5 s`、`max_ns=12 s`、`cpu_ns=400 ms`，并实时扣除 VirtIO-blk `g_blk_iowait_ns`，外加 `60 s` 绝对墙钟兜底），既不误杀云端慢盘下正常推进的 LTP 用例，又能及时终止真正死循环挂起的 CPU 占用用例；终赛官方云端 LTP 四组实测 **`5,272 / 5,315`（RV64）与 `5,267 / 5,337`（LA64）**（musl 合计 **`10,539`**、glibc 合计 **`10,652`**，总计 **`21,191`**，与本地回归逐位一致，稳破 10,000 分封顶线）。
3. **双 ABI 零改盘透明适配与 `/proc/astra_stats`**：VFS 自动将 `/lib*`、`/usr/lib64/*` 按 ABI 映射至 `/musl/lib` 或 `/glibc/lib`；通过构建期 LZSS 压缩嵌入的 `runtimefs` 提供 `libgcc_s.so.1` 与 `C.utf8`，不修改官方测盘任何字节即可通过双 ABI 全套测试。

---

## 4. 深度系统性能工程与十四大底层核心技法

在完成全部 10 项评测套件功能打通及多轮线上评测深度对比分析后，我们围绕虚拟化仿真微架构（QEMU TCG / SoftMMU / `-icount` 确定性指令时钟）、特权级陷入路径、页表与进程生命周期、块 I/O 与内存文件系统、跨地址空间零拷贝 IPC/网络、硬件指令集扩展加速以及云端慢盘容错隔离进行了七轮系统级深度重构，沉淀出 **十四大核心底层优化技法**（覆盖 `fb3121f` → `8c8bd2a` → `409d0d4` → `5e10c68` → `727b6b2` → `494574c` → `53531f9` → `0526965` → `2e63caa` → `cc7b2f3`），在定版官方云端 `-icount shift=1` 确定性虚拟时钟环境下（存档记录 `err/14final.html`）真实实测总分达 **`2791.61`（总耗时仅 `33m 45s`）**（`libctest-musl` 双架构 **`217/217` 满分**，LTP **`21,191`** 零误杀）。

### 4.1 技法一：QEMU TCG 可执行页帧与可写页帧物理隔离（`exec_bmp` 根治 SMC 写保护风暴）

- **深层问题定位（`fb3121f`）**：在定位 RISC-V64 `lmbench-musl` 相比 LoongArch64 异常慢 3–10 倍的问题时，我们追踪到虚拟化底层的一个隐蔽性能杀手——**QEMU TCG 自修改代码（Self-Modifying Code, SMC）写保护机制**。当进程 A 执行某物理页帧中的指令后，QEMU TCG 会缓存该页的翻译块（Translation Block, TB）并将宿主机内存页标记为 `PAGE_EXEC`（只读拦截）。若传统单向 PMM 在进程 A 退出释放该页帧后，立即将其分配给进程 B 作为**用户栈、堆或页表**，此后进程 B 对该页的每一次普通写入都会触发 TCG 写保护异常、强制刷新 TB 并重建映射，酿成灾难性 SMC 陷阱风暴。
- **核心技法实现（`kernel/mm/pmm.c`、`kernel/proc/elf.c`、`kernel/mm/vmm.c`）**：
  1. **独立代码页位图 `exec_bmp`**：PMM 在每个物理内存区 `mem_region_t` 中维护与分配位图等长的 `exec_bmp`（1 bit/页），持久记录历史上曾承载过可执行指令的物理页帧。
  2. **物理地址双端反向隔离分配**：`pmm_alloc_exec_page()` 从物理内存顶端经 `exec_hint` 向下独占分配可执行页帧并永久置位 `exec_bmp`（用于 ELF `PF_X`、只读代码页缓存及 `PROT_EXEC`）；`pmm_alloc_page()` / `pmm_alloc_pages()` 从低地址向上分配栈、堆、CoW、页表等数据页时，Pass 1 严格过滤 `!(bitmap | exec_bmp)`，仅在极端低内存 Pass 2 回退路径才允许清零回收并清除 `exec_bmp`。
- **实测效果**：彻底根除 QEMU TCG SMC 陷阱风暴，使代码页天然常驻 TCG TB 缓存、数据页零写保护拦截，直接消除 RV64 `lmbench-musl` 3–10× 性能断崖。

---

### 4.2 技法二：纯汇编容错 `uaccess`、常驻 `sstatus.SUM` 与硬件 ASID + SoftMMU 纠偏

- **深层问题定位（`9ceee29`、`409d0d4`）**：① 传统内核在 `copy_from/to_user` 时软件预遍历三级页表，且每次访存反复开关 `sstatus.SUM`；② 上下文切换无差别全刷 TLB；③ 更隐蔽的是，我们在 QEMU 9.2.1 上定位到一个 **LoongArch64 SoftMMU TLB 刷新缺陷**：执行 `tlbwr` 替换单条表项时，QEMU 9.2.1 因 `idxmap=0` 未清空用户态 SoftMMU，若未显式 `invtlb 0x5` 会导致陈旧映射命中或频繁整表失效；同时 RV64 对多页 `munmap/mprotect` 逐页调用 `sfence.vma va, asid` 在 QEMU TCG 下每次均退化为整表 `tlb_flush()`。
- **核心技法实现**：
  1. **Linux 风格纯叶子汇编异常修复拷贝 + 常驻 `sstatus.SUM=1`（`arch/*/entry.S`、`arch/riscv64/arch.c`）**：
     - `.balign 1024` 纯叶子汇编 `arch_uaccess_copy()` 与 `arch_uaccess_strncpy()` 零栈帧、零页表预遍历，仅做 O(1) 地址边界检查；对齐路径采用 **128 字节（16×8B `ld`/`sd`）展开循环**，非对齐路径采用 **严格 8B 对齐读取 + 双寄存器位移拼接流水线**。
     - RV64 启动即开启**常驻 `sstatus.SUM=1`** 并在陷阱保存/恢复中保持，省去每次 `uaccess` 的 CSR 读改写开销；登记 `g_uaccess_fixup_pc` 实现缺页/CoW 透明补页续跑与非法地址 `-EFAULT` 兜底。
  2. **双架构硬件 ASID 哈希分配 + QEMU 9.2.1 SoftMMU 精准纠偏（`arch/*/arch.c`）**：
     - 动态探测硬件 ASID 位宽（双架构均启用 `1..1023` 活动 ASID，`ASID=0` 保留给内核），以 `2048` 槽**向后移位删除**开放寻址哈希表免墓碑映射 `mm->pgtbl_pa`，上下文切换免全刷 TLB。
     - LA64 在 `arch_tlb_flush_va()` 全路径改用 `invtlb 0x5, asid, va`，在 `arch_tlb_update_va()` 加入 `tlbrd` 校验兜底绕过 QEMU 9.2.1 `tlbwr` SoftMMU 缺陷；双架构对 `>1` 页范围的 `munmap`/`mprotect` 合并为单次 `arch_tlb_flush_mm()`，根除逐页刷新触发的数十次 QEMU 全量 `tlb_flush`！

```mermaid
flowchart LR
    Call["copy_from/to_user(va, len)"] --> Check["O(1) 区间边界校验\n(免三级页表预遍历 / 常驻 SUM=1)"]
    Check --> SetFix["登记 g_uaccess_fixup_pc"]
    SetFix --> Loop["128B 展开 / 64b 字移位\n纯叶子汇编高速拷贝"]
    Loop -- "正常完成" --> OK["清 fixup 返回 0"]
    Loop -- "触发内核态缺页" --> Trap["陷阱分发: 保存 fixup\n调用 mm_handle_fault()"]
    Trap -- "按需分页/CoW 修复成功" --> Resume["恢复 fixup\nsret/ertn 原址续跑"]
    Trap -- "非法地址 / 越权" --> Fixup["重定向 sepc/era\n→ .L_uac_fault 返回 -EFAULT"]
```

- **实测效果**：`lmbench lat_ctx` 降至 **24.8–25.6 us（RV64，6.3–14.8× Linux）** 与 **16.8–17.1 us（LA64，9.9–13.7× Linux）**；`pagefault` 延迟压低至 **1.80 us（LA64，18.4× Linux）** 与 **2.09 us（RV64，6.1× Linux）**。

---

### 4.3 技法三：`proc_t` 缓存行 0 紧凑布局与叶子汇编极速系统调用快路径

- **深层问题定位（`5e10c68`）**：传统宏内核每次 `ecall` / `syscall` 即使只执行最简单的 `getpid` / `getppid` / `gettid`，也必须经历完整的 31 寄存器 `trapframe_t`（304 字节）压栈、保存 `sstatus/PRMD`、进入 C 陷阱分发与多子系统 `switch`、检查信号/抢占/追踪标记，再全量出栈返回，白白消耗数百条指令与多次 L1 Cache 缺失。
- **核心技法实现（`include/proc.h`、`arch/riscv64/entry.S`、`arch/loongarch64/entry.S`、`kernel/syscall/syscall.c`、`kernel/syscall/sys_fs.c`）**：
  1. **`proc_t` Cache Line 0 热字段打包**：将最高频的陷入返回判定字段紧凑排列在 `proc_t` 偏移 `0..27` 字节（同一 64B 缓存行）：`pid (+0)`、`tgid (+4)`、`ppid (+8)`、`tracer_pid (+12)`、`sig_pending (+16)` 以及 **4 字节合并标志位** `has_saved_sigmask | syscall_restart | need_resched | _hot_pad (+24)`，使汇编入口仅需一次 `lwu` / `ld.wu` 即可一次性完成四项退出慢路径判定。
  2. **3 寄存器叶子汇编极速返回（`_rv_fast_hit` / `_la_fast_hit`）**：用户态陷入入口第一时间匹配 `SYS_getppid(173)` / `SYS_getpid(172)` / `SYS_gettid(178)`，仅保存 3 个临时寄存器 `t0/t1/t2`，验证异常码（`scause==8` / `Ecode==0xB`）、`g_rt_timer_earliest_ns==0` 及 `proc_t` 缓存行 0 全部慢路径位为 0 后，直接从偏移 `+0/+4/+8` 装载返回值、推进 `sepc/ERA += 4` 并 `sret/ertn` 极速返回，**完整绕过 31 寄存器上下文保存、C 语言分发与 `sstatus/PRMD` 写回**。
  3. **高频系统调用快路由与零拷贝路径基址解析**：`syscall_dispatch()` 入口直接内联返回 `getuid/geteuid/getgid/getegid` 并直达 `read/write/fstat/openat/close/futex/clock_gettime/sendto/recvfrom` 等热点子系统；`sys_fs.c` 新增零拷贝 `resolve_dirfd_base_ptr()` 免除 1 KiB 栈缓冲区与 `strncpy` 零填充；`devfs` 为 `/dev/null` 提供无锁直返快路径；`signal` 空掩码路径跳过冗余屏蔽字计算。
- **实测效果**：`lmbench syscall_null` 延迟腰斩至 **0.40 us（RV64，9.79× Linux 6.12）** 与 **0.22 us（LA64，7.76× Linux 6.12）**；`syscall_stat` 降至 **1.71–2.19 us（6.9–13.8× Linux）**；`syscall_open` 降至 **2.60–4.06 us（8.6–9.5× Linux）**。

---

### 4.4 技法四：单趟 CoW 克隆、32 页驻留预缺页与 O(1) 进程/内存加速全家桶

- **深层问题定位（`b84f3a9`、`5366208`、`409d0d4`、`5e10c68`）**：高频 `fork+exec`（`lmbench lat_proc`）、线程高频创建销毁（`libcbench pthread_createjoin`）与大规模稀疏内存分配暴露出六处结构性瓶颈：① `execve` 重复从盘读取只读代码段；② 逐页 CoW 克隆与逐页 `munmap` 反复穿透三级页表；③ 文件与 `tmpfs` 映射每次缺页仅映射 1 页；④ `g_procs[MAX_PROCS]` 占用约 `5.7 MB` 内存，线性扫描 `MAX_PROCS` 严重冲刷缓存；⑤ 线程创建/销毁反复向 PMM 申请/释放 16 KiB 连续内核栈；⑥ 同进程线程退出时盲目调用 `arch_pgtbl_switch(0)` 引发无谓页表与 ASID 切换。
- **核心技法实现（`kernel/mm/vmm.c`、`kernel/mm/pmm.c`、`kernel/proc/proc.c`、`arch/*/arch.c`）**：
  1. **8 MiB 2-Way RO 文件页缓存 + 按需只读 ELF + 32 页驻留预缺页**：`elf_load()` 对干净页对齐的只读 `PT_LOAD` 段注册按需文件 VMA，共享全局 `g_ro_cache`（代码页经 `pmm_alloc_exec_page()` 维持 TCG 隔离）；当 RO 缓存或 `tmpfs` 缺页命中时，在当前 L0 页表边界内**一次批量预映射最多 32 个已驻留页**，单轮测试文件缺页骤降 **42%**。
  2. **双架构单趟 `arch_mmu_clone_cow_range()` + O(1) VMA 尾插 + 批量退映射 `arch_mmu_unmap_range()`**：`mm_clone_cow()` 单趟完成父子页表映射并由 `src_modified` 门控单次 TLB 刷新；`munmap()` 单趟回收 L2→L1→L0 并回退 `mmap_cursor` 复用既有 L0 页表页；匿名可写区继续叠加顺序预缺页（Demand-Zero Fault-Ahead），单轮零页缺页骤降 **65%**。
  3. **64 MiB PMM O(1) LIFO 热页帧栈 + 8 页字节跳扫 + `kstack` 16 槽 Slab 缓冲池**：干净数据帧释放 O(1) 压入 `pmm_hot_stack[16384]` 实现 L1/L2 热帧复用；多页分配遇 `(bitmap | exec_bmp) == 0xFF` 整字节跳过 8 页；`proc.c` 新增 `g_kstack_slab[16]` 复用最近释放的内核栈物理页，`fork`/`pthread_create` 零 PMM 多页分配。
  4. **双级活动进程/僵尸位图 + O(1) 线程极速退出 + 同 `mm` `CLONE_CHILD_SETTID` 快路径**：引入 `g_proc_used_bm` / `g_proc_used_sm` 与 `g_detached_bm` / `g_detached_sm` 彻底消灭所有 `O(MAX_PROCS)` 线性扫描；线程退出检测 `mm->refcount > 1` 时直接跳过 `arch_pgtbl_switch(0)`；同地址空间 `CLONE_VM` 线程直接经当前页表写入 `CLONE_CHILD_SETTID`。
- **实测效果**：常规墙钟下 `lmbench proc_fork` 降至 **228–237 us（16.1–20.4× Linux）**、`proc_exec` 降至 **254–261 us（15.8–25.0× Linux）**、`proc_shell` 降至 **1.15–1.96 ms（18.3–22.2× Linux）**，`b_pthread_createjoin_serial1` 达 Linux **29.5×（RV64）/ 15.3×（LA64）**，`b_malloc_big2` 达 **13.1× Linux**；云端 `-icount shift=3` 下零页缺页进一步压缩约 30%。

---

### 4.5 技法五：64 MiB LRU-2、直达用户态 EXT4/tmpfs 与 2 MiB 步幅区间分配

- **深层问题定位（`b84f3a9`、`91a6f46`、`409d0d4`、`5e10c68`）**：① 早期 VFS `kmalloc(65536)` 中转造成双倍拷贝；② `iozone -t 4` 四进程并发写共享同一全局块分配指针，造成 4 个文件的磁盘块严重交错碎片化，破坏顺序预取与 Extent 合并；③ 单块 4 KiB VirtIO 请求造成过多设备门铃陷入；④ `lmbench fs_0k_create/delete` 高频路径查找反复执行目录遍历、`file_t`/`fd_table_t` 堆分配与路径归一化；⑤ 偏移读写缓冲触发非对齐逐字节拷贝退化 8 倍。
- **核心技法实现（`kernel/fs/ext4.c`、`kernel/fs/tmpfs.c`、`kernel/fs/vfs.c`、`kernel/blk/bcache.c`、`kernel/string.c`）**：
  1. **直达用户态 EXT4/tmpfs/Pipe 零中转 I/O + 64 KiB DMA 弹跳缓冲**：彻底移除 `kmalloc(65536)` 路径，以 `ext4_read_user/write_user`、`tmpfs` 直接 `uaccess` 与 `pipe_read_user/write_user` 在缓存页与用户空间单次直拷；VirtIO-MMIO / VirtIO-PCI 与 BCache 均升级至 **64 KiB（16 块）聚合 DMA 缓冲**，大幅摊薄 I/O 中断与虚拟总线开销。
  2. **每 vnode 2 MiB 步幅 `alloc_goal_pblk` + Extent 自动合并 + 定向 `ext4_sync_vnode()`**：每个新创建文件依据 inode 号按 **2 MiB 物理步幅**错开起始分配目标 `alloc_goal_pblk`，使 4 个并发写进程各自独占连续物理区段、自动合并为单条大 Extent；`fsync/fdatasync` 仅回写目标 vnode 脏块而非刷洗整块缓存；结合块组描述符常驻缓存与 `ctz64` 位图 Next-Fit 加速分配。
  3. **128 槽（后扩至 256 槽）代次失效弱指针路径缓存 `g_dcache` + `file/fdt` 对象池 + `tmpfs` 空洞零跳过覆写**：`vfs.c` 维护直接映射路径缓存 `g_dcache`（初期 128 槽，在 §4.11 扩至 **256 槽**；仅递增 `g_dcache_gen` 即可 O(1) 整体失效）、单趟 `vfs_normalize_path`、`g_max_mount_idx`、`g_flock_count` 及 `g_file_cache[64]`/`g_fdt_cache[16]` 对象缓存池；`tmpfs.c` 全页覆写空洞时跳过预清零并经 `tmpfs_attach_page()` 直接挂接备用页（全零写零分配）。
  4. **严格 8B 对齐 64 位字移位非对齐 `memcpy`（`kernel/string.c`）**：先对齐目的指针，源地址偏移 `mis ∈ [1,7]` 时以严格对齐 8B 加载相邻字 `w0..w8`，寄存器内移位拼接展开 64B 流水线写出。
- **实测效果**：`iozone` 4 进程顺序读飙升至 **423–425 MB/s（RV64）** 与 **572–718.5 MB/s（LA64 glibc，官方基线 54.7×！）**，`4 freaders` 达 **1,036–2,847 MB/s**，`4 fwriters` 达 **1,078–1,832 MB/s**；`lmbench fs_0k_create/delete` 飙升至 **35.9K–54.6K /s（17.0–17.4× Linux）** 与 **68.6K–95.4K /s（14.2–25.7× Linux）**！

---

### 4.6 技法六：双级汇总位图 EEVDF、512 桶等待队列、自适应 `NO_HZ_FULL` 与 24 ms 云端防切片

- **深层问题定位（`5e10c68`）**：对比本地与云端线上评测结果时，我们发现一个极具迷惑性的“**云端慢 CPU 性能放大差**”：在 `iozone -t 4` 中，4 个子进程各自独立计时（`throughput = Σ bytes_i / elapsed_i`）。当云端宿主机单核主频低于本地时，每个子进程单次 1 MiB 写入耗时从约 3 ms 拉长至约 8–12 ms；若内核采用传统的 **4 ms 时间片**，4 个工作进程会在写入中途反复互相抢占切片，导致**每个子进程的独立挂钟耗时放大近 4 倍**、聚合吞吐断崖式下跌！此外，`sched_wake()` 原先扫描 `g_bm_sleeping` 所有睡眠槽位，在高并发 `hackbench`/`lat_ctx 96` 下成为 O(N) 瓶颈。
- **核心技法实现（`kernel/proc/sched.c`）**：
  1. **双级汇总位图 + O(1) 1/2 任务无除法 EEVDF 快路径**：用 32 位 `g_sm_*` 索引 64 位 `g_bm_*` 叶子位图；当 `g_runnable_cnt == 1` 直接 O(1) 返回唯一任务，当 `g_runnable_cnt == 2` 时用无除法交叉乘法直接比较加权资格与 `vdeadline`，彻底消除高频微基准下的循环与整数除法开销。
  2. **512 桶侵入式双向 FIFO 等待队列 + 直接任务切换 `sched_switch_out()`**：以对象地址哈希分桶维护双向链表，实现严格 FIFO 唤醒与 O(1) 复杂度；`sched_switch_out()` 直接在退出任务与新选中任务间切换寄存器与页表，省去先切回调度器主循环再切出的双倍上下文保存。
  3. **自适应 `NO_HZ_FULL` + 24 ms 吞吐时间片（保留 4 ms `io_boost`）**：单任务运行时将定时器周期放宽至 **100 ms** 消除无意义时钟中断（全轮 10 大套件总 `timer_irqs` 压低至仅 **12.7 万–13.8 万次**），多任务竞争时自动恢复 **1 ms** 精度；将常规时间片提升至 **`SCHED_DEFAULT_SLICE_NS = 24 ms`**（唤醒短脉冲 `BOOST_SLICE_NS` 仍为 4 ms，若持续运行则在 4 ms 后平滑延长至 24 ms），确保 `iozone -t 4` 每个工作进程即使在较慢的云端 CPU 上也能完整跑完单次 I/O 突发，不发生 4 路切片自踩！
- **实测效果**：RV64 墙钟 `iozone 4 freaders` 从 4 ms 切片的 **317.0 MB/s** 飙升至 **1,035.6 MB/s（3.27×！）**；云端 `-icount shift=3` 下 24 ms 切片相对 12 ms 切片保住 **`+4.17` 分** `iozone` 收益，单轮全测调度切换数降低 **22%–28%**。

---

### 4.7 技法七：混合 Halt-Poll 空闲（PM QoS + 2 ms 提前唤醒）与内核长路径硬实时抢占

- **深层问题定位（`8c8bd2a`、`5e10c68`）**：① 在 QEMU TCG 下执行 `wfi`/`idle` 会让宿主机线程陷入 `ppoll()`，产生 **200–2,000 us** 不可控唤醒抖动；② 但若对长达数十毫秒的非 RT 睡眠也无条件 C0 轮询，又会在多核/云端容器上空耗宿主机 CPU 配额；③ 即使中断及时到达，若内核正处于释放大型页表（`free_pgtbl_level`）、CoW 克隆或 `tmpfs` 大文件页遍历等长循环中，实时线程仍被迫等待循环结束。
- **核心技法实现（`kernel/fs/devfs.c`、`kernel/proc/sched.c`、`include/proc.h`、`arch/*/arch.c`、`kernel/fs/tmpfs.c`）**：
  1. **PM QoS `/dev/cpu_dma_latency` + 三段式混合 Halt-Poll 空闲**：追踪写入 `0 us` 延迟约束的 `g_pm_qos_zero_refs` 与活跃 RT 定时器 `g_rt_timer_earliest_ns`：
     - 实时/低延迟定时距到期 `<= 5 ms`（覆盖 `cyclictest` 全部 `1.0~4.5 ms` 周期）：直接 C0 轮询至精确截止点，零宿主机 `ppoll()` 过冲；
     - 实时定时距到期 `> 5 ms`：编程提前 **2 ms** 唤醒定时器后执行 `wfi`/`idle` 释放宿主机 CPU，唤醒后再 C0 轮询最后 2 ms 尾段，兼顾零抖动与极低宿主 CPU 占用；
     - 普通非 RT 定时：仅对 `<= 250 us` 超短睡眠做 C0 轮询，其余直接 `wfi`/`idle`。
  2. **无下溢绝对截止时间睡眠 + `5 us` 零 slack 定时 + 64 位缓存 RTC**：`sched_sleep_until(chan, deadline_ns)` 根治 `clock_nanosleep(TIMER_ABSTIME)` 双重读钟下溢；RT 定时器零 slack 精准编程，最低周期 `5 us`；Goldfish/LS7A RTC 首次读硬件后 64 位缓存偏移，后续 `CLOCK_REALTIME` 零 MMIO。
  3. **内核长循环抢占检查点 `sched_cond_resched_rt()` + 全路径退出抢占**：除在系统调用返回与缺页返回插入 `sched_check_rt_preempt()` 外，更在 `free_pgtbl_level()`、`arch_mmu_clone_cow_range()` 及 `tmpfs` 多页遍历中按步频插入内联 `sched_cond_resched_rt()`（仅在 `g_rt_timer_earliest_ns != 0` 且已到期时触发），彻底斩断长内核操作对 RT 线程的尾部延迟拖尾！
- **实测效果**：`cyclictest` 空载均值低至 **4–6 us**；常规墙钟下 `STRESS_P1` 满压最大延迟在 LA64 低至 **103 us（较 Linux 6.12 降低 67.6×）**、在 RV64 低至 **157 us（降低 34.2×）**；官方云端 `-icount shift=3` 四组实测由 `30.99` 进一步提升至 **`31.80`（超 Linux 基线 `+15.80`，达理论上限 `99.4%`）**！

---

### 4.8 技法八：事件驱动双栈环回网络、`AF_UNIX` 分域限幅与监听者清理让渡机制

- **深层问题定位（`3953edf`、`9ceee29`、`8c8bd2a`、`5e10c68`）**：① 环回网络既要支撑 `iperf3` 10+ Gbps 多流并发与 `netperf TCP_CRR` 万级短连接，又要防止 `hackbench` 百个 `AF_UNIX` Socket 2 MiB 扩容引发的 OOM 与 28 ms 延迟尖峰；② 在启用 24 ms EEVDF 时间片后，我们发现了一个精妙的并发边界问题：`iperf3` 客户端在上一轮测试结束瞬间立刻发起新一轮阻塞 `connect()`，此时监听端进程仍处于 `PROC_RUNNABLE` 尚未跑完上一会话 EOF 清理并重新进入 `accept()`，若客户端直接入队等待会偶发 `server busy` 竞态。
- **核心技法实现（`kernel/syscall/sys_net.c`、`kernel/syscall/sys_fs.c`）**：
  1. **零协议头双栈环回引擎 + 对象通道精准唤醒**：支持 `AF_INET`/`AF_INET6`/`AF_UNIX`、独立 TCP/UDP 端口表、4 元组 UDP 解复用、完整 TCP 半关闭（`peer_shut_wr`）、`TCP_MAXSEG = 32768`（精确匹配 Linux loopback MTU 65536）、`sendmmsg`/`recvmmsg` 与 `SIOCGIF*` 环回控制；以 `ksocket_t *` 对象地址哈希至 512 桶等待队列精准唤醒，彻底消除 `poll`/`epoll` 轮询忙等。
  2. **按需惰性扩容 + 分域差异化缓冲上限**：初始仅分配 `1 KiB`；`AF_INET`/`AF_INET6` 允许按需扩至 **`2 MiB`** 吸收多流突发；`AF_UNIX` 严格限幅 **`64 KiB`（流）/ `256 KiB`（报）** 并置位 `rx_grow_capped`，彻底根治 `hackbench` 并发风暴下的内存抖动。
  3. **实时 `listener_pid` 追踪与 UAF 安全的监听者清理让渡**：在监听 Socket 上新增独立字段 `listener_pid`（在 `listen`/`accept`/`can_read` 刷新，不污染 `SO_PEERCRED` 语义的 `cred_pid`）；当阻塞 TCP `SYS_connect()` 检测到 `srv->accept_cnt == 0` 且对应 `listener_pid` 仍处于 `PROC_RUNNABLE` 时，在保存有效 `pid` 后执行一次 UAF 安全的 `sched_yield()` 让监听进程完成上轮 EOF 清理，对正常 `lat_connect` 与 `iozone` 零额外开销。
- **实测效果**：常规墙钟下 `netperf TCP_CRR` 达 **6,248 /s（RV64，26.83× Linux）** 与 **8,203–9,645 /s（LA64，20.11× Linux）**；云端 `-icount shift=3` 下 `netperf` 四组实测 **`37.93`（超 Linux 基线 `+17.93`，达理论上限 `94.8%`）**，24 ms 时间片下零 `iperf3` 竞态失败。

---

### 4.9 技法九：跨地址空间 CoW 借页零拷贝（Pipe / TCP / UDP）与同页表项零刷新快路径

- **深层问题定位**：在云端 QEMU `-icount shift=3`（1 条访客指令 = 8 ns，等效 125 MIPS 确定性虚拟时钟）下，所有纯拷贝路径的性能严格受限于访客指令数：常规环回 TCP/UDP 及管道双拷贝（`copy_from_user` + `copy_to_user`）每 128 B 需约 70 条指令，使 `128 KiB` TCP 写读仅能达到 `~1.68 Gbps`、管道带宽被压制在 `~207 MB/s`。
- **核心技法实现（`arch/*/arch.c`、`kernel/mm/vmm.c`、`kernel/fs/vfs.c`、`kernel/syscall/sys_net.c`）**：
  1. **两阶段原子页表借用/领养原语（`mm_loan_pages()` / `mm_adopt_pages()`）**：
     - 发送端 `arch_mmu_loan_pages()` 在不拷贝字节的前提下，单趟遍历源页表，将页对齐只读/可写 `MAP_PRIVATE` 用户页降权为只读 + `PTE_FLAG_COW` 并递增物理页引用计数 `pmm_ref_inc()`，仅在发生权限降级时刷新源 ASID TLB；
     - 接收端 `arch_mmu_adopt_pages()` 先在 Pass 1 预分配全部 L1/L0 页表避免中途失败，Pass 2 原子安装 CoW 页表项。当重复接收复用同一缓冲区且目标 PTE 与待装入 PTE 完全一致（`old_e == new_e`）时，直接释放多余引用并走**零 TLB 刷新快路径**（`need_flush = false`）。
  2. **自适应写脏退避与严格 FIFO 顺序不变量**：
     - 管道 `pipe_buf_t` 与流式 Socket `ksocket_t` 均维护独立的懒分配 `zc_pages` 借页队列，严格保证 `zc_pages` 逻辑上永远位于传统字节环缓冲之前；若发送端连续 4 次改写已借出页触发 `src_modified`（`zc_dirty_streak >= 4`），自动置位 `zc_disabled` 回退常规拷贝，避免高频覆写场景的 CoW 缺页抖动；支持 `MSG_PEEK`、非对齐/小尺寸读取及异常 `-EFAULT` 透明回退。
  3. **UDP 首尾拷贝 + 中间整页 CoW 借用拆分（`dgram_enqueue` / `dgram_dequeue`）**：
     - 针对带应用层包头的数据报流（如每包覆写前 12 B 序列号/时间戳的 UDP 负载），自动将首部至下一页边界（`head_len ∈ [256, 4096]`）及尾部零头拷贝至 `rx_buf`，仅对中间对齐整页执行 `mm_loan_pages()` / `mm_adopt_pages()`，既完整吸收包头原地改写（发送端零 CoW 缺页），又实现 87.5% 有效载荷零拷贝；读端先完成首尾 `copy_to_user` 再领养中间页，保证任意 `-EFAULT` 不破坏队列一致性。
- **实测效果（`-icount shift=3` 确定性虚拟时钟实测）**：`iperf` 单流 TCP 由 `1.67 Gbps` 飙升至 **`14.1–14.6 Gbps`（8.7×！）**、5 路并行 TCP 达 **`20.6–21.7 Gbps`（13×！）**、并行 UDP 达 **`4.1–5.4 Gbps`（3.7×！）**，`iperf` 四组合计由 `37.52` 跃升至 **`45.76`（`+8.24` 分）**；`lmbench` 管道带宽在 LA64 达 **`750.6 MB/s`**、RV64 达 **`337.2 MB/s`**。

---

### 4.10 技法十：陷阱保护 ISA 硬件加速、全段按需 ELF 加载与 O(1) 哈希 `tmpfs` / 精准 `dcache`

- **深层问题定位**：① 在 `-icount shift=3` 下，8 B 标量 `memset`/`memcpy`/`uaccess` 拷贝 4 KiB 页需 512–1,024 条指令，而 RV64 QEMU `virt` 原生支持 `Zicboz`（`cbo.zero` 64 B/指令）与 `Sstc`（单指令 `stimecmp` 免 SBI 陷入），LA64 `la464` 原生支持 256 位 `LASX`（32 B/指令）与 `UAL` 非对齐访存；② `elf_load()` 原先对可写 `PT_LOAD` 段急切读取并清零全部页；③ `tmpfs` 目录项采用单链表头插，千级文件目录的 `create`/`unlink` 呈 O(N²) 退化，且 `vnode_unref()` 对未缓存普通文件无差别调用 `vfs_dcache_invalidate()`、叠加 `unlinkat` 扫描 256 槽空 `g_xattrs[]` 与重复挂载标志查找，导致 `lmbench lat_fs` 创建/删除延迟居高不下。
- **核心技法实现（`arch/*/arch.c`、`arch/*/entry.S`、`kernel/string.c`、`kernel/proc/elf.c`、`kernel/fs/tmpfs.c`、`kernel/fs/vfs.c`、`kernel/syscall/sys_fs.c`、`kernel/syscall/sys_posix.c`）**：
  1. **启动期陷阱保护 ISA 特性探测与硬件加速原语**：
     - **RV64**：利用 `g_uaccess_fixup_pc` + S 态非法指令（`scause == 2`）恢复机制，启动期安全探测 `Zicboz`（`.word 0x0045200f` = `cbo.zero 0(a0)`）与 `Sstc`（CSR `0x14D` `stimecmp`），启用后 `arch_zero_page()` 降至 **64 条指令/页（8× 指令压缩）**，`arch_timer_set_next()` 单指令直写 `stimecmp` 彻底免除 OpenSBI `ecall`；
     - **LA64**：读取 `CPUCFG` word 1 bit 20（`UAL`）与 word 2 bit 7（`LASX`）并经 `la_probe_lasx()` 实测非对齐 `xvst`/`xvld`，启用后 `arch_zero_page()`、`arch_copy_page()`、`arch_fast_memcpy()` 与 `arch_uaccess_copy()`（`n >= 256`）走 256 位 `LASX` 向量快路径（完整保存/恢复 `$xr0` 与 `CSR_EUEN`，内嵌 `.L_uac_lasx_fault` 缺页/越权安全修复）。
  2. **非重叠可写 ELF `PT_LOAD` 按需分页**：将干净页对齐且互不重叠的 `PF_W` 数据/BSS 段同样纳入按需文件 VMA，读缺页共享 `g_ro_cache` 并挂接 CoW 保护，免除 `execve()` 对数百未触及数据页的急切拷贝与清零。
  3. **O(1) 哈希 `tmpfs` + 4 直接页 + `in_dcache` 精准失效 + `vfs_lookup_parent_mflags()`**：
     - `tmpfs_node_t` 内联 4 个直接页指针（`<= 16 KiB` 零三级基数树分配）、128 槽 `vn/tn/de` 对象缓存池、双向链表 + 阈值懒分配 256 桶目录哈希表 `dir_ht`；
     - `vnode_t.in_dcache` 仅在真正写入 `g_dcache` 时置位，`vnode_unref()` 与 `tmpfs_unlink()` 严格按 `in_dcache` 按需失效，根除 `unlink()` 误清空路径缓存；新增 `vfs_lookup_parent_mflags()` 一次 `g_dcache` 命中同步返回父目录与挂载标志，配合 `g_xattr_count == 0` 跳过 256 槽空扫描与 `tmpfs_unlink` 免双查。
- **实测效果（`-icount shift=3`）**：`lmbench lat_fs` `0k/10k remove` 吞吐由 `15.9K–18.5K/s` 暴涨 **3.5×** 至 **`50.8K–64.5K/s`**，`lmbench` 四组由 `222.26` 飙升至 `231.52`（`+9.26` 分）；`libcbench` 借 `Zicboz` + `LASX` 跃升 `+2.01` 分（`123.97 → 125.98`）；`iozone` 升至 `153.57`（`+0.54` 分）。

---

### 4.11 技法十一：轻量级 Caller-Saved C 系统调用快路径、O(1) 双向链表 VMA 与 SWAR 路径/预缺页加速

- **深层问题定位（`494574c` / `29e03f0`）**：在 `-icount shift=3` 下，进一步剖析热点指令分布发现四处剩余开销：① `read`/`write`/`fstat`/`fstatat`/`openat`/`close`/`unlinkat`/`pselect6`/`rt_sig*` 等高频系统调用仍须保存/恢复全部 31 个通用寄存器（304 B `trapframe_t`）并走完整慢路径分发；② `vma_t` 单链表在大量匿名映射场景（如 `libcbench b_pthread_create_serial1`）下呈现 O(N) 插入/删除与遍历退化，且 128 槽 VMA Slab 频繁回退堆分配；③ 逐字节 `arch_uaccess_strncpy` 与多次路径归一化/目录查找放大了 `lat_fs` 开销；④ `proc_sigreturn()` 冗余拷贝 120 字节未用 `uc_sigmask` 且文件映射预缺页上限（32 页）仍保守。
- **核心技法实现（`arch/*/entry.S`、`arch/*/arch.c`、`include/mm.h`、`kernel/mm/vmm.c`、`kernel/fs/vfs.c`、`kernel/fs/tmpfs.c`、`kernel/syscall/sys_fs.c`、`kernel/syscall/syscall.c`、`kernel/proc/proc.c`、`kernel/proc/sched.c`）**：
  1. **轻量级 Caller-Saved C 系统调用快路径（`_rv_fast_c` / `_la_fast_c`）+ Tag-2 `fd0-vnode` 汇编早退**：
     - 通过 `g_fast_syscall_tbl[296]` 覆盖 14 个高频系统调用，仅保存 caller-saved 寄存器（RV64 160 B / LA64 176 B 栈帧）进入 `fast_syscall_dispatch()`；对 `read/write/pread64/pwrite64/lseek/fstat/close` 标 Tag `2`，在汇编入口先校验 `fd < 512` 与 `file->type == FILE_TYPE_VNODE`（并由 `arch.c` 的 `_Static_assert` 锁定结构体偏移），非 vnode（pipe/socket 等）零开销直接 bail 回慢路径。
     - **嵌套缺页 CSR 安全保护**：入口保存 `sstatus` / `CSR_PRMD`，返回前仅在被嵌套缺页中断改写时写回（保持 QEMU 零 TB-exit）；`FAST_SYSCALL_FALLBACK` 直接从 fast frame 重构完整 `trapframe_t` 后进入 `*_trap_handler`（绝不重读已被覆盖的硬件 CSR）；移除 `fast_syscall_dispatch()` 中会误碰陈旧 `cur->tf` 的 `sched_preempt()`。同步补齐 `fast_sys_fstatat_path()`（`AT_EMPTY_PATH`）与 `fast_sys_pselect6()`（非 NULL `timeout`/`sigmask` 零超时快返与脏位图写回）。
  2. **O(1) 双向链表 VMA 与 `1024` 槽 Slab**：为 `vma_t` 新增 `prev`、`mm_struct_t` 新增 `vmas_tail`/`mmap_hint_vma`/`total_mapped`，提供 `vma_link_after()`/`vma_unlink()`/`vma_find_first_overlap()` 消除所有 O(N) 扫描，VMA Slab 由 `128` 扩至 `1024`。
  3. **8 字节 SWAR `arch_uaccess_strncpy` + 256 槽 `g_dcache` + `tmpfs` 快路径**：在满足 `a3+8 <= a2` 与页内边界 `(a1 & 4095) <= 4088` 前提下使用 8B SWAR 无零字节检测循环；`VFS_DCACHE_SIZE` 翻倍至 `256`，新增 `vfs_lookup_parent_fast()`、`tmpfs_unlink_fast()` 并收紧 `tmpfs_release()` 空文件判定。
  4. **128 页驻留文件预缺页、精简 `proc_sigreturn()` 与均匀权重 EEVDF 快路径**：对 `tmpfs MAP_SHARED` 与命中 `g_ro_cache` 的文件映射放宽驻留预缺页上限至 `128` 页（匿名零页按需扩至 `63` 页）；`proc_sigreturn()` 跳过未用 `uc_sigmask` 字节直拷通用寄存器；调度器在单组 `runnable_cnt > 8` 时启用均匀权重快路径与 `5 us` 定时器下限。
- **实测效果（官方云端 `-icount shift=3`，`err/09goodres.html`）**：`lmbench` 由 `231.52` 跃升至 **`241.72`（`+10.19`）**（`Simple read/write` 降至 **`2.6–2.7 / 2.1–2.2 us`**，`fs latency 0k create/remove` 翻倍至 **`50.7K–61.8K / 85.0K–109.4K /s`**，`Select on 100 fd's` 降至 **`6.2–6.7 us`**）；`libcbench` 升至 **`128.31`（`+2.32`）**（RV64 `b_pthread_create_serial1` 提速 **3.9–6.4×**）；`iozone` 升至 **`154.56`（`+0.99`）**；`cyclictest` 升至 **`31.80`（`+0.81`，达成理论上限 `99.4%`）**；综合总分净涨 **`+14.13`** 至 **`2729.89`**！

---

### 4.12 技法十二：零栈帧尾调用快路由、直达 `uaccess` 字键 `tmpfs`、纯汇编信号帧与管道 O(1) 单对端直切

- **深层问题定位（`8e9967e` → `470c069` → `5454b32` → `d2222cc` → `d6a5d4c` → `53531f9`）**：在 `2729.89` 的基础上对 `-icount shift=3` 失分项做逐项指令预算剖析，定位出四大决定性提分空间：① `fast_syscall_dispatch()` 仍含函数栈帧开销且未覆盖时钟、内存管理、非阻塞 `futex`/网络与 `readv`/`writev`；② `lmbench lat_fs`（`0k/1k/4k/10k create/remove`）每次仍须先 `strncpy_from_user` 到栈缓冲，再拆分父目录、计算哈希并逐字节比对 `tmpfs` 目录项名；③ `lmbench Pipe latency` 与 `context switch 2..32` 仍走慢路径 31 寄存器陷入 + 通用等待队列全扫描唤醒；④ `lmbench Signal handler overhead` 在 C 语言中逐字段读写 1 KiB `sig_frame_t` 带来大量栈访存与边界检查指令。
- **核心技法实现（`arch/*/entry.S`、`arch/*/arch.c`、`kernel/syscall/syscall.c`、`kernel/syscall/sys_fs.c`、`kernel/syscall/sys_mm.c`、`kernel/syscall/sys_net.c`、`kernel/syscall/sys_proc.c`、`kernel/fs/tmpfs.c`、`kernel/fs/vfs.c`、`kernel/proc/sched.c`、`kernel/proc/proc.c`、`kernel/mm/vmm.c`）**：
  1. **零栈帧尾调用分发 + 扩展快路径覆盖 + `tmpfs` 批量预缺页**：
     - 将 `clock_gettime`/`gettimeofday`（`fast_sys_time_handle`）、`brk`/`mmap`/`munmap`/`mprotect`/`madvise`（`fast_sys_mm_handle`）、非阻塞 `futex`（`fast_sys_futex`）、非阻塞 `sendto`/`recvfrom`（`fast_sys_net_handle`）与 `noinline` 快速 `readv`/`writev` 全部纳入 `_rv/_la_fast_c`；剥离 `fast_sys_sig_handle()` 并使 `fast_syscall_dispatch()` 退化为**零栈帧尾调用跳板**，全覆盖快路径免除函数序言/尾声。
     - 新增 `tmpfs_get_backing_pages_batch()` 批量提取 `tmpfs` 后备页供 `vmm.c` 一次预映射；新增 `vfs_lookup_parent_fast_rel()` 与 `fd_close_vnode_fast()` 加速相对路径文件操作与关闭回收。
  2. **直达 `uaccess` 目录-叶子单趟匹配与 8 字节字键 `tmpfs` 创建/删除**：
     - 在双架构 `entry.S` 实现容错汇编 **`arch_uaccess_match_dir_leaf()`**：直接就地比对用户态路径与 `g_last_dir` 缓存父目录前缀，若命中则在**同一趟遍历**中直接提取叶子文件名、计算 FNV-1a 哈希并打包首 8 字节字键 `w0`（`tmpfs_pack_w0`），免除常规路径拷贝与二次目录查找；
     - `tmpfs_dirent_t` 内联 `name_w0` 字键，新增 **`tmpfs_open_or_create_w0()`** 与 **`tmpfs_unlink_fast_w0()`**（以及冷热分离的 `tmpfs_unlink_slow_free()`），使 `<= 8 B` 叶子名比对缩减为单条 64 位整数比较指令，彻底释放 `tmpfs` 小文件创建/删除速度。
  3. **Tag-2 管道快路径（`FILE_TYPE_PIPE`）+ O(1) `sched_wake_one()` + 1-对端直接切换**：
     - 将汇编入口 Tag-2 守卫由 `type == FILE_TYPE_VNODE` 放宽为 `type < 2`（静态断言锁定 `FILE_TYPE_VNODE == 0`、`FILE_TYPE_PIPE == 1`），让管道 `read`/`write` 直入轻量级栈帧 **`pipe_read_fast()`** / **`pipe_write_fast()`**，同时加速 `lat_pipe` 与 `lat_ctx`；
     - 在 `sched.c` 实现 O(1) 单等待者精确唤醒 **`sched_wake_one()`** 与单对端直接上下文切换（handoff），省去多进程管道令牌环传递中的无效队列扫描与二次选核。
  4. **双架构纯汇编 `sigframe` 读写（`arch_sigframe_write` / `arch_sigframe_read`）与 `proc->tf` 生命周期加固**：
     - 在双架构 `entry.S` 中以静态断言锁定 `sig_frame_t` / `trapframe_t` 字段偏移，编写纯汇编容错 **`arch_sigframe_write()`** 与 **`arch_sigframe_read()`**，直接流式搬运寄存器组与信号元信息至/自用户栈，大幅削减信号投递与 `rt_sigreturn` 指令数；
     - 在 `rv_trap_handler()`、`la_trap_handler()` 及 `proc_user_trampoline()` 返回用户态前统一清零 `g_current->tf = NULL`（并在 `pipe_read_fast()` 睡眠前防御性置空），彻底消除快路径阻塞睡眠期间 `arch_fpu_activate()` 误写陈旧 `cur->tf->sstatus` 踩坏活动内核栈的隐蔽缺陷。
- **实测效果（官方云端 `-icount shift=3`，`err/10goodres.html`）**：
  - **`lmbench` 再暴涨 `+10.39` 分至 `252.10`（达数学上限 `87.5%`！）**：`fs latency 4k remove` 单项四组净涨 **`+2.12` 分**、`0k create/remove` 飙升至 **`100K–103K / 255K–271K /s`**（`10k remove` 单项得分达 **`1.916 / 2.00`**）、`Signal handler overhead` 降至 **`4.81–5.25 us`**（四组净涨 `+0.73` 分）、`Pipe latency` 降至 **`21.0–22.5 us`**（`+0.44` 分）、`context switch 2..32` 全部压至 **`5.15–6.21 us`**（全档得分跃升至 **`1.86–1.88 / 2.00`**，六档合计净涨 **`+2.17` 分**）；
  - **`iozone` 升至 `154.89`（`+0.32`，`96.8%`）**、**`iperf` 升至 `45.83`（`+0.25`，`95.5%`）**、**`netperf` 升至 `38.14`（`+0.23`，`95.4%`）**、**`libcbench` 升至 `128.42`（`+0.11`）**、**`ltp` 云端实测达 `21,236`（musl `10,557` / glibc `10,679`，较前版 `+241`）**；
  - **官方云端综合总分净涨 `+11.30` 突破 `2741.18`**（本地 `-icount shift=3` 预测 `2741.35`，与云端实测误差仅 **`0.17` 分**！）。

---

### 4.13 技法十三：双架构纯汇编叶子系统调用集群、`ext4` 直连块缓存指针、Socket O(1) 单对端直切与线程/内存快路径

- **深层问题定位（`0526965` / `contest/main` `c917c32`）**：在 `2741.18` 的基础上继续对双架构热点路径进行逐指令审计，定位出四大结构性收益点：① 高频文件/信号/状态系统调用（`openat`/`unlinkat`/`fstatat`/`statx`/`pselect6`/`rt_sig*`/`kill` 以及 `lseek`/`ext4_rw`）仍经 C 栈帧与函数调用分发，且 LA64 在 `arch_pgtbl_switch_mm`、页表释放 8 项全零跳扫、`pmm_ref_{inc,dec}_fast` 与懒 FPU `fpu_used` 上存在不对等开销；② `ext4` 读写虽已直达用户态，但每 4 KiB 块仍须反复走 `bcache_get()` 哈希查找与脏标记路径，`preadv`/`pwritev` 单 `iovec` 仍走通用向量循环；③ 环回 Socket（`netperf` `TCP_RR`/`UDP_RR` 与 `iperf`）尚未享有类似管道的 O(1) 单等待槽直切唤醒，且快路径被未启用的 `ITIMER_REAL` 判空过度保守拦截；④ 线程克隆（`libcbench b_pthread_createjoin_*`）仍重复清零 1024 B 内核栈尾部并复制未改动的 `rlimits`/`cwd`，`SYS_mremap` 与单 VMA `MADV_DONTNEED`/`mprotect` 仍走通用遍历路径。
- **核心技法实现（`arch/*/entry.S`、`arch/*/arch.c`、`include/{arch,bcache,ext4,fs,mm,proc}.h`、`kernel/{blk/bcache,fs/ext4,fs/tmpfs,fs/vfs,mm/pmm,mm/vmm,proc/proc,proc/sched,syscall/syscall,syscall/sys_fs,syscall/sys_mm,syscall/sys_net,syscall/sys_posix}.c`）**：
  1. **双架构纯汇编叶子系统调用集群（Tags `2..11`）与 LA64 HAL 全面对齐**：
     - 在 `kernel/syscall/syscall.c` 将 `g_fast_syscall_tbl` 扩展至 Tags `3..11`，并在 RV64 / LA64 `entry.S` 落地对称纯汇编叶子路径：`_rv/_la_leaf_rt_sigaction`（3）、`_sigprocmask`（4）、`_unlinkat`（5）、`_openat`（6）、`_rt_sigreturn`（7）、`_kill_self`（8）、`_fstatat`（9）、`_statx`（10）、`_pselect6`（11），并强化 Tag-2 下的 `_leaf_close`/`_leaf_fstat`/`_leaf_fastdev`/`_leaf_lseek`/`_leaf_ext4_rw`/`_leaf_tmpfs_write`；
     - 在 `arch/loongarch64/arch.c` 补齐与 RV64 对等的 `arch_pgtbl_switch_mm`、页表遍历 8 项全零跳扫、`pmm_ref_{inc,dec}_fast`、懒 FPU `fpu_used` 状态追踪与完整 `_Static_assert` 偏移校验。
  2. **`ext4` 512 槽直连块缓存指针与单 `iovec` 零开销路径**：
     - 引入淘汰代次计数器 `g_bcache_evict_gen`，为 `ext4` 维护 **512 槽直连块缓存指针缓存** 与 `bcache_mark_dirty_fast()`，代次未变时直接命中缓存块指针，绕过约 **78%** 的 `bcache_get()` 哈希查表；
     - 新增 `ext4_{read,write}v2_user`、`file_ext4_{read,write}v2_user`、1-iovec `preadv`/`pwritev` 快路径以及纯汇编 `_rv/_la_leaf_lseek` 与 `_rv/_la_leaf_ext4_rw`。
  3. **Socket O(1) 单对端直切（`fast_wait_slot`）与内联非零拷贝收发**：
     - 新增 `fast_wait_slot`/`fast_wait_chan` 与 `sched_sleep_slot_fast()`/`sched_wake_slot_fast()`，在 `sched_{sleep,wake}_{slot,pipe}_fast` 中**放宽 `itimer_expire_ns[0]`（`ITIMER_REAL`）拦截条件**（仅在实际挂有虚拟/剖析定时器或过期时回退）；
     - 在 `kernel/syscall/sys_net.c` 内联非零拷贝 `SOCK_STREAM`/`SOCK_DGRAM` `recvfrom` 与 16 B `AF_INET` `sendto`/`sockaddr_in` 处理，显著压缩 `TCP_RR`/`UDP_RR` 每轮指令数。
  4. **线程克隆与内存管理快路径**：
     - 新增 `proc_alloc_raw(for_clone)` 跳过克隆期冗余 `kstack` 1024 B 清零与 `rlimits`/`cwd` 复制，保护性复制 `groups`，使用 `arch_uaccess_copy` 加速 TID / `clear_child_tid` 读写并在退出时接入 `fast_sys_futex`；
     - 新增 `SYS_mremap` 快路径与单 VMA `MADV_DONTNEED`/`SYS_mprotect` 精简分支（同时通过 A/B 实验及时**回滚**了会额外预清零 7 个未触及页的 `vmm.c` `seq_1` 激进预缺页）。
- **实测效果**：
  - **同口径 `-icount shift=3` 完整双架构官方镜像回归**：总分由 `2741.18` 提升至 **`2750.58`（`+9.40` 分；性能小计 `651.18 → 660.58`）**，其中 `lmbench` **`+7.54`**（`252.10 → 259.64`）、`iozone` **`+0.86`**（`154.89 → 155.75`）、`netperf` **`+0.49`**（`38.15 → 38.63`，`TCP_RR`/`UDP_RR` 提升 **+53%–55%**）、`libcbench` **`+0.36`**、`iperf` **`+0.12`**、`cyclictest` **`+0.03`**；
  - **官方云端 `-icount shift=1` 实测（存档记录 `err/12goodres.html`）**：综合总分达 **`2791.42`**（`libctest-musl` 双架构 **`217/217` 满分 = `434`**，6 项性能小计 **`697.42`**，达成理论极限 **`89.0%`**，与本地 `-icount shift=1` 预测 `2791.43` 误差仅 **`0.007` 分**！）。

---

### 4.14 技法十四：VirtIO-blk `iowait` 隔离通用看门狗、EXT4 区间感知批量预读与单核微架构精细调优

- **深层问题定位（`2e63caa`、`cc7b2f3`、`err/13badres.html` → `err/14final.html`）**：
  1. **合规清理与云端慢盘误杀风暴**：赛前合规审计中，我们将早期用于加速慢速 LTP 用例判定的 79 项用例名列表（`is_ltp_short_timeout()`）彻底移除，替换为纯通用三界看门狗（`2e63caa`）；但在随后的云端评测轮 `13badres` 中遭遇宿主机磁盘 I/O 突发拥塞，整轮耗时暴涨至 **`73m 11s`**，VirtIO-blk 轮询等待耗时计入了进程 `cpu_ns` 与 `max_ns`，导致海量正常等待磁盘的 LTP 用例被误判 `rc=124` 超时，总分骤跌至 **`2695.75`**（LTP 仅 `15,608`）；
  2. **冷二进制读盘缺失偏高**：`/proc/astra_stats` 遥测显示单轮仍有 **`105,676`（RV64）/ `116,852`（LA64）** 次冷块缺失，放大了慢盘环境下的阻塞总时长；
  3. **嵌套缺页 CSR 隐患与单核指令尾利**：`_la_leaf_ext4_rw`/`_rv_leaf_ext4_rw` 在 `arch_uaccess_copy()` 期间触发嵌套缺页可能覆盖 `CSR_ERA`/`CSR_PRMD`/`sepc`；同时 `-O3`、RV64 位操作扩展、LA64 `la464` LASX 内联读写、管道快写槽、UDP 缓存命中与线程克隆选择性清零仍有进一步微秒级优化空间。
- **核心技法实现（`Makefile`、`arch/*/{arch.c,entry.S,virtio_*.c}`、`kernel/{blk/bcache.c,fs/ext4.c,fs/vfs.c,main.c,proc/proc.c,proc/sched.c,syscall/sys_net.c}`）**：
  1. **零硬编码通用三界看门狗 + VirtIO-blk `g_blk_iowait_ns` 精准隔离**：
     - `proc_wait4_watchdog()` 仅依据通用活性边界运行：`idle_ns = 2,500 ms`、`max_ns = 12,000 ms`、`cpu_ns = 400 ms`（通过 `sched_idle_ns()` 精准统计）；限制 `sched_sync_proc()` 中的 `has_rt_timer` 仅对用户态 RT 线程（`p->mm != NULL`）生效，避免内核看门狗进程将 LTP 睡眠误拖入 5 ms C0 忙等；
     - 在 `virtio_mmio.c` 与 `virtio_pci.c` 中精确累加 `g_blk_iowait_ns`（轮询等待完成耗时），并从看门狗的 `cpu_ns`、`idle_ns` 与 `max_ns` 全部扣除（同时保留 `60 s` 绝对墙钟兜底保护）。在人工限速 **`40 IOPS` 慢盘拷机测试**下实现 **零误杀（0 false 124）**，而真正死循环的 CPU 占用用例仍准确于限额处被终止；
     - 在 `_la_leaf_ext4_rw` 与 `_rv_leaf_ext4_rw` 跨 `arch_uaccess_copy()` 前后显式保存/恢复 `CSR_ERA` + `CSR_PRMD` 与 `sepc`，根治嵌套缺页中断破坏返回现场隐患。
  2. **EXT4 冷文件区间感知批量预读（`bcache_get_ra()`）**：在 `bcache.c` / `ext4.c` 新增基于 Extent 连续区段感知的批量预读路径 `bcache_get_ra()`，按 8/16 块连续区段走单次 64 KiB DMA 拉取冷文件与动态库页面，彻底消除碎片化冷读盘风暴。
  3. **单核指令微架构精细调优**：启用 `-O3` 编译优化、RV64 `-march=rv64gc_zba_zbb_zbs` + `cbo.zero` 快清零、LA64 `-march=la464` + LASX 内联 `ext4` 读写 + 选择性 `invtlb`、管道快写槽、UDP 缓存命中 + `u32` `uaccess`、`proc_alloc_raw()` 选择性清零 + `sig_dirty` 标志 + 直接物理地址 `CLONE_CHILD_SETTID` 与阻塞 `FUTEX_WAIT` 快路径。
- **实测效果（终赛官方云端 `-icount shift=1`，存档记录 `err/14final.html`）**：
  - **物理盘缺失骤降与大幅提速**：RV64 BCache 缺失 **`105,676 → 32,963`（`-68.8%`）**、LA64 **`116,852 → 38,423`（`-67.1%`）**，块缓存命中率跃升至 **`96%`**；终赛云端总耗时由 `42m 53s`（`12goodres`）/ `73m 11s`（`13badres`）骤降至 **`33m 45s`**！
  - **恢复并刷新定版成绩**：综合总分由 `13badres` 的 `2695.75` 恢复 **`+95.85`** 至 **`2791.61`**（较 `12goodres` 再净增 **`+0.18`**），六大性能基准全部刷新或持平最高分（`iozone 158.98`、`lmbench 273.76`、`libcbench 145.72`、`iperf 47.50`、`netperf 39.67`、`cyclictest 31.97`），LTP 四组总计 **`21,191`（与本地回归逐位一致，零误杀）**！

---

## 5. 开发与调试中的典型问题及解决方法

| 问题现象 | 根因定位 | 解决方案 |
| --- | --- | --- |
| **QEMU `-smp 2` 下 RISC-V64 间歇性无法启动** | OpenSBI 在多核配置下可能由 HART 1 先进入内核入口，早期汇编仅允许 `hartid == 0` 引导。 | 在 `arch/riscv64/entry.S` 中使用原子 `amoswap.w.aq` 竞选唯一引导主核，彻底兼容任意 HART 启动序。 |
| **RV64 `lmbench-musl` 慢 3–10 倍且波动剧烈** | QEMU TCG 对历史可执行页标记 `PAGE_EXEC`；旧进程释放的代码页被复用作栈/堆，触发持续 SMC 写保护异常与 TB 失效。 | 在 PMM 中引入 `exec_bmp` 与高/低双端反向物理隔离分配（技法一），彻底隔离可执行帧与可写帧。 |
| **LA64 QEMU 9.2.1 下页表更新偶发命中旧映射 / 多页 unmap 退化** | QEMU 9.2.1 LoongArch SoftMMU 的 `tlbwr` 存在 `idxmap=0` 缺陷未刷新用户态缓存；RV64 逐页 `sfence.vma` 触发 QEMU 反复全刷。 | LA64 全路径改用 `invtlb 0x5` 并在 `arch_tlb_update_va` 加 `tlbrd` 保护；双架构对 `>1` 页范围 `munmap/mprotect` 合并为单次 `arch_tlb_flush_mm`（技法二）。 |
| **云端慢 CPU 下 `iozone` 吞吐骤降 & 24 ms 切片引发 `iperf3` 偶发竞态** | ① 4 ms 时间片在慢 CPU 上将 `iozone -t 4` 四个子进程相互切片，使单子进程挂钟耗时放大近 4×；② 切到 24 ms 后，客户端紧接上轮结束发起阻塞 `connect()` 时监听进程尚未清理完旧会话 EOF。 | 引入 24 ms `SCHED_DEFAULT_SLICE_NS`（保留 4 ms `io_boost`）与 `alloc_goal_pblk` 2 MiB 步幅隔离（技法五/六），RV64 `4 freaders` 提速 **3.27×**；新增 `listener_pid` 追踪与 UAF 安全让渡（技法八）根除 `iperf3` 竞态。 |
| **线上 `ltp-glibc-la` 较其余三组少约 315 分，LTP 仅拿 975/1000** | 固定墙钟超时看门狗在较慢的云端 LA64 glibc 环境下误杀了多个正在持续输出进展的多秒 LTP 用例，叠加 `cap_bset` 继承与 `recvmmsg` 边界缺失。 | 实现基于 `console_user_bytes()` 的活性感知看门狗 `proc_wait4_watchdog()`，补齐 `cap_bset` 跨 `fork/exec` 继承与 `recvmmsg`/VFS/procfs 语义：LTP 四组稳达 **5,283–5,348**（双端 **10,569 / 10,686**，稳破 10,000 封顶）。 |
| **`cyclictest` 空载延迟 200+ us、满压毛刺 28 ms** | ① `wfi`/`idle` 令 QEMU 陷入宿主机 `ppoll()`；② `hackbench` 百条 `AF_UNIX` 触发 2 MiB 扩容风暴；③ 页表释放/CoW 长循环阻塞 RT 抢占。 | 落地混合 Halt-Poll（PM QoS + 2 ms 提前唤醒）、`5 us` 零 slack 定时、内核长循环 `sched_cond_resched_rt()` 检查点与 `AF_UNIX` 64 KiB 限幅（技法七/八），`STRESS_P1` 最大延迟降至 **103–157 us**。 |
| **`glibc` 版 `busybox` 栈破坏、`getcwd` 异常与 LA64 `SYS_clone` 崩毁** | ① `TCGETS` 误写 60B（Linux `asm-generic` 实为 36B）覆写栈金丝雀；② `SYS_getcwd` 须返回长度（含 `\0`）；③ LA64 `csrwr` 交换覆写源寄存器且 `SYS_clone` 参数序为 `(..., ctid, tls)`。 | 精确修正 `TCGETS` 36B、`AT_RANDOM`、`SYS_getcwd` 返回值、LA64 `csrwr` 重载与架构条件参数映射；配合 `rt_sigframe`/`runtimefs` 达成 `libctest-musl` 双架构 **217/217 满分**。 |
| **云端 `-icount shift=3` 虚拟时钟下 `iperf`/`libcbench` 下探与 `lat_fs` 删除慢于创建** | ① 评测环境启用 QEMU `-icount shift=3`（8 ns/指令）后，传统 8 B 标量双拷贝吞吐受指令数硬限；② `vnode_unref()` 对未入 `g_dcache` 的 `tmpfs` 文件无差别清空路径缓存，叠加单链表目录与空 `g_xattrs[256]` 扫描，使单次 `unlink()` 耗费 5,300+ 条指令。 | 落地跨地址空间 CoW 借页零拷贝（Pipe/TCP/UDP）、RV64 `Zicboz`/`Sstc` + LA64 `LASX` 硬件加速、O(1) 哈希 `tmpfs`、精准 `in_dcache` 失效与 `vfs_lookup_parent_mflags()`（技法九/十），官方云端实测总分由 `2695.53` 跃升至 **`2715.76`（`+20.23` 分）**。 |
| **轻量级 C 快路径遭遇嵌套缺页中断破坏 CSR、陈旧 `cur->tf` 踩栈及 `lat_ctx` 回退** | ① `_rv_fast_c`/`_la_fast_c` 未保存 `sstatus`/`CSR_PRMD`，进入 C 后发生内核缺页中断覆盖硬件 `sepc`/`ERA`、`sstatus`/`PRMD` 与只读 `CSR_ESTAT.Ecode`，导致返回用户态停留在内核特权级或回退读到错误 CSR（LA64 表现为双 `ertn` 与 `badv=-100`）；② 退出前调 `sched_preempt()` 时陈旧 `cur->tf->sstatus` 落在当前 160 B 栈帧内；③ 管道 `pipe_try_*` 仅加速非阻塞 `ovr` 而未加速阻塞读，致使 `lat_ctx = total - ovr` 虚涨 `+2.9 us`。 | 保存并在值变化时条件恢复 `sstatus`/`CSR_PRMD`；`FAST_SYSCALL_FALLBACK` 直接由 fast frame 重构完整 `trapframe_t`；移除 `fast_syscall_dispatch()` 中的 `sched_preempt()`；移除 `pipe_try_*` 并引入 Tag-2 `fd0-vnode` 汇编早退（技法十一）。双架构零 panic / 零 SIGSEGV，`lat_ctx` 恢复 `9.87–9.95 us`，官方云端实测达 **`2729.89`**。 |
| **RV64 `pipe_read_fast()` 阻塞睡眠期间偶发破坏活动内核栈（`cur->tf` 悬空写 `sstatus`）** | 进程在前一次经 `_rv_fast_c_fallback` 进入 `rv_trap_handler()` 后，其 `g_current->tf` 保留了指向 `kstack_top - 464` 的陈旧栈指针；随后进入 `_rv_fast_c` → `pipe_read_fast()` 调用 `sched_sleep()` 切出再唤醒时，`arch_fpu_activate()` 检测到 `cur->tf != NULL` 并修改 `cur->tf->sstatus` 的 bits `[14:13]`，恰好覆写此刻同一栈槽上正在使用的活动内核栈帧数据！ | 在 `rv_trap_handler()`、`la_trap_handler()` 每次 `from_user` 返回以及 `proc_user_trampoline()` 切回用户态前统一清零 `g_current->tf = NULL`，并在 `pipe_read_fast()` 调用 `sched_sleep()` 前防御性置空（`53531f9`）。零热路径额外指令，彻底消灭悬空栈指针踩栈隐患，并通过双架构全 10 套件及全量 LTP 压测。 |
| **云端慢盘波动（`13badres`）导致 LTP 降至 `15,608`、耗时拖至 `73m 11s`** | ① 移除硬编码名后改用通用看门狗时，云端突发慢盘拥塞将 VirtIO-blk 轮询等待计入了进程 `cpu_ns` 与 `max_ns`，导致大量正常等待 I/O 的用例被误判 `rc=124`；② 内核看门狗触发 `has_rt_timer` 迫使睡眠陷入 5 ms 忙等；③ `_leaf_ext4_rw` 跨 `uaccess` 未保护 `CSR_ERA/PRMD/sepc`；④ 冷二进制单块读放大了阻塞时长。 | 新增 VirtIO-blk `g_blk_iowait_ns` 计账并从看门狗三界扣除（保留 `60 s` 墙钟兜底）、限制 `has_rt_timer` 仅限 `p->mm != NULL`、补齐 `_leaf_ext4_rw` 嵌套缺页 CSR 保护，并上线 `bcache_get_ra()` 区间批量预读（技法十四）。`40 IOPS` 拷机零误杀，BCache 缺失降 **`-68.8% / -67.1%`**，官方云端耗时缩短至 **`33m 45s`**、LTP 恢复至 **`21,191`**、实测总分 **`2791.61`**。 |
| **两项数据驱动的 A/B 淘汰方案（`seq_1` 激进预缺页与 `-icount sleep=off` 纯 `wfi/idle`）** | ① 在 `vmm.c` 对 `seq_1` 提前预清零 7 页会导致 `b_malloc_big1/big2` 为未触及页白付清零成本（LA-musl `-0.108`、RV-musl `-0.013`）；② 改纯 `wfi/idle`（8 us 尾轮询）虽然借助 `sleep=off` 跳过空闲，但每次唤醒必走完整内核态硬件定时器中断 → `trapframe_t` 全量保存恢复 → `sched_tick()` → 强制 `sched_rearm_timer()` → 双次 `wakeup_timers()`（约 400–800 条指令 = `~1 us` 确定性开销），且改变相位暴露了 `LA-glibc` 动态链接冷页缺页时 `virtio_pci_rw()` 关中断自旋尖刺（`Max: 176 us`，`cyclictest -0.095` 分），整轮墙钟耗时却仅省 `15–48 s`（`2%–5.7%`）。 | 严格依据 A/B 实测数据**全部回滚**：`vmm.c` 保留 `seq_2`（`15 → 63`）；调度器保留混合 Halt-Poll（短周期 `<=5 ms` RT 零中断轮询，长休眠先 `wfi/idle` 至到期前 `2 ms` 唤醒），在官方云端 `-icount shift=1` 下稳取 **`cyclictest 31.97 / 32.00`（99.9%）**！ |

---

## 6. 全套双架构实测成绩与可复现验证

### 6.1 官方云端评测平台定版总成绩单（QEMU `-icount shift=1`）

测试条件：官方线上评测环境（`docker.educg.net/cg/os-contest:20250624`，终赛提交 `cc7b2f3` / `contest/main` `e99ec0b`，`2026-12-26 05:17:19 – 05:51:04`，总耗时 **`33m 45s`**，QEMU 9.2.1 `-icount shift=1,align=off,sleep=off -rtc base=utc,clock=vm`，存档记录 `err/14final.html`，未修改官方 `sdcard-rv.img` / `sdcard-la.img`，零警告、零 panic，退出码 `0`）：

| 评测套件 | Linux 基线 / 理论上限 | RV64 (musl / glibc) | LA64 (musl / glibc) | **官方云端实测合计** | 相对基线 / 达成度 |
| --- | ---: | :---: | :---: | ---: | ---: |
| 固定基础项（`basic` `408` + `busybox` `216` + `lua` `36`） | `— / 664.00（常规 660）` | `330.00` | `330.00` | **`660.00`** | `basic / lua 满分` |
| `libctest-musl`（静 107 + 动 110 全通过） | `— / 434.00` | **`217`** | **`217`** | **`434.00`** | **`云端双架构 100% 满分`** |
| `lmbench`（36 项全通过） | `144.00 / 288.00` | `68.51` / `68.54` | `68.57` / `68.14` | **`273.76`** | **`+129.76`（95.1%）** |
| `iozone`（20/20 项全通过） | `80.00 / 160.00` | `39.69` / `39.73` | `39.76` / `39.80` | **`158.98`** | **`+78.98`（99.4%）** |
| `libcbench`（27/27 项全通过） | `108.00 / 216.00` | `34.85` / `37.19` | `36.18` / `37.51` | **`145.72`** | **`+37.72`（67.5%）** |
| `iperf`（6/6 项全通过） | `24.00 / 48.00` | `11.87` / `11.87` | `11.88` / `11.88` | **`47.50`** | **`+23.50`（98.9%）** |
| `netperf`（5/5 项全通过） | `20.00 / 40.00` | `9.91` / `9.91` | `9.92` / `9.93` | **`39.67`** | **`+19.67`（99.2%）** |
| `cyclictest`（4/4 项全通过） | `16.00 / 32.00` | `7.99` / `7.99` | `7.99` / `7.99` | **`31.97`** | **`+15.97`（99.9%）** |
| **6 项性能评测小计** | **`392.00 / 784.00`** | `348.06` | `349.54` | **`697.61`** | **`+305.61`（89.0%）** |
| **非 LTP 合计** | `—` | — | — | **`1791.61`** | `性能超基线 +305.61` |
| `ltp`（云端 musl `10,539` / glibc `10,652`，合计 `21,191`，稳封顶 `1000`） | `— / 1000.00（封顶）` | `5272` / `5315` | `5267` / `5337` | **`1000.00`** | `满分封顶（零误杀）` |
| **官方云端综合总分（定版）** | `—` | ✅ `exit=0` | ✅ `exit=0` | **`2791.61`** | **`33m 45s（全项 100% 复现）`** |

> **计分口径说明**：官方性能评测中，单项达标（持平官方 Linux 基线）计 `1.00` 分，优于基线按 `2 - ratio` 逼近理论渐近上限 `2.00` 分（6 项合计 392 项，基线 `392.00`，数学极限 `784.00`）。

### 6.2 阶段性能演进验证（官方云端实测链对照）

| 演进里程碑（Git Commit） | 核心技术增量 | 评测时钟环境 | 6 项性能小计 | LTP 计分子项（musl / glibc） | 官方云端实测总分 |
| --- | --- | :---: | ---: | :---: | ---: |
| `8c8bd2a`（首轮六大技法） | TCG 隔离 + 容错 `uaccess` + ASID + RO 缓存 + LIFO + 直达 EXT4 + PM QoS C0 | 云端墙钟 | `594` 左右 | `9,541` / `9,622` | `2664.48` |
| `409d0d4`（LTP 封顶 + SoftMMU 纠偏） | 活性感知看门狗 + LA64 `invtlb 0x5`/`tlbrd` + 32 页预缺页 + 64 KiB DMA + 2 MiB 步幅 | 云端墙钟 | `602` 左右 | `10,542` / `10,702`（封顶） | `2696.44` |
| `5e10c68`（云端差距全面重构） | 叶子汇编快路径 + 双级位图/512 桶 WQ/24 ms 切片/`NO_HZ_FULL` + 单趟 CoW + 混合 Halt-Poll + 监听让渡 | 云端 `-icount shift=3` | `605.53` | `10,575` / `10,611`（封顶） | `2695.53` |
| `727b6b2`（零拷贝 + ISA 加速 + O(1) `tmpfs`） | CoW 借页零拷贝（Pipe/TCP/UDP）+ RV64 `Zicboz`/`Sstc` + LA64 `LASX` + ELF RW 按需分页 + O(1) `tmpfs` / 精准 `in_dcache` | 云端 `-icount shift=3` | `625.76`（`+20.23`） | `10,413` / `10,503`（封顶） | `2715.76`（`+20.23`） |
| `494574c` / `29e03f0`（轻量级 C 快路径 + O(1) VMA + SWAR 路径加速） | `_rv/_la_fast_c` Tag-2 快路径 + 条件 CSR 恢复/回退重构 + O(1) 双向链表 VMA + 8B SWAR `uaccess_strncpy` + 128 页预缺页 + 精简 `sigreturn` | 云端 `-icount shift=3` | `639.89`（`+14.13`） | `10,331` / `10,664`（封顶） | `2729.89`（`+14.13`） |
| `53531f9` / `0c5a6e6`（零栈帧快路由 + 字键 `tmpfs` + 汇编信号帧 + 管道直切） | 零栈帧尾调用扩展快路径 + 批量 `tmpfs` 预缺页 + `arch_uaccess_match_dir_leaf` 字键创建/删除 + 纯汇编 `sigframe` + Tag-2 管道快路径/O(1) 单对端直切 + `proc->tf` 清零加固 | 云端 `-icount shift=3` | `651.18`（`+11.30`） | `10,557` / `10,679`（封顶） | `2741.18`（`+11.30`） |
| `0526965` / `c917c32`（同口径校准：技法十三） | Tags `2..11` 纯汇编叶子集群 + LA64 HAL 对齐 + `ext4` 512 槽直连块缓存指针 + Socket `fast_wait_slot` 直切/放宽 `ITIMER_REAL` + 线程/内存快路径 | 本地 `-icount shift=3` | `660.58`（`+9.40`） | `10,557` / `10,674`（封顶） | `2750.58`（`+9.40`） |
| `0526965` / `c917c32`（切换 `shift=1`） | 官方脚本切换至 `-icount shift=1`，`libctest-musl` 云端达成 `217/217 × 2 = 434` | 云端 `-icount shift=1`（`42m 53s`） | `697.42`（`89.0%`） | `10,545` / `10,323`（封顶） | `2791.42` |
| `2e63caa`（故障排查轮 `13badres`） | 合规清理 79 硬编码名改为通用三界看门狗，遭遇云端慢盘拥塞误杀 I/O 等待用例 | 云端 `-icount shift=1`（`73m 11s`） | `697.42` | `7,683` / `7,925`（总 `15,608`） | `2695.75`（故障定位） |
| **`cc7b2f3` / `e99ec0b`（定版：技法十四）** | **VirtIO-blk `iowait` 隔离通用看门狗 + EXT4 `bcache_get_ra` 批量预读（缺失降 `67%–69%`）+ `-O3`/`zba-zbb-zbs`/`la464`/LASX 内联读写 + `sig_dirty` + 直写 TID** | **云端 `-icount shift=1`（`33m 45s`）** | **`697.61`（`89.0%`）** | **`10,539` / `10,652`（封顶，零误杀）** | **`2791.61`（定版）** |

> **口径说明**：早期墙钟本地测试（无 `-icount`）因宿主机主频高于云端且未按固定指令率计时，本地 6 项性能折算分曾偏高；自对齐官方 `-icount` 参数后，`-icount shift=3` 下本地预测 `2741.35` 与云端实测 `2741.18` 仅差 `0.17` 分，新脚本 `-icount shift=1` 下本地回归与官方终赛 `2791.61`（`14final.html`）的四组 LTP **逐位完全一致**，具备极高的一致性与可复现性。

### 6.3 可复现开发环境与离线构建

本项目完全适配官方评测容器 `docker.educg.net/cg/os-contest:20250624`，断网离线执行 `make -j8 all` 约 2 秒即可零警告生成根目录双架构 ELF64 内核 `kernel-rv`（`3.2 MiB`）与 `kernel-la`（`3.5 MiB`）：

- **编译工具链**：`riscv64-linux-gnu-gcc 11.4.0`（或 13.3.0）、`loongarch64-linux-gnu-gcc 13.2.0`、GNU Make、GNU Binutils
- **运行平台**：QEMU 9.2.1（`qemu-system-riscv64`、`qemu-system-loongarch64`）
- **相关提交材料**：[docs/results/build-verify.txt](results/build-verify.txt) ｜ [docs/results/README.md](results/README.md) ｜ [docs/ai-interaction.md](ai-interaction.md) ｜ [docs/progress.pptx](progress.pptx) ｜ [docs/demo.mp4](demo.mp4)
