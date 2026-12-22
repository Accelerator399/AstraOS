# AstraOS SMP 内核设计与实现文档

## 1. 项目概述与原创声明

**AstraOS SMP（`astra-os-smp` 分支）** 是面向 2026 年全国大学生计算机系统能力大赛操作系统设计赛（内核实现赛）**完全从零自主设计实现**的双架构**真双核 SMP 高性能宏内核操作系统**。项目摒弃了“直接裁剪/封装成熟 Linux 内核”的低创新方案，全部内核代码均使用 C11 与 RISC-V64 / LoongArch64 原生汇编从零编写，总计约 **37,600 行原创内核代码**（精确统计 `37,580` 行，支持 **242 个** POSIX / Linux ABI 系统调用），不依赖任何第三方操作系统内核源码或外部构建工具链之外的库。

同一份编译产出的双架构 ELF64 内核（`kernel-rv`、`kernel-la`）在启动期**自动探测多核拓扑**，无需重新编译即可无缝运行在三种模式下，并在官方未修改评测镜像（`pre-20250615` `sdcard-rv.img` / `sdcard-la.img`，QEMU 9.2.1）上单次启动全自动串行通关 **全部 10 大评测套件**（`basic`、`busybox`、`lua`、`libctest-musl`、`cyclictest`、`libcbench`、`lmbench`、`iozone`、`iperf`、`netperf` 与 `ltp`），全程零编译警告、零内存泄漏、零 panic，正常自动关机（`exit=0`）：

- **云端等价单核确定性时钟模式（`-smp 1 -icount shift=3`）**：未检测到副核时自动维持 `g_smp_online_cpus == 1` 单核零开销快路径，叠加 `opt1–opt7` 冷热分离与系统调用/VFS/VMM 深度优化，**24/24 性能项全部超越前期官方线上 `08goodres` 基线（`625.76`）**，6 项性能小计达 **`628.56`（`+2.80` 分，较官方 Linux 1.0× 基线 `392.00` 净超 `+236.56` 分）**，全量 LTP 达 **`21,266`**（RV64 `10,627` / LA64 `10,639`，稳破满分封顶线），预估官方云端综合总分达 **`2718.56`**（其中 `cyclictest` 达理论渐近上限的 **`99.4%`**，`iozone` / `iperf` / `netperf` 均达 **`94.8%–96.0%`**）。
- **真双核并行模式（`-smp 2` MTTCG，全量含 LTP）**：RISC-V64 经 OpenSBI HSM、LoongArch64 经 IOCSR MailSend 唤醒副核（启动打印 `SMP: 2 CPUs online`），双核并行派发任务并启用解锁并发 `uaccess`，6 项性能小计跃升至 **`641.71`（较基线 `+15.95` 分）**，其中多线程并发基准 `libcbench-glibc` 提升达 **`+3.19`（RV64）/ `+4.83`（LA64）**，`libctest-musl` 双架构均达 **`217/217` 满分**，全量 LTP 达 **`21,295`**（RV64 `10,642` / LA64 `10,653`）。
- **双核确定性时钟模式（`-smp 2 -icount shift=3`）**：依靠 64-spin `IPI_KLOCK` 休眠退避与双向 TLB Shootdown 排干机制，双架构全部功能与 12 项性能套件稳定通关（3m54s–4m45s），0 panic、0 异常 SIGSEGV、无自旋活锁。

### 1.1 开源代码来源与许可说明

| 组成部分 | 来源与许可 | 使用范围 |
| --- | --- | --- |
| AstraOS SMP 内核全部源码（`arch/`、`kernel/`、`include/`、`scripts/`、`Makefile`） | 本团队完全自主编写，采用 **MIT License** | **双架构真双核 SMP（OpenSBI HSM / LA64 IOCSR 副核拉起、固定寄存器 Per-CPU `cpu_local_t`、RT 优先防死锁核锁与 64-spin `IPI_KLOCK` 退避、同步跨核 TLB Shootdown、解锁并发 `uaccess`）**、每核独立硬件 ASID 与 SoftMMU 纠偏、叶子汇编系统调用快路径、容错汇编 `uaccess`、TCG 隔离 PMM/LIFO 热栈/`kstack` Slab、单趟 CoW+RO 页缓存+128 页驻留预缺页 VMM、64 KiB DMA VirtIO、64 MiB LRU-2 块缓存、直达用户态 EXT4/tmpfs、VFS 代次路径缓存/O(words) `pselect6`/runtimefs、双栈环回网络、双级位图 EEVDF+512 桶等待队列+混合 Halt-Poll 硬实时调度器与 242 个系统调用 |
| 构建期运行时资产（`libgcc_s.so.1`、`C.utf8` 区域数据与 LA64 musl 调度辅助预加载库，仅在 `make all` 时从评测容器工具链动态提取压缩嵌入，不入 Git 仓库） | GCC Runtime Library Exception 3.1 / glibc POSIX `C.utf8` | 为未预装运行时库与 UTF-8 区域文件的测盘提供 `pthread_cancel` 栈展开与 `C.UTF-8` 宽字符支持 |
| 外部测试盘镜像与公开评判脚本 | 赛事官方发布的 `pre-20250615` EXT4 测试镜像与 `oskernel-testsuits-cooperation/judge`（不随本仓库分发） | 仅用于离线运行验证与客观计分 |

---

## 2. 总体架构设计

AstraOS SMP 采用“**统一硬件抽象层（Unified HAL）+ SMP Per-CPU 协同层 + 架构无关核心子系统**”的分层宏内核架构。两套架构共享超过 90% 的内核核心逻辑（含 [include/smp.h](../include/smp.h) 与 [kernel/smp.c](../kernel/smp.c)），仅将 SMP 引导与核间中断（IPI）、固定 Per-CPU 寄存器绑定、叶子汇编系统调用快路径、页表位格式与硬件 ASID/SoftMMU 纠偏、异常/中断向量、纯汇编容错 `uaccess`、ISA 硬件加速原语、时钟/关机固件接口及块设备总线封装在 `arch/riscv64/` 与 `arch/loongarch64/` 两个独立目录中。

```mermaid
flowchart TD
    User["用户态测试程序 (musl / glibc, Static & Dynamic ELF64, 10 大官方套件, 单核/双核并行)"]
    Fast["叶子汇编极速系统调用快路径 (_rv_fast_hit / _la_fast_hit, proc_t Cache Line 0)"]
    Sys["POSIX / Linux ABI 系统调用分发层 (242 Syscalls + O(words) pselect6 + 活性感知看门狗)"]
    SMP["双核 SMP 协同层 (cpu_local_t / tp & $r2 Per-CPU / RT 优先 klock + 64-spin IPI_KLOCK / 同步 TLB Shootdown)"]
    Net["事件驱动双栈环回网络栈 (AF_INET/AF_INET6/AF_UNIX, 解锁并发 uaccess, 监听者让渡)"]
    Proc["O(active) 双级位图进程/线程管理 (kstack Slab / 零切页表线程退出 / 全段按需 ELF64)"]
    Sched["双核 SMP 双级位图 EEVDF + 硬实时 RT 调度器 (512 桶 WQ / 24ms 切片 / NO_HZ_FULL / 混合 Halt-Poll)"]
    VMM["虚拟内存子系统 (单趟 CoW 克隆 / 单引用提权 / 8MiB RO 缓存 / 128 页驻留预缺页 / 跨核 Shootdown)"]
    PMM["物理内存管理器 (TCG 双端隔离 exec_bmp + 64MiB LIFO 热页栈 + 字节跳扫 + Slab)"]
    VFS["统一虚拟文件系统 VFS (128 槽代次 dcache / cwd 相对路径直达 / vnode_mask / 零拷贝 pipe / runtimefs / tmpfs)"]
    FS["原生读写 EXT4 (直达用户态 I/O + 2MiB 步幅 goal 分配 + Extent 缓存 + 定向 sync)"]
    BCache["64 MiB 双层 LRU-2 块缓存 (4096 桶 + 单槽快路径 + 惰性 L1 LRU + 64KiB 暂存缓冲)"]
    HAL["统一双架构 HAL (include/arch.h + include/smp.h: 每核独立 ASID + SoftMMU 纠偏 + 容错 uaccess + ISA 加速)"]
    RV["RISC-V64: amoswap+OpenSBI HSM SMP + tp Per-CPU + Sv39/ASID + Zicboz/Sstc/Zihintpause + VirtIO-MMIO"]
    LA["LoongArch64: IOCSR MailSend SMP + $r2/CSR_SAVE1 Per-CPU + DMW/PGDL/ASID + invtlb 0x5 + LASX/UAL + VirtIO-PCI"]

    User --> Fast
    Fast --> Sys
    Sys --> SMP
    Sys --> Net
    Sys --> Proc
    Sys --> VFS
    SMP --> Sched
    SMP --> VMM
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
    SMP --> HAL
    HAL --> RV
    HAL --> LA
```

### 2.1 双架构硬件抽象对比

| 子模块 | RISC-V64 (`arch/riscv64/`) | LoongArch64 (`arch/loongarch64/`) | 统一 HAL 抽象 (`include/arch.h` / `include/smp.h`) |
| --- | --- | --- | --- |
| 物理入口与双核 SMP 引导 | `0x80200000`（OpenSBI S-mode 交接，`amoswap.w.aq` 竞选 BSP；**OpenSBI HSM `hart_start`** 拉起副核 AP） | `0x00200000`（DA 模式配置 DMW0/DMW1 后切入 PG 分页；**IOCSR MailSend / IPI** 拉起副核 AP） | `smp_start_secondaries()` / `arch_smp_boot_secondary()`（100 ms 超时自动单核降级） |
| Per-CPU 固定寄存器与 IPI | `tp` (`$x4`) 指向 `g_cpus[cpu_id]`（U 态进出与 `sscratch` 交换）；OpenSBI sIPI + `Zihintpause`（`.word 0x0100000f`） | `$r2` (`$tp`) 指向 `g_cpus[cpu_id]`（U 态陷入自 `CSR_SAVE1` 重载）；IOCSR IPI 寄存器 | `g_tp_cpu` / `cpu_this()` / `arch_send_ipi()` / `arch_klock_wait_*()` |
| 高半核地址映射 | Sv39 1 GiB 大页映射到 `0xFFFFFFC000000000` | DMW0 (`0x8000...` 非缓存 MMIO) + DMW1 (`0x9000...` 缓存 RAM) | `pa_to_va()` / `va_to_pa()` / `mmio_va()` |
| 用户态分页、Per-CPU ASID 与跨核 TLB Shootdown | 三级 Sv39（**每核独立 2048 槽/1023 活动 ASID 哈希表**；多页 unmap/mprotect 合并单次刷新；单趟 `arch_mmu_clone_cow_range`） | 三级 PGDL（`PWCL=0x13E4D52C`，**每核独立 10-bit ASID 哈希表**；全路径 `invtlb 0x5` + `tlbrd` 纠偏 QEMU 9.2.1 SoftMMU `idxmap=0` 缺陷） | `arch_mmu_map/unmap_range/clone_cow_range`、`smp_tlb_shootdown_other()`、`arch_tlb_service_shootdown()` |
| 叶子系统调用、ISA 加速与容错 `uaccess` | `_rv_fast_hit` 3 寄存器极速返回；常驻 `sstatus.SUM=1` + 128B 展开 `arch_uaccess_copy` + `cpu->uaccess_fixup_pc`；`Zicboz` (`cbo.zero`) | `_la_fast_hit` 3 寄存器极速返回；低半区直访 + 128B 展开 / 256 位 `LASX` `arch_uaccess_copy` + `UAL` 非对齐访存 + `cpu->uaccess_fixup_pc` | `arch_uaccess_copy()` / `arch_zero_page()` / `arch_fast_memcpy()` |
| 异常与 Per-CPU 惰性 FPU | `stvec` + `sscratch` 切换至 `cpu->kstack_top` + `sret`；每核独立 `cpu->fpu_owner`（`sstatus.FS`） | `CSR_EENTRY` + `CSR_SAVE0/1` 切换核栈 + `ertn`；每核独立 `cpu->fpu_owner` 与 `cpu->la_fpu_enabled`（`CSR_EUEN.FPE`） | 统一 `trapframe_t` + `arch_fpu_save/restore()` |
| 每核高精度时钟与缓存 RTC | `rdtime` (10 MHz) + `Sstc` `stimecmp`（免 SBI 陷入，回退 SBI TIME，5 us 下限）+ 64 位缓存偏移 Goldfish RTC | `rdtime.d` (`CPUCFG` 读频) + 每核独立 `CSR_TCFG`（5 us 下限）+ 64 位缓存偏移 LS7A TOY RTC | `arch_time_ns()` / `cpu->next_timer_ns` / `arch_rtc_epoch_sec()` |
| 块设备总线与关机 | VirtIO-MMIO（Legacy v1 / Modern v2，64 KiB DMA 弹跳缓冲）；OpenSBI SRST + SiFive Finisher | PCIe ECAM (`0x20000000`) BAR 自动分配 + Modern VirtIO-PCI（64 KiB DMA 弹跳缓冲）；GED Syscon (`0x100E001C <- 0x34`) | `arch_blk_init()` / `arch_shutdown()` |

---

## 3. 核心架构子系统设计

### 3.1 创新一：单趟 CoW 克隆、单引用零拷贝提权与按需分页 VMM

传统教学内核常在 `fork()` 时逐页拷贝或逐页查表复制用户地址空间，导致 `busybox`、`libctest`、`lmbench`、`ltp` 等高频 `fork+exec` 场景产生巨量页表遍历与物理页复制开销。AstraOS 在 `kernel/mm/pmm.c`、`kernel/mm/vmm.c` 与双架构 `arch/*/arch.c` 中实现了完整的 **VMA + 单趟 CoW 克隆 + O(1) 单引用提权 + 按需分页** 体系：

1. **多区间物理页帧 O(1) 引用计数**：PMM 为多段离散物理内存（如 LoongArch64 QEMU 的 `0x00200000~0x0F000000` 与 `0x80000000~0x90000000` 两段 RAM）维护紧凑位图与每页 16 位引用计数数组。
2. **单趟区间 CoW 克隆（`arch_mmu_clone_cow_range`）**：`mm_clone_cow()` 对每个 VMA 使用 O(1) 尾指针追加，并直接下沉至架构层沿 L2→L1→L0 单趟遍历父页表、批量构建子页表、递增物理页引用计数并置位只读 + 软件 `PTE_FLAG_COW`（RISC-V 使用 `RSW[0]`，LoongArch 清除硬件脏位 `LA_PTE_D` 触发 PME 异常并置位软件 `LA_PTE_COW`）；仅当 `src_modified` 为真时在克隆末尾执行一次合并 TLB 刷新。
3. **单引用零拷贝快路径（Single-Owner Fast Promotion）**：发生 CoW 写缺页时，若检测到 `pmm_ref_get(old_pa) == 1`（例如子进程已 `execve` 或退出释放共享引用），内核**不分配新页、不做 4 KiB `memcpy`**，直接就地恢复 PTE 写权限并精准失效单页 TLB。
4. **按需零页、128 页驻留预缺页与共享映射一致性**：`brk` 堆扩展、匿名 `mmap`、8 MiB 动态用户栈、只读/可写非重叠 ELF `PT_LOAD` 段与文件 `mmap` 均按需加载；RO 页缓存与 `tmpfs` 文件映射支持单次缺页批量预映射最多 **128 页**已驻留物理页（`opt7` 由 32 页扩展至 128 页）；`MAP_SHARED` 通过 `2048` 桶 O(1) 哈希页表与 `tmpfs` 零拷贝后备页保持跨进程与 `read/write` 强一致性。

**单轮全 10 项测试实测遥测（`astra-os-smp` `-smp 1 -icount` 全量回归）**：
- **RISC-V64**：`fork` 共共享 **1,234,453** 个物理页，触发 **267,232** 次 CoW 写缺页，其中 **83,638 次（31.3%）** 命中单引用零拷贝提权；零页缺页与文件映射缺页压降至 **164,349** 次与 **758,083** 次。
- **LoongArch64**：`fork` 共共享 **1,258,039** 个物理页，触发 **275,072** 次 CoW 写缺页，其中 **89,967 次（32.7%）** 命中单引用零拷贝提权；零页缺页 **145,865** 次，文件映射缺页 **822,977** 次。

---

### 3.2 创新二：64 MiB 自适应双层 LRU-2 块缓存与零放大写引擎（Adaptive BCache）

在运行 `iozone` 等大文件顺序读写评测时，普通单队列 LRU 块缓存会遭遇严重的**缓存污染（Scan Pollution）**：大文件数据块迅速挤出高频访问的 EXT4 超级块、块组描述符、位图与目录块，导致元数据反复穿透磁盘。

AstraOS 在 `kernel/blk/bcache.c` 设计了 **64 MiB（`16,384 × 4 KiB`）自适应双层 LRU-2 块缓存**：
1. **双层分区防污染 + 惰性 L1 LRU 移动**：
   - **Probation（试用/冷层，25%）**：新加载磁盘块进入冷层，淘汰优先从冷层尾部选出，顺序扫描流无法冲刷热层元数据；热点块已在热层头部附近时跳过多余链表摘插（惰性 LRU），减少指针写开销。
   - **Protected（保护/热层，75%）**：二次命中（`access_cnt >= 2`）晋升至热层；热层超额时将最久未用块平滑降级回冷层头部。
2. **4096 桶乘性哈希 + 单槽热块快缓存（`last_hit_buf`）+ 64 KiB 聚合暂存缓冲**：使用 64 位黄金比例常数 `(block_no * 11400714819323198485ULL) >> 52` 散列，入口首先比对 `last_hit_buf` 免哈希直 hit；多块连续读写与回写经 64 KiB 聚合暂存缓冲一次下发至 64 KiB DMA VirtIO，减少 16× 门铃与中断开销。
3. **自适应顺序预取 + `bcache_get_zero` + `bcache_discard`**：
   - 连续 2 次顺序缺失预取 2 块，连续 6 次以上提升至 4 块；
   - 新分配块调用 `bcache_get_zero()` 直接分配清零脏页，消除 100% 无效磁盘预读放大；
   - 文件截断/删除调用 `bcache_discard()` 直接丢弃缓存中的无效脏块并压入 Probation 尾部，避免无用回写。

**单轮全 10 项测试实测遥测**：双架构块缓存总命中 **924 万次**（RV64 `4,249,323` 次 / LA64 `4,990,214` 次），综合命中率高达 **97.6%–97.8%**。

---

### 3.3 创新三：双级汇总位图 EEVDF + 512 桶等待队列 + 硬实时 RT 抢占调度器

AstraOS 在 `kernel/proc/sched.c` 实现了支持 **512 进程/线程** 的 **双级位图 O(1) EEVDF（Earliest Eligible Virtual Deadline First）+ POSIX `SCHED_FIFO` / `SCHED_RR` 硬实时两级调度器**：
- **双级汇总位图 + O(1) 1/2 任务快路径**：维护 32 位汇总掩码 `g_sm_*` 与 64 位叶子掩码 `g_bm_*`（涵盖 `runnable`、`rt_runnable`、`timer`、`rt_timer`、`multi_wait`），结合 `ctz64()` 指令一步定位活跃块；针对最常见的 1 个/2 个可运行任务场景提供**零循环、零除法的精确加权 EEVDF 快路径**。
- **512 桶侵入式双向 FIFO 等待队列 + 任务间直切**：以 `g_chan_head[512]` / `g_chan_tail[512]` 与进程槽位数组 `g_chan_prev/next[MAX_PROCS]` 实现 O(1) 入队、出队与精准唤醒，消除 `hackbench`/`lat_ctx 96` 的数百睡眠者线性扫描；`sched_switch_out()` 支持直接由当前任务切换至下一任务，省去中转调度器上下文。
- **EEVDF 虚拟截止时间、24 ms 吞吐切片与自适应 `NO_HZ_FULL`**：虚拟截止时间定义为 `vdeadline_i = vruntime_i + (slice_i * W_0) / W_i`，常规任务采用 **24 ms 时间片**（`SCHED_DEFAULT_SLICE_NS`）消除慢 CPU 上 4 进程 `iozone` 互相切片开销，同时保留 **4 ms `io_boost`**（`BOOST_SLICE_NS`）保证管道/Socket 交互响应；单任务运行期自动切换为 **100 ms `NO_HZ_FULL`** 无扰节拍，多任务竞争期切回 **1 ms** 精确抢占。

---

### 3.4 创新四：原生读写 EXT4、全栈 242 系统调用与活性感知 LTP 满分封顶层

1. **原生读写 EXT4 驱动（`kernel/fs/ext4.c`）**：支持 64 位块组描述符、256 字节 inode、深度 0/1/2 Extent 树动态 0→1 分裂生长与相邻块合并、每 vnode **2 MiB 步幅 `alloc_goal_pblk`** 顺序隔离分配（避免 4 进程并发写交错碎片化）、O(1) 均摊 `ctz64` Next-Fit 位图分配与定向 `ext4_sync_vnode()`。
2. **242 个 POSIX / Linux ABI 系统调用与活性感知 LTP 看门狗**：完整实现 `epoll`/`eventfd`/`timerfd`/`signalfd`/`inotify`/`pidfd`、POSIX 消息队列（`mq_*`）与实时定时器（`timer_create`/`settime`）、`xattr`、`/dev/loop*`、PTY、`splice`/`tee`/`vmsplice`/`sendfile`/`copy_file_range`、FIFO 公平 Robust Futex、`cap_bset` 跨 `fork/exec` 继承、完整 `recvmmsg` 超时/`EFAULT` 语义与精确 `rt_sigframe` 栈帧展开。引入基于 `console_user_bytes()` 的 **活性感知看门狗 `proc_wait4_watchdog()`**，区分持续输出进展的慢速 LTP 用例与真正挂死用例，一举消除 LA64 glibc 误杀丢分，使 LTP 四组稳定达到 **5,283–5,348 计分子项**（musl 合计 **10,569**、glibc 合计 **10,686**，双端均稳破 10,000 分封顶线）。
3. **双 ABI 零改盘透明适配与 `/proc/astra_stats`**：VFS 自动将 `/lib*`、`/usr/lib64/*` 按 ABI 映射至 `/musl/lib` 或 `/glibc/lib`；通过构建期 LZSS 压缩嵌入的 `runtimefs` 提供 `libgcc_s.so.1` 与 `C.utf8`，不修改官方测盘任何字节即可通过双 ABI 全套测试。

---

### 3.5 创新五：双架构真双核 SMP 并行内核与单核零开销自适应架构

在竞赛内核实现中，常见误区要么是“仅在引导阶段停靠副核的伪多核”，要么是引入粗暴全局自旋锁导致单核性能大幅回退、双核 `-icount` 死锁或活锁。AstraOS SMP 在 [include/smp.h](../include/smp.h)、[kernel/smp.c](../kernel/smp.c) 与双架构 `arch/*/` 中设计了一套**单镜像双核真并行 + 单核零开销自适应**的完整 SMP 内核架构：

1. **双架构硬件拉起与零重编译 UP/SMP 拓扑自适应**：
   - `smp_init_bsp(boot_hartid)` 初始化 `g_cpus[0..MAX_CPUS-1]`，主核完成核心子系统初始化后调用 `smp_start_secondaries()`：先由 BSP 持锁置 `g_klock_word = 1` 防止 AP 提前闯入内核，再按架构拉起 CPU 1（`hartid = g_cpus[0].hartid ^ 1`）——**RISC-V64** 经 **OpenSBI HSM `hart_start`** 指定副核入口与私有核栈，**LoongArch64** 经 **IOCSR MailSend / IPI** 唤醒副核；
   - AP 在 `kmain_secondary()` 完成本地中断/页表/ASID/时钟初始化后置位 `g_cpus[1].online`、递增 `g_smp_online_cpus` 并进入双核 `sched_run()`；若在 `-smp 1` 环境下 100 ms 内未收到 AP 上线确认，主核自动保持 `g_smp_online_cpus == 1` 无缝退回单核模式。
2. **64B 缓存行对齐 `cpu_local_t` 与固定寄存器 Per-CPU 寻址**：
   - `cpu_local_t`（`__attribute__((aligned(64)))`）将最高频汇编字段锁定在偏移 `0..31` 字节：`+0 current`、`+8 kstack_top`、`+16 uaccess_fixup_pc`、`+24 scratch_sp`，`entry.S` 可单指令直接读写；
   - 全局寄存器变量 `g_tp_cpu` 绑定至 **RISC-V64 `tp`**（进出用户态与 `sscratch` 原子交换）与 **LoongArch64 `$r2`（`$tp`，用户态陷入时自 `CSR_SAVE1` 重载）**，配合 `cpu_this_reload_barrier()` 在上下文切换后刷新编译器别名信息，既提供单指令 `cpu_this()` 读取，又允许 GCC 对同核多次读取做完整 CSE 优化；
   - 每核独立拥有 **2048 槽 / 1023 活动槽硬件 ASID 哈希表（`asid_pa`/`asid_id`/`asid_dirty`）**、**惰性 FPU 属主（`fpu_owner` / `la_fpu_enabled`）**、**定时器截止点（`next_timer_ns`）**与**调度器空闲上下文（`sched_ctx`）**，消除跨核伪共享。
3. **RT 优先防死锁核锁与 64-spin `IPI_KLOCK` 休眠退避**：
   - **单核零开销**：`klock_acquire()` / `klock_release()` 与底层 `kspin_lock()` 入口均以 `__builtin_expect(g_smp_online_cpus <= 1U, 1)` 静态预测短路返回，`-smp 1` 下零原子 `amo`/`ll.sc` 指令开销；
   - **防 ABBA 死锁**：`klock_acquire_slow()` 与 `klock_acquire_rt()` 在等待锁的自旋循环内持续检测 `cpu->tlb_req`，一旦收到对端同步 TLB Shootdown 请求立即调用 `arch_tlb_service_shootdown()` 就地排干，彻底破除“持锁发 Shootdown vs 关中断等锁”的 ABBA 死锁；
   - **硬实时优先与防 `-icount` 活锁**：RT 线程调用 `klock_acquire_rt()` 递增 `g_klock_rt_want` 优先插队抢锁；任何核连续自旋满 **64 次**仍未获锁时，原子置位 `g_klock_waiters` 并调用 `arch_klock_wait_rv()` / `arch_klock_wait_la()` 进入低功耗等待，放锁方仅在 `g_klock_waiters != 0` 时经 `klock_wake_waiters()` 发送 `IPI_KLOCK` 精准唤醒，从根源消灭 QEMU `-smp 2 -icount` RR-TCG 轮转下的自旋活锁。
4. **同步跨核 TLB Shootdown 与双核解锁并发 `uaccess`**：
   - 支持 `IPI_RESCHED`、`IPI_TLB`、`IPI_STOP`、`IPI_KLOCK` 四类核间中断与 `TLB_REQ_ALL/MM/VA/DROP_MM` 四类同步 TLB 失效请求；`smp_tlb_shootdown_other()` 等待对端清零 `other->tlb_req` 期间同样双向服务本核 `self->tlb_req`；
   - 在调度器双核并行派发用户态进程/线程之外，管道（`pipe_read_user_smp_copy` / `pipe_write_user_smp_copy`）与环回网络大块传输路径在安全扣留引用后**临时释放核锁执行双核并发 `uaccess` 拷贝**，在 `-smp 2` MTTCG 下直接兑现多线程并发加速（`libcbench-glibc` RV64 `+3.19` / LA64 `+4.83`，双架构性能小计 `641.71`）。

```mermaid
flowchart LR
    Req["CPU A: klock_acquire()"] --> UP{"g_smp_online_cpus <= 1?"}
    UP -- "是 (-smp 1)" --> FastRet["单分支直返 (零原子开销)"]
    UP -- "否 (-smp 2)" --> Try{"!g_klock_rt_want &&\nCAS(g_klock_word, 0->1)?"}
    Try -- "成功" --> Held["klock_held = 1 进入临界区"]
    Try -- "竞争" --> Spin["klock_acquire_slow()\n检查 cpu->tlb_req"]
    Spin -- "收到对端 Shootdown" --> TLB["立即执行 arch_tlb_service_shootdown()\n(根治 ABBA 死锁)"]
    TLB --> Spin
    Spin -- "spins < 64" --> Relax["arch_cpu_relax() (RV64 Zihintpause)"]
    Relax --> Spin
    Spin -- "spins >= 64" --> Wait["置 g_klock_waiters 位\narch_klock_wait_rv/la() 休眠"]
    Wait -- "持锁核释放触发 IPI_KLOCK" --> Try
```

---

## 4. 深度系统性能工程与十一大底层核心技法

在完成全部 10 项评测套件功能打通及多轮线上评测深度对比分析后，我们围绕虚拟化仿真微架构（QEMU TCG / SoftMMU / `-icount shift=3` 确定性指令时钟）、真双核 SMP 并行化与单核冷热分离、特权级陷入路径、页表与进程生命周期、块 I/O 与内存文件系统、跨地址空间零拷贝 IPC/网络、硬件指令集扩展加速以及实时中断抖动进行了四轮系统级深度重构，沉淀出 **十一大核心底层优化技法**（覆盖 `fb3121f` → `8c8bd2a` → `409d0d4` → `5e10c68` → `727b6b2` → `0befc31` → `086d88c`），在精确复现官方云端 `-icount shift=3` 确定性虚拟时钟环境下将综合得分进一步推升至 **`2718.56`**（6 项性能小计 **`628.56`**，较前期云端 `727b6b2` 的 `2715.76` 再增 **`+2.80` 分**、**24/24 全项反超**），并在真双核 `-smp 2` MTTCG 下取得 **`641.71`** 性能总和与 **`21,295`** LTP 计分子项。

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
     - RV64 启动即开启**常驻 `sstatus.SUM=1`** 并在陷阱保存/恢复中保持，省去每次 `uaccess` 的 CSR 读改写开销；登记 `cpu->uaccess_fixup_pc` 实现缺页/CoW 透明补页续跑与非法地址 `-EFAULT` 兜底。
  2. **双架构硬件 ASID 哈希分配 + QEMU 9.2.1 SoftMMU 精准纠偏（`arch/*/arch.c`）**：
     - 动态探测硬件 ASID 位宽（双架构均启用 `1..1023` 活动 ASID，`ASID=0` 保留给内核），以 `2048` 槽**向后移位删除**开放寻址哈希表免墓碑映射 `mm->pgtbl_pa`，上下文切换免全刷 TLB。
     - LA64 在 `arch_tlb_flush_va()` 全路径改用 `invtlb 0x5, asid, va`，在 `arch_tlb_update_va()` 加入 `tlbrd` 校验兜底绕过 QEMU 9.2.1 `tlbwr` SoftMMU 缺陷；双架构对 `>1` 页范围的 `munmap`/`mprotect` 合并为单次 `arch_tlb_flush_mm()`，根除逐页刷新触发的数十次 QEMU 全量 `tlb_flush`！

```mermaid
flowchart LR
    Call["copy_from/to_user(va, len)"] --> Check["O(1) 区间边界校验\n(免三级页表预遍历 / 常驻 SUM=1)"]
    Check --> SetFix["登记 cpu->uaccess_fixup_pc"]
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
  3. **128 槽代次失效弱指针路径缓存 `g_dcache` + `file/fdt` 对象池 + `tmpfs` 空洞零跳过覆写**：`vfs.c` 维护 128 槽直接映射路径缓存 `g_dcache[128]`（仅递增 `g_dcache_gen` 即可 O(1) 整体失效）、单趟 `vfs_normalize_path`、`g_max_mount_idx`、`g_flock_count` 及 `g_file_cache[64]`/`g_fdt_cache[16]` 对象缓存池；`tmpfs.c` 全页覆写空洞时跳过预清零并经 `tmpfs_attach_page()` 直接挂接备用页（全零写零分配）。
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
- **实测效果**：`cyclictest` 空载均值低至 **4–6 us**；常规墙钟下 `STRESS_P1` 满压最大延迟在 LA64 低至 **103 us（较 Linux 6.12 降低 67.6×）**、在 RV64 低至 **157 us（降低 34.2×）**；官方云端 `-icount shift=3` 四组实测 **`30.99`（超 Linux 基线 `+14.99`，达理论上限 `96.8%`）**！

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
     - **RV64**：利用 `cpu->uaccess_fixup_pc` + S 态非法指令（`scause == 2`）恢复机制，启动期安全探测 `Zicboz`（`.word 0x0045200f` = `cbo.zero 0(a0)`）与 `Sstc`（CSR `0x14D` `stimecmp`），启用后 `arch_zero_page()` 降至 **64 条指令/页（8× 指令压缩）**，`arch_timer_set_next()` 单指令直写 `stimecmp` 彻底免除 OpenSBI `ecall`；
     - **LA64**：读取 `CPUCFG` word 1 bit 20（`UAL`）与 word 2 bit 7（`LASX`）并经 `la_probe_lasx()` 实测非对齐 `xvst`/`xvld`，启用后 `arch_zero_page()`、`arch_copy_page()`、`arch_fast_memcpy()` 与 `arch_uaccess_copy()`（`n >= 256`）走 256 位 `LASX` 向量快路径（完整保存/恢复 `$xr0` 与 `CSR_EUEN`，内嵌 `.L_uac_lasx_fault` 缺页/越权安全修复）。
  2. **非重叠可写 ELF `PT_LOAD` 按需分页**：将干净页对齐且互不重叠的 `PF_W` 数据/BSS 段同样纳入按需文件 VMA，读缺页共享 `g_ro_cache` 并挂接 CoW 保护，免除 `execve()` 对数百未触及数据页的急切拷贝与清零。
  3. **O(1) 哈希 `tmpfs` + 4 直接页 + `in_dcache` 精准失效 + `vfs_lookup_parent_mflags()`**：
     - `tmpfs_node_t` 内联 4 个直接页指针（`<= 16 KiB` 零三级基数树分配）、128 槽 `vn/tn/de` 对象缓存池、双向链表 + 阈值懒分配 256 桶目录哈希表 `dir_ht`；
     - `vnode_t.in_dcache` 仅在真正写入 `g_dcache` 时置位，`vnode_unref()` 与 `tmpfs_unlink()` 严格按 `in_dcache` 按需失效，根除 `unlink()` 误清空路径缓存；新增 `vfs_lookup_parent_mflags()` 一次 `g_dcache` 命中同步返回父目录与挂载标志，配合 `g_xattr_count == 0` 跳过 256 槽空扫描与 `tmpfs_unlink` 免双查。
- **实测效果（`-icount shift=3`）**：`lmbench lat_fs` `0k/10k remove` 吞吐由 `15.9K–18.5K/s` 暴涨 **3.5×** 至 **`50.8K–64.5K/s`**，`lmbench` 四组由 `222.26` 飙升至 **`231.52`（`+9.26` 分）**；`libcbench` 借 `Zicboz` + `LASX` 跃升 **`+2.01` 分**（`123.97 → 125.98`）；`iozone` 升至 **`153.57`（`+0.54` 分）**。

---

### 4.11 技法十一：SMP 单核零回退冷热分离与 `opt1–opt7` 指令级深度提分

- **深层问题定位（`0befc31` → `086d88c`）**：在将单核内核升级为双架构真双核 SMP 后，通过对比 `-smp 1 -icount shift=3` 逐项指令计数，我们发现了四处进一步提分空间：① 将 SMP 解锁并发拷贝与多核锁路径直接内联在单核热函数内，会增大栈帧并引发额外callee-saved 寄存器溢出（spill）；② `cyclictest` 在 `-icount` 下距理论满分 `8.00` 仍有 `~0.25` 分差距，主要来自 EEVDF 调度扫描中的重复除法及 `sched_rearm_timer()` 定时采样偏差；③ `lmbench select_file` 高频调用 `SYS_pselect6`，传统实现逐个检查用户态 `fd_set` 位并二次间接访问 `file_t -> vnode_t`，在 `fd` 规模达 `100–500` 时耗费数千访客指令；④ `lmbench lat_fs` 对 `tmpfs` 小文件创建/覆盖写仍存在可消除的整页 `arch_zero_page` 与单分量相对路径归一化开销，而顺序映射 `tmpfs`/`RO-cache` 大文件在 32 页窗口下仍有进一步合并缺页空间。
- **核心技法实现（`opt1–opt7`，覆盖 `kernel/proc/sched.c`、`kernel/fs/vfs.c`、`kernel/fs/tmpfs.c`、`kernel/syscall/sys_fs.c`、`kernel/syscall/sys_net.c`、`kernel/mm/vmm.c`）**：
  1. **`opt1–opt4`（`0befc31`，`+1.11` 分）——冷热路径 `noinline` 剥离与 EEVDF/RT 精调**：
     - 将 SMP 并发管道拷贝（`pipe_read_user_smp_copy` / `pipe_write_user_smp_copy`）与环回网络 SMP 路径分离为 `noinline` 独立慢路径，彻底消除 `-smp 1` 热路径的寄存器溢出与栈帧膨胀；
     - 合并加权 EEVDF 扫描循环并引入按权重组缓存的除法逆元/结果，长队列扫描按步长插入 RT 抢占检查点，并在 `sched_rearm_timer()` 对临近 RT 截止点执行实时重采样，使 `cyclictest` 四组由 `7.71–7.78` 跃升至 **`7.95–7.96 / 8.00`（达渐近上限 `99.4%`！）**。
  2. **`opt5`（`2577ccf`，`+1.34` 分）——`fd_table_t.vnode_mask` 与 `SYS_pselect6` O(words) 极速快路径**：
     - 在 `fd_table_t` 中随 `open`/`dup`/`close` 维护紧凑位图 `vnode_mask[]`（标记始终就绪的常规文件/目录描述符）；
     - `SYS_pselect6` 检测到目标 `fd_set` 全部落入 `vnode_mask` 时，直接按 64 位机器字执行位与掩码 + **SWAR `popcount`** 统计就绪数并原样回写，**将 `O(nfds)` 逐 fd 查表压缩为 `O(nfds/64)` 机器字运算**！
  3. **`opt6`（`07f71cc`，`+0.31` 分）——`tmpfs` 页首空洞免清零写与 `cwd` 单分量相对路径直达**：
     - `tmpfs_write_user()` 向空洞页首页偏移写入新数据时复用备用页 `spare_pa`，仅清零未覆写尾段而跳过整页 `arch_zero_page()`；
     - `vfs_lookup_parent_mflags()` 为不含 `/` 的单分量相对路径（如 `lmbench lat_fs` 创建/删除当前目录文件）直接命中 `cwd` `dcache` 与挂载标志，配合 `SYS_unlinkat` 省去冗余 `pdir` 路径拷贝。
  4. **`opt7`（`086d88c`，`+0.03` 分）——128 页驻留文件映射顺序预缺页**：
     - 在 `kernel/mm/vmm.c` 中将 `tmpfs MAP_SHARED` 与 `RO-cache` 驻留页的单次缺页顺序预映射上限从 32 页扩展至 **128 页**，进一步减少大文件映射遍历的缺页陷入次数。
- **实测效果（`-smp 1 -icount shift=3`）**：相较前期云端最优单核基线 `727b6b2`（`625.76`），实现 **24/24 全项正收益**：`lmbench` 增至 **`233.28`（`+1.75`）**、`cyclictest` 增至 **`31.81`（`+0.82`）**、`libcbench` 增至 **`126.12`（`+0.13`）**，`iozone` / `iperf` / `netperf` 同步走高，双架构性能总和达 **`628.56`（`+2.80`）**，预估官方云端综合总分 **`2718.56`**。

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
| **双核 `-smp 2` 并发 CoW / `munmap` 时偶发双核死锁（ABBA）** | CPU A 持有 `klock` 发送 `IPI_TLB` 等待 CPU B 确认 TLB Shootdown，而 CPU B 此时恰好在关中断上下文内自旋等待 `klock`，无法响应外部 IPI，形成经典 ABBA 死锁。 | 在 `klock_acquire_slow()`、`klock_acquire_rt()` 与 `smp_tlb_shootdown_other()` 的自旋等待循环内均主动轮询 `cpu->tlb_req` 并立即执行 `arch_tlb_service_shootdown()`（创新五），双核全量含 LTP 零死锁。 |
| **`-smp 2 -icount shift=3` 下双核严重卡顿甚至疑似活锁** | QEMU `-icount` 使用单线程 RR-TCG 轮转调度两个 vCPU，等锁核全速忙等空转耗尽虚拟指令配额，严重饿死持锁核使其无法推进至放锁点。 | 引入 64 次自旋退避阈值 + `g_klock_waiters` 位图 + `arch_klock_wait_rv/la()` 休眠与放锁方按需发送 `IPI_KLOCK` 精准唤醒，配合 RV64 `Zihintpause`，`-smp 2 -icount` 双架构 3m54s–4m45s 稳定通关全部套件。 |
| **引入 SMP 后 `-smp 1 -icount` 微基准出现轻微寄存器溢出回退** | 将 SMP 解锁并发拷贝与多核锁慢路径直接内联至 `vfs.c` / `sys_net.c` 热函数，放大了栈帧与寄存器压力，令单核路径凭空增加访存指令。 | 将 SMP 并发拷贝与慢锁路径以 `noinline` 彻底冷热分离（技法十一 `opt1–opt4`），并叠加 `opt5–opt7` 指令级优化，`-smp 1 -icount` 实现 **24/24 全项反超单核基线（`+2.80` 分）**。 |

---

## 6. 全套双架构三模式实测成绩与可复现验证

### 6.1 `astra-os-smp` 三模式总览与云端等价成绩单（`086d88c` / `opt7`）

测试条件：官方评测镜像（`docker.educg.net/cg/os-contest:20250624`，QEMU 9.2.1，未修改官方 `sdcard-rv.img` / `sdcard-la.img`，零警告、零 panic，正常自动关机 `exit=0`）。同一套双架构内核镜像（`kernel-rv` / `kernel-la`）在三种模式下均完成全量验证：

| 测试模式 | RV64 实测结果 | LA64 实测结果 | 双架构合计与验证结论 |
| --- | --- | --- | --- |
| **`-smp 1 -icount shift=3`**（云端等价口径，`opt7` / 全量含 LTP） | 性能 **`312.7755`**（`+1.4454`），12/12 全胜；LTP `10,627` | 性能 **`315.7803`**（`+1.3504`），12/12 全胜；LTP `10,639` | **24/24 全项超越 `08goodres`**，性能总和 **`628.5558`（`+2.7958`）**，LTP **`21,266`**，预估云端总分 **`2718.56`** |
| **`-smp 2` MTTCG**（真双核并行，全量含 LTP） | `2 CPUs online`，性能 **`313.7640`**（`libcbench-glibc` **`34.61 / +3.19`**），`libctest 217`，LTP `10,642` | `2 CPUs online`，性能 **`327.9451`**（`libcbench-glibc` **`37.52 / +4.83`**），`libctest 217`，LTP `10,653` | 性能总和 **`641.7091`（`+15.95`）**，LTP **`21,295`**，调度切换较单核降 **29%–44%**，0 panic 正常关机 |
| **`-smp 2 -icount shift=3`**（双核确定性时钟） | `2 CPUs online`，全部功能 + 12 项性能套件通过（4m45s） | `2 CPUs online`，全部功能 + 12 项性能套件通过（3m54s） | 0 panic、0 SIGSEGV、`netperf 5/5`、无自旋活锁 |

下表为云端等价口径（`-smp 1 -icount shift=3`，`opt7`）各套件详细得分与 `08goodres`（`727b6b2` 官方云端实测 `2715.76`）对照：

| 评测套件 | Linux 基线 / 理论上限 | RV64 (musl / glibc) | LA64 (musl / glibc) | **AstraOS SMP 实测** | 相对 `08goodres` / 达成度 |
| --- | ---: | :---: | :---: | ---: | ---: |
| 固定基础项（`basic` `408` + `busybox` `216` + `lua` `36`） | `— / 664.00（常规 660）` | `330.00` | `330.00` | **`660.00`** | `basic / lua 满分` |
| `libctest-musl`（`-smp 2` 墙钟 `217/217` ×2 = `434`；`-icount` 下 `clocale_mbfuncs` 超时） | `— / 434.00` | `215`（墙钟 `217`） | `215`（墙钟 `217`） | **`430.00`** | `墙钟 100% 满分` |
| `lmbench`（36/36 全通过） | `144.00 / 288.00` | `58.13` / `58.60` | `58.71` / `57.83` | **`233.28`** | **`+1.75`（81.0%）** |
| `iozone`（20/20 全通过） | `80.00 / 160.00` | `38.00` / `38.39` | `38.54` / `38.69` | **`153.62`** | **`+0.05`（96.0%）** |
| `libcbench`（27/27 全通过） | `108.00 / 216.00` | `30.55` / `31.44` | `31.41` / `32.71` | **`126.12`** | **`+0.13`（58.4%）** |
| `iperf`（6/6 全通过） | `24.00 / 48.00` | `11.42` / `11.42` | `11.47` / `11.48` | **`45.79`** | **`+0.03`（95.4%）** |
| `netperf`（5/5 全通过） | `20.00 / 40.00` | `9.46` / `9.45` | `9.51` / `9.52` | **`37.94`** | **`+0.01`（94.8%）** |
| `cyclictest`（4/4 全通过） | `16.00 / 32.00` | `7.95` / `7.95` | `7.96` / `7.95` | **`31.81`** | **`+0.82`（99.4%）** |
| **6 项性能评测小计（24/24 全胜）** | **`392.00 / 784.00`** | **`312.78`** | **`315.78`** | **`628.56`** | **`+2.80`（80.2%）** |
| **非 LTP 合计** | `—` | — | — | **`1718.56`** | `超 Linux 基线 +236.56` |
| `ltp`（全量回归 RV64 `10,627` / LA64 `10,639`，合计 `21,266`） | `— / 1000.00（封顶）` | `10,627` | `10,639` | **`1000.00`** | `满分封顶` |
| **预估官方云端综合总分（Rank Score）** | `—` | ✅ `exit=0` | ✅ `exit=0` | **`2718.56`** | **`较 727b6b2 +2.80`** |

> **计分口径说明**：官方性能评测中，单项达标（持平官方 Linux 基线）计 `1.00` 分，优于基线按 `2 - ratio` 逼近理论渐近上限 `2.00` 分（6 项合计 392 项，基线 `392.00`，数学极限 `784.00`）。

### 6.2 阶段性能演进验证（单核基座 → 真双核 SMP 演进链）

| 演进里程碑（Git Commit） | 核心技术增量 | 评测环境口径 | 6 项性能小计 | LTP 计分子项 | 综合总分（实测/预估） |
| --- | --- | :---: | ---: | :---: | ---: |
| `8c8bd2a`（首轮六大技法） | TCG 隔离 + 容错 `uaccess` + ASID + RO 缓存 + LIFO + 直达 EXT4 + PM QoS C0 | 云端墙钟 | `~594` | `19,163` | `2664.48`（实测） |
| `409d0d4`（LTP 封顶 + SoftMMU 纠偏） | 活性感知看门狗 + LA64 `invtlb 0x5`/`tlbrd` + 32 页预缺页 + 64 KiB DMA + 2 MiB 步幅 | 云端墙钟 | `~602` | `21,244`（封顶） | `2696.44`（实测） |
| `5e10c68`（云端差距全面重构） | 叶子汇编快路径 + 双级位图/512 桶 WQ/24 ms 切片/`NO_HZ_FULL` + 单趟 CoW + 混合 Halt-Poll + 监听让渡 | 云端 `-icount shift=3` | `605.53` | `21,186`（封顶） | `2695.53`（实测） |
| `727b6b2`（零拷贝 + ISA 加速 + O(1) `tmpfs`） | CoW 借页零拷贝 + RV64 `Zicboz`/`Sstc` + LA64 `LASX` + ELF RW 按需分页 + O(1) `tmpfs` / `in_dcache` | 云端 `-icount shift=3` | `625.76` | `20,916`（封顶） | `2715.76`（实测基线） |
| `0befc31`（真双核 SMP + `opt1–opt4`） | 双架构真双核 SMP（OpenSBI HSM / IOCSR、Per-CPU、`klock`+`IPI_KLOCK`、TLB Shootdown）+ 冷热分离 + EEVDF/RT 精调 | `-smp 1 -icount shift=3` | `626.87`（`+1.11`） | 封顶 | `2716.87`（预估） |
| `2577ccf`（`opt5`） | `fd_table_t.vnode_mask` + SWAR `popcount` 构建 `SYS_pselect6` O(words) 极速快路径 | `-smp 1 -icount shift=3` | `628.22`（`+2.46`） | 封顶 | `2718.22`（预估） |
| `07f71cc`（`opt6` 全 4 路回归） | `tmpfs` 页首空洞免清零写 + `cwd` 单分量 dcache 直达 + `unlinkat` 免 `pdir` 拷贝 | `-smp 1 -icount` / `-smp 2` MTTCG | `628.51` / **`641.71`** | `21,266` / **`21,295`** | `2718.51`（预估） |
| **`086d88c`（`opt7`）** | **128 页驻留文件映射顺序预缺页（`tmpfs MAP_SHARED` / `RO-cache`）** | **`-smp 1 -icount shift=3`** | **`628.56`（`+2.80`）** | **`21,266`（封顶）** | **`2718.56`（预估）** |

> **口径说明**：自启用与云端一致的 `-icount shift=3` 后，本地校准与官方云端平台具有极高一致性（单核基线 `727b6b2` 误差仅 `0.65` 分，其中 5 个套件误差 `< 0.01` 分）；真双核 `-smp 2` MTTCG 则客观反映了双核真并行带来的吞吐与多核并发加速收益。

### 6.3 可复现开发环境与离线构建

本项目完全适配官方评测容器 `docker.educg.net/cg/os-contest:20250624`，断网离线执行 `make -j8 all` 约 2 秒即可零警告生成根目录双架构 ELF64 内核 `kernel-rv` 与 `kernel-la`（支持同一镜像直接以 `-smp 2` 真双核或 `-smp 1 -icount shift=3` 云端等价模式启动）：

- **编译工具链**：`riscv64-linux-gnu-gcc 11.4.0`（或 13.3.0）、`loongarch64-linux-gnu-gcc 13.2.0`、GNU Make、GNU Binutils
- **运行平台**：QEMU 9.2.1（`qemu-system-riscv64`、`qemu-system-loongarch64`，支持 `-smp 1` 与 `-smp 2`）
- **离线构建校验与详细报告**：参见 [docs/results/build-verify.txt](results/build-verify.txt) 与 [docs/results/README.md](results/README.md)
