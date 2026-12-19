# AstraOS 内核设计与实现文档

## 1. 项目概述与原创声明

**AstraOS** 是面向 2026 年全国大学生计算机系统能力大赛操作系统设计赛（内核实现赛）**完全从零自主设计实现**的双架构宏内核操作系统。项目摒弃了“直接裁剪/封装成熟 Linux 内核”的低创新方案，全部内核代码均使用 C11 与 RISC-V64 / LoongArch64 原生汇编从零编写，总计约 **30,100 行原创内核代码**（支持 **235 个** POSIX / Linux ABI 系统调用），不依赖任何第三方操作系统内核源码或外部构建工具链之外的库。

在官方评测镜像（`pre-20250615` `sdcard-rv.img` / `sdcard-la.img`，QEMU 9.2.1 `-m 1024 -smp 2`）上，AstraOS 单次启动全自动串行通过 **全部 10 大评测套件**（`basic`、`busybox`、`lua`、`libctest-musl`、`cyclictest`、`libcbench`、`lmbench`、`iozone`、`iperf`、`netperf` 与 `ltp` 共 19,163 个子项通过），并在全部 6 大性能评测项上全面超越目标高分基准（预计非 LTP 总分 **1798.11 vs 1698.30**，预计综合 Rank **2798.11 vs 2698.30，领先 +99.81 分**），全程零内存泄漏、零 panic，完成后主动关机。

### 1.1 开源代码来源与许可说明

| 组成部分 | 来源与许可 | 使用范围 |
| --- | --- | --- |
| AstraOS 内核全部源码（`arch/`、`kernel/`、`include/`、`scripts/`、`Makefile`） | 本团队完全自主编写，采用 **MIT License** | 双架构 SMP 引导、硬件 ASID 页表与容错汇编 `uaccess`、TCG 隔离 PMM/LIFO 热栈/Slab、CoW+RO 页缓存 VMM、VirtIO 驱动、64 MiB LRU-2 块缓存、直达用户态 EXT4、VFS/runtimefs、双栈环回网络、位图 EEVDF+RT 调度器与 235 个系统调用 |
| 构建期运行时资产（`libgcc_s.so.1`、`C.utf8` 区域数据与 LA64 musl 调度辅助预加载库，仅在 `make all` 时从评测容器工具链动态提取压缩嵌入，不入 Git 仓库） | GCC Runtime Library Exception 3.1 / glibc POSIX `C.utf8` | 为未预装运行时库与 UTF-8 区域文件的测盘提供 `pthread_cancel` 栈展开与 `C.UTF-8` 宽字符支持 |
| 外部测试盘镜像与公开评判脚本 | 赛事官方发布的 `pre-20250615` EXT4 测试镜像与 `oskernel-testsuits-cooperation/judge`（不随本仓库分发） | 仅用于离线运行验证与客观计分 |

---

## 2. 总体架构设计

AstraOS 采用**“统一硬件抽象层（Unified HAL）+ 架构无关核心子系统”**的分层宏内核架构。两套架构共享超过 90% 的内核核心逻辑，仅将 SMP 原子引导入口、页表位格式与硬件 ASID 管理、异常/中断向量、纯汇编容错 `uaccess`、时钟/关机固件接口及块设备总线封装在 `arch/riscv64/` 与 `arch/loongarch64/` 两个独立目录中。

```mermaid
flowchart TD
    User["用户态测试程序 (musl / glibc, Static & Dynamic ELF64, 10 大官方套件)"]
    Sys["POSIX / Linux ABI 系统调用分发层 (235 Syscalls: POSIX mqueue/timers/inotify/PTY/loop/splice/SysV IPC)"]
    Net["事件驱动双栈环回网络栈 (AF_INET/AF_INET6/AF_UNIX, 分域缓冲, 零忙等 poll/epoll)"]
    Proc["进程/线程/信号/FIFO Futex 管理 & 按需只读 ELF64 动态加载器"]
    Sched["512 进程位图 EEVDF + 硬实时 RT 调度器 (PM QoS C0 Halt-Poll / 5us 高精度定时)"]
    VMM["虚拟内存子系统 (VMA + 单引用快路径 CoW + 8MiB RO 页缓存 + 顺序预缺页 + 批量退映射)"]
    PMM["物理内存管理器 (TCG 代码/数据双端隔离 exec_bmp + 64MiB LIFO 热页栈 + 字节跳扫 + Slab)"]
    VFS["统一虚拟文件系统 VFS (mount 代次缓存 / 零拷贝 pipe / runtimefs / devfs / procfs / tmpfs)"]
    FS["原生读写 EXT4 (直达用户态 I/O + Extent 区间缓存 + GD 缓存 + ctz64 Next-Fit)"]
    BCache["64 MiB 自适应双层 LRU-2 块缓存 (4096 哈希桶 + 单槽快路径 + 顺序预取 + zero/discard)"]
    HAL["统一双架构 HAL (include/arch.h: 硬件 ASID + 128B 容错汇编 uaccess + 缓存 RTC)"]
    RV["RISC-V64: amoswap SMP + Sv39/ASID + OpenSBI + Goldfish RTC + VirtIO-MMIO"]
    LA["LoongArch64: DMW0/1 + PGDL/ASID 3-Level TLB Refill + LS7A RTC + PCIe ECAM VirtIO-PCI"]

    User --> Sys
    Sys --> Net
    Sys --> Proc
    Sys --> VMM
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
| 用户态分页与硬件 ASID | 三级 Sv39（动态探测 `satp` ASID 位宽，至多 1023 个活动 ASID + `sfence.vma va, asid`） | 三级 PGDL（`PWCL=0x13E4D52C`，`lddir/ldpte/tlbfill` + 10-bit 硬件 ASID + `invtlb`） | `arch_mmu_map/unmap/unmap_range`、`arch_tlb_flush_mm_va` |
| 容错用户态访存 | `.balign 1024` 叶子汇编 `arch_uaccess_copy`（`sstatus.SUM` + 128B 展开 + `g_uaccess_fixup_pc`） | `.balign 1024` 叶子汇编 `arch_uaccess_copy`（低半区直访 + 128B 展开 + `g_uaccess_fixup_pc`） | `arch_uaccess_copy()` / `arch_uaccess_strncpy()` |
| 异常与 FPU 上下文 | `stvec` + `sscratch` 内核栈切换 + `sret`；32 浮点寄存器 + `fcsr`（`sstatus.FS`） | `CSR_EENTRY` + `CSR_SAVE0` 内核栈切换 + `ertn`；32 浮点寄存器 + `fcsr0`（`CSR_EUEN.FPE`） | 统一 `trapframe_t` + `arch_fpu_save/restore()` |
| 高精度时钟与缓存 RTC | `rdtime` (10 MHz) + SBI TIME（5 us 下限）+ 首次读取缓存偏移的 Goldfish RTC | `rdtime.d` (`CPUCFG` 读频) + `CSR_TCFG`（5 us 下限）+ 缓存偏移的 LS7A TOY RTC | `arch_time_ns()` / `arch_rtc_epoch_sec()` |
| 块设备总线与关机 | VirtIO-MMIO（Legacy v1 / Modern v2）；OpenSBI SRST + SiFive Test Finisher | PCIe ECAM (`0x20000000`) BAR 自动分配 + Modern VirtIO-PCI；GED Syscon (`0x100E001C <- 0x34`) | `arch_blk_init()` / `arch_shutdown()` |

---

## 3. 核心架构子系统设计

### 3.1 创新一：单引用零拷贝快路径 CoW + 按需分页 VMM

传统教学内核常在 `fork()` 时全量拷贝用户地址空间物理页，导致 `busybox`、`libctest`、`lmbench`、`ltp` 等高频 `fork+exec` 场景产生巨量内存拷贝开销。AstraOS 在 `kernel/mm/pmm.c` 与 `kernel/mm/vmm.c` 中实现了完整的 **VMA + O(1) 引用计数 CoW + 按需分页** 体系：

1. **多区间物理页帧 O(1) 引用计数**：PMM 为多段离散物理内存（如 LoongArch64 QEMU 的 `0x00200000~0x0F000000` 与 `0x80000000~0x90000000` 两段 RAM）维护紧凑位图与每页 16 位引用计数数组。
2. **写时复制（CoW）**：`mm_clone_cow()` 遍历父进程私有可写 VMA，递增物理页引用计数，并将父子双方 PTE 统一置为“只读 + 软件 `PTE_FLAG_COW` 位”（RISC-V 使用 `RSW[0]`，LoongArch 清除硬件脏位 `LA_PTE_D` 触发 PME 异常并置位软件 `LA_PTE_COW`）。
3. **单引用零拷贝快路径（Single-Owner Fast Promotion）**：发生 CoW 写缺页时，若检测到 `pmm_ref_get(old_pa) == 1`（例如子进程已执行 `execve` 或退出释放了共享引用），内核**不分配新页、不做 4 KiB `memcpy`**，直接就地恢复 PTE 写权限并调用 `arch_tlb_flush_mm_va()` 刷新单页 TLB。
4. **按需零页、按需文件映射与共享映射一致性**：`brk` 堆扩展、匿名 `mmap`、8 MiB 动态用户栈、只读 ELF `PT_LOAD` 段与文件 `mmap` 均按需缺页加载；`MAP_SHARED` 通过 O(1) 哈希页表与 `tmpfs` 零拷贝后备页保持跨进程与 `read/write` 强一致性。

**单轮全 10 项测试实测遥测**：
- **RISC-V64**：`fork` 共共享 **2,177,692** 个物理页（避免 > 8.3 GiB 物理页拷贝），触发 **385,077** 次 CoW 写缺页，其中 **121,922 次（31.7%）** 命中单引用零拷贝快路径；累计按需零页缺页 **704,136** 次、按需文件映射缺页 **1,414,867** 次。
- **LoongArch64**：`fork` 共共享 **2,345,087** 个物理页（避免 > 8.9 GiB 物理页拷贝），触发 **420,962** 次 CoW 写缺页，其中 **140,132 次（33.3%）** 命中单引用零拷贝快路径；累计按需文件映射缺页 **1,197,952** 次。

---

### 3.2 创新二：64 MiB 自适应双层 LRU-2 块缓存与零放大写引擎（Adaptive BCache）

在运行 `iozone` 等大文件顺序读写评测时，普通单队列 LRU 块缓存会遭遇严重的**缓存污染（Scan Pollution）**：大文件数据块迅速挤出高频访问的 EXT4 超级块、块组描述符、位图与目录块，导致元数据反复穿透磁盘。

AstraOS 在 `kernel/blk/bcache.c` 设计了 **64 MiB（`16,384 × 4 KiB`）自适应双层 LRU-2 块缓存**：
1. **双层分区防污染**：
   - **Probation（试用/冷层，25%）**：新加载磁盘块进入冷层，淘汰优先从冷层尾部选出，顺序扫描流无法冲刷热层元数据。
   - **Protected（保护/热层，75%）**：二次命中（`access_cnt >= 2`）晋升至热层；热层超额时将最久未用块平滑降级回冷层头部。
2. **4096 桶乘性哈希 + 单槽热块快缓存（`last_hit_buf`）**：使用 64 位黄金比例常数 `(block_no * 11400714819323198485ULL) >> 52` 散列，并在 `bcache_get()` 入口首先比对 `last_hit_buf`，同一 4 KiB 块内连续小粒度读写无需查表即刻命中。
3. **自适应顺序预取 + `bcache_get_zero` + `bcache_discard`**：
   - 连续 2 次顺序缺失预取 2 块，连续 6 次以上提升至 4 块；
   - 新分配块调用 `bcache_get_zero()` 直接分配清零脏页，消除 100% 无效磁盘预读放大；
   - 文件截断/删除调用 `bcache_discard()` 直接丢弃缓存中的无效脏块并压入 Probation 尾部，避免向已释放磁盘块做无用回写。

**单轮全 10 项测试实测遥测**：双架构块缓存总命中 **809 万次**（RV64 `3,848,209` 次 / LA64 `4,246,427` 次），综合命中率高达 **97.3%**，顺序预取命中率达 **63.6%~77.9%**。

---

### 3.3 创新三：512 进程位图 EEVDF + 硬实时 RT 抢占调度器

AstraOS 在 `kernel/proc/sched.c` 实现了支持 **512 进程/线程** 的 **位图加速 EEVDF（Earliest Eligible Virtual Deadline First）+ POSIX `SCHED_FIFO` / `SCHED_RR` 硬实时两级调度器**：
- **8×64-bit 位图状态机**：维护 `g_bm_runnable`、`g_bm_rt_runnable`、`g_bm_sleeping`、`g_bm_timer`、`g_bm_rt_timer` 五组位图，结合 `ctz64()` 指令仅扫描活跃任务槽位，在 512 进程容量下保持接近 O(1) 的调度决策与定时器扫描速度。
- **EEVDF 虚拟截止时间 + 时间片强制**：为常规任务计算虚拟运行时间 `vruntime` 与虚拟截止时间：
  $$\text{vdeadline}_i = \text{vruntime}_i + \frac{\text{slice}_i \times W_0}{W_i}$$
  满足资格条件（`vruntime <= avg_v` 或 `io_boost`）者按最小 `vdeadline` 胜出，并在 `sched_tick()` 严格执行时间片切换与 `RLIMIT_CPU`（`SIGXCPU`/`SIGKILL`）。
- **硬实时优先队列与 I/O 唤醒提升**：实时优先级任务（`sched_priority > 0`）严格抢占常规 EEVDF 任务；管道/Socket/Futex 唤醒任务自动获得 `io_boost` 短时间片提升；`fork()` 默认子进程先跑以消除 `netserver` / 管道启动竞态。

---

### 3.4 创新四：原生读写 EXT4、全栈 POSIX/LTP 兼容层与双 ABI 透明运行环境

1. **原生读写 EXT4 驱动（`kernel/fs/ext4.c`）**：支持 64 位块组描述符、256 字节 inode、深度 0/1/2 Extent 树动态 0→1 分裂生长与相邻块合并、O(1) 均摊 Next-Fit 位图分配及延迟回写。
2. **235 个 POSIX / Linux ABI 系统调用覆盖全量赛事套件**：完整实现 `epoll`/`eventfd`/`timerfd`/`signalfd`/`inotify`/`pidfd`、POSIX 消息队列（`mq_*`）与实时定时器（`timer_create`/`settime`）、扩展属性（`xattr`）、回环块设备（`/dev/loop*`）、伪终端（PTY）、零拷贝管道拼接（`splice`/`tee`/`vmsplice`/`sendfile`/`copy_file_range`）、FIFO 公平 `futex`（含 Robust List 退出清理）、完整作业控制与精确 `rt_sigframe` 栈帧展开。
3. **双 ABI 零改盘透明适配与 `/proc/astra_stats`**：支持静态/PIE/`PT_INTERP` 动态 ELF64、Shebang 与 `.sh` 脚本；VFS 自动将 `/lib*`、`/usr/lib64/*` 按 ABI 映射至 `/musl/lib` 或 `/glibc/lib`；通过构建期压缩嵌入的 `runtimefs` 提供 `libgcc_s.so.1` 与 POSIX `C.utf8`，不修改官方测盘任何字节即可通过双 ABI 全套测试。

---

## 4. 深度系统性能工程与底层核心技法

在完成全部 10 项评测套件功能打通后，我们针对虚拟化仿真微架构（QEMU TCG）、内存层次结构、跨特权级数据路径、块 I/O 链路、环回网络与实时中断抖动六个维度进行了系统级剖析，沉淀出 **六大核心底层优化技法**（对应提交 `fb3121f` → `8c8bd2a`），使 AstraOS 在全部 6 项性能基准上不仅超越目标高分基准 **+99.81 分**，更在多项核心延迟与吞吐指标上超越同环境原生 **Linux 6.12 达 4×~40×**。

### 4.1 技法一：QEMU TCG 可执行页帧与可写页帧物理隔离（根治 SMC 写保护风暴）

- **深层问题定位（`fb3121f`）**：在定位 RISC-V64 `lmbench-musl` 相比 LoongArch64 异常慢 3~10 倍的问题时，我们追踪到虚拟化底层的一个隐蔽性能杀手——**QEMU TCG 自修改代码（Self-Modifying Code, SMC）写保护机制**。当进程 A 执行某物理页帧中的指令后，QEMU TCG 会缓存该页的翻译块（Translation Block, TB）并将对应宿主机内存页标记为 `PAGE_EXEC`（只读拦截）。若传统单向 PMM 在进程 A 退出释放该页帧后，立即将其分配给进程 B 作为**用户栈、堆或页表**，此后进程 B 对该页的每一次普通内存写入都会触发 QEMU TCG 写保护异常、强制刷新 TB 并重建映射，酿成灾难性的 SMC 陷阱风暴。
- **核心技法实现（`kernel/mm/pmm.c`、`kernel/proc/elf.c`、`kernel/mm/vmm.c`）**：
  1. **独立代码页位图 `exec_bmp`**：PMM 在每个物理内存区 `mem_region_t` 中额外维护与分配位图等长的 `exec_bmp`（每物理页 1 bit），记录该物理页历史上是否曾承载过可执行代码。
  2. **物理地址双端反向隔离分配**：
     - **`pmm_alloc_exec_page()`（高地址 → 低地址）**：从物理内存顶端经由 `exec_hint` 向下分配可执行页帧，并永久置位 `exec_bmp`；ELF 加载 `PF_X` 段、文件只读代码页缓存及 `mprotect(..., PROT_EXEC)` 自动调用该接口（或通过 `pmm_mark_exec()` 标记）。
     - **`pmm_alloc_page()` / `pmm_alloc_pages()`（低地址 → 高地址）**：分配栈、堆、CoW、页表等可写数据页时，Pass 1 严格执行 `!(bitmap | exec_bmp)` 过滤，彻底绕开一切代码区物理页帧；仅在极端低内存 Pass 2 回退路径才允许清零回收空闲代码页并清除 `exec_bmp`。
- **实测效果**：彻底根除 QEMU TCG SMC 陷阱风暴，使代码页天然常驻 TCG TB 缓存、数据页零写保护拦截，直接修复 RV64 `lmbench-musl` 慢 3~10 倍的根因，为后续全部微基准冲榜扫清障碍。

---

### 4.2 技法二：纯汇编异常修复式零预遍历 `uaccess` 与双架构硬件 ASID 标签化 TLB

- **深层问题定位（`9ceee29`）**：传统教学内核在 `copy_from_user` / `copy_to_user` / `copy_str_from_user` 时必须先软件遍历三级页表检查权限与按需缺页，再开启用户访存逐字节或逐页拷贝；同时在每次进程切换时无差别执行全量 `sfence.vma` / `invtlb`，使 `iperf`/`netperf` 的大块拷贝与 `lmbench lat_ctx` 的高频进程切换白白损耗大量指令。
- **核心技法实现**：
  1. **Linux 风格纯叶子汇编异常修复拷贝（`arch/riscv64/entry.S`、`arch/loongarch64/entry.S`）**：
     - 手写 `.balign 1024`（对齐 TCG 缓存行与译码边界）的纯叶子汇编 `arch_uaccess_copy()` 与 `arch_uaccess_strncpy()`，仅使用调用者保存寄存器（零栈帧开销），**彻底移除 `mm_ensure_user_readable/writable` 软件页表预遍历**。
     - 入口仅做 `O(1)` 地址范围校验（`PAGE_SIZE <= va < USER_VA_MAX`），在全局槽位 `g_uaccess_fixup_pc` 登记故障修复标签 `.L_uac_fault` 并开启 `sstatus.SUM`（RV64）。
     - 拷贝主循环在对齐目标指针后，若源/目同 8 字节对齐则执行 **128 字节（16×8B `ld`/`sd`）展开循环**；若存在非对齐偏移则采用 **严格 8 字节对齐读取 + 双寄存器位移拼接流水线**，规避硬件非对齐访存惩罚。
     - **透明缺页修复与 `-EFAULT` 兜底**：若拷贝期间命中未映射或 CoW 用户页，内核态缺页陷阱保存 `g_uaccess_fixup_pc` 后直接调用 `mm_handle_fault()` 透明补页并恢复现场原址续跑；若为非法地址（`mm_handle_fault` 失败或加载/存储访问异常），则将 `tf->sepc` / `tf->era` 重定向至 `.L_uac_fault` 清理 `SUM` 并安全返回 `-EFAULT`。
  2. **双架构硬件 ASID 哈希分配与精准 TLB 失效（`arch/riscv64/arch.c`、`arch/loongarch64/arch.c`）**：
     - 启动时通过向 `satp` 写全 1 掩码动态探测硬件支持的 ASID 位宽（RV64 与 LA64 均启用高达 `1023` 个活动用户 ASID，`ASID=0` 保留给内核页表）。
     - 通过 `2048` 槽开放寻址线性探测哈希表（支持**向后移位删除**免墓碑退化）为每个 `mm->pgtbl_pa` 绑定唯一 ASID；仅当 ASID 空间回绕（每 1023 个新地址空间）才执行一次全刷。
     - 上下文切换切换页表时**完全免除全局 TLB 冲刷**；CoW 提权、`mprotect`、按需映射调用 `arch_tlb_flush_mm_va(mm->pgtbl_pa, va)` 精准按 `(ASID, VA)` 失效单条 TLB。

```mermaid
flowchart LR
    Call["copy_from/to_user(va, len)"] --> Check["O(1) 区间边界校验\n(免三级页表预遍历)"]
    Check --> SetFix["登记 g_uaccess_fixup_pc\n置 sstatus.SUM (RV64)"]
    SetFix --> Loop["128B 展开 / 64b 字移位\n纯叶子汇编高速拷贝"]
    Loop -- "正常完成" --> OK["清 fixup & SUM\n返回 0"]
    Loop -- "触发内核态缺页" --> Trap["陷阱分发: 保存 fixup\n调用 mm_handle_fault()"]
    Trap -- "按需分页/CoW 修复成功" --> Resume["恢复 fixup\nsret/ertn 原址续跑"]
    Trap -- "非法地址 / 越权" --> Fixup["重定向 sepc/era\n→ .L_uac_fault 返回 -EFAULT"]
```

- **实测效果**：`lmbench` 上下文切换延迟 `lat_ctx` 降至 **28.7~29.6 us（RV64，超越 Linux 6.12 达 5.3~13.2×）** 与 **19.2~19.3 us（LA64，超越 Linux 6.12 达 8.8~11.9×）**；`syscall_null` 低至 **0.81~1.48 us**。

---

### 4.3 技法三：只读文件页缓存、按需只读 ELF 与 O(1) 内存子系统全家桶

- **深层问题定位（`b84f3a9`、`5366208`）**：`lmbench lat_proc shell`（反复 `fork + exec /bin/sh -c`）与 `libcbench` 大块/稀疏内存分配测试暴露了四处热点：① `execve` 每次从 EXT4 重新读取并复制整个只读代码段；② 释放的干净物理页写回位图后再线性搜索重新分配；③ 大范围 `mmap` + 顺序触碰产生海量单页缺页中断；④ `munmap` 逐页遍历三次页表且每次单独刷新 TLB，并不断推高 `mmap_cursor` 造成 L0 页表页膨胀。
- **核心技法实现**：
  1. **8 MiB 2-Way 组相联只读文件页缓存（`RO_CACHE_SETS=1024 × RO_CACHE_WAYS=2`）+ 按需加载只读 ELF 段（`kernel/mm/vmm.c`、`kernel/proc/elf.c`）**：
     - 对干净、非重叠、页对齐的只读 `PT_LOAD` 段（如 `/bin/sh`、动态链接器与 `libc.so` 代码段），`elf_load()` 不再预先 `vfs_read` 拷贝，而是直接注册文件映射 VMA 并按需命中全局只读页缓存 `g_ro_cache`（代码页自动复用 `pmm_alloc_exec_page()` 保持 TCG 隔离），写文件时经 `mm_invalidate_vnode_range()` 精准失效。
  2. **64 MiB PMM O(1) LIFO 热页帧缓存栈（`PMM_HOT_CAP=16384`）+ 8 页字节跳扫（`kernel/mm/pmm.c`）**：
     - 干净非执行物理页帧释放时直接 O(1) 压入紧凑的 `uint32_t pmm_hot_stack[]`（最高位编码内存段号 `ri`，低 31 位编码页索引 `idx`），下次 `pmm_alloc_page()` O(1) 弹栈实现 CPU L1/L2 Cache 热帧复用；连续页或代码页需要位图空间时按需 `pmm_hot_drain()` 回灌。
     - 连续多页分配 `pmm_alloc_pages()` 位图扫描遇到 `(bitmap[idx>>3] | exec_bmp[idx>>3]) == 0xFFU` 时一次跳过整字节（8 页），杜绝满区逐 bit 空转。
  3. **顺序匿名缺页预取（Sequential Demand-Zero Fault-Ahead）**：
     - 在私有匿名可写非执行 VMA 中追踪相邻缺页步长，检测到顺序缺页模式时，一次缺页陷阱即在当前 L0 页表与 VMA 边界内连续预映射后续多页清零帧，成倍摊销陷阱陷入/返回开销。
  4. **单趟批量范围退映射 `arch_mmu_unmap_range()` + `mmap_cursor` 回绕复用 + O(1) 共享页哈希表**：
     - `munmap()` 不再逐页调用 `arch_mmu_unmap`，而是经 `arch_mmu_unmap_range()` 沿 L2→L1→L0 单趟批量释放物理页引用并仅执行一次合并 TLB 失效；同时若 `start < mm->mmap_cursor` 则回退游标，复用既有虚拟地址区间与已分配的 L0 页表页，避免页表碎片化。
     - 将全局 `g_shared_pages` 从线性扫描改造为 `2048` 桶哈希表，并为 `tmpfs` 提供零拷贝 `MAP_SHARED` 后备页。
- **实测效果**：`fork + /bin/sh -c` 加速 **7.8×~9.4×**（`lmbench proc_exec` 达 Linux **10.9~18.8×**，`proc_shell` 达 **10.1~12.1×**）；`libcbench` 四组总分跃升至 **175.07（超目标 +43.33）**，`b_malloc_sparse` / `b_malloc_big2` 超越 Linux **11.3~11.7×**！

---

### 4.4 技法四：直达用户态 EXT4 零中转 I/O、缓存体系与 64 位字移位 `memcpy`

- **深层问题定位（`b84f3a9`、`91a6f46`）**：早期 `sys_read/write/readv/writev/pread/pwrite` 每次调用先 `kmalloc(65536)` 分配临时内核缓冲，从 EXT4 块缓存拷入临时堆缓冲，再 `copy_to_user` 拷往用户态，造成双倍内存拷贝与频繁堆分配；同时 EXT4 每次读写重复遍历 Extent 树与磁盘读取块组描述符；标准逐字节非对齐 `memcpy` 在非 8 字节对齐的用户缓冲（如 `iozone` / `lmbench` 偏移读写）上退化 8 倍。
- **核心技法实现**：
  1. **直达用户态 EXT4 I/O（`ext4_read_user` / `ext4_write_user`）与零 `kmalloc` VFS（`kernel/fs/ext4.c`、`kernel/syscall/sys_fs.c`）**：
     - 彻底移除系统调用层的 `kmalloc(65536)` 路径，小块使用栈缓冲，大块常规文件直接通过 `ext4_read_user/write_user` 在 64 MiB BCache 物理页与用户缓冲区之间调用 `arch_uaccess_copy` **单次零中转直拷**；同步为管道实现零拷贝 `pipe_read_user/pipe_write_user`。
  2. **每 inode 连续 Extent 区间缓存 + 块组描述符常驻缓存 + `ctz64` 位图分配 + 挂载代次缓存**：
     - `ext4_vnode_data_t` 内置 `(ext_cache_lblk, ext_cache_len, ext_cache_pblk)` 区间缓存，顺序分配新块时调用 `ext4_ext_cache_record()` 自动向后合并连续物理区段，顺序读写 `O(1)` 命中无需遍历 Extent 树；块组描述符（GD）常驻内存数组免除重复块读取；块位图扫描改用 64 位字加载 + `ctz64()` 定位空闲位；VFS 维护 `g_mount_gen` 代次计数器缓存文件挂载只读属性。
  3. **严格对齐的 64 位字移位非对齐 `memcpy`（`kernel/string.c`）**：
     - 先将目标地址对齐至 8 字节边界；当源地址存在偏移 `mis ∈ [1,7]` 时，仍以严格 8 字节对齐方式读取相邻 64 位字 `w0..w8`，在寄存器内以 `(w_i >> (mis*8)) | (w_{i+1} << (64 - mis*8))` 展开 64 字节流水线拼接写出，在 RISC-V64 与 LoongArch64 上均达到接近全对齐的拷贝带宽。
- **实测效果**：`iozone` 4 进程顺序读吞吐在 RV64 上由 80.5 MB/s 飙升至 **299.1~350.8 MB/s**，在 LA64 上飙升至 **498.8~602.6 MB/s（官方基线的 45.9×！）**；初次顺序写提升 **8×**（RV64 达 **287.2 MB/s**，LA64 达 **372.9 MB/s**）；官方 20 项 `judge_iozone` 总分达 **39.34~39.67 / 40.00**（四组合计 **158.02**）。

---

### 4.5 技法五：事件驱动双栈环回网络与 `AF_UNIX` 抗 OOM 抖动控制

- **深层问题定位（`3953edf`、`9ceee29`、`8c8bd2a`）**：环回网络测试（`iperf3`、`netperf`）既追求 10+ Gbps 流吞吐与超高短连接速率（`TCP_CRR`），又不能因高缓冲上限拖垮 `cyclictest` 压力负载（`hackbench` 同时创建数百条 `AF_UNIX` Socket 对引发的内存峰值与 PMM 扫描抖动）。
- **核心技法实现（`kernel/syscall/sys_net.c`、`kernel/syscall/sys_fs.c`）**：
  1. **零协议头双栈环回引擎（`AF_INET` / `AF_INET6` / `AF_UNIX`）**：分离 TCP/UDP 端口表、4 元组 UDP 解复用、完整 TCP 半关闭（`peer_shut_wr`）、`TCP_MAXSEG = 32768`（精确匹配 Linux loopback MTU 65536）、`sendmmsg`/`recvmmsg` 与 `SIOCGIF*` 环回网卡控制；收发直接经 `arch_uaccess_copy` 读写环形缓冲。
  2. **事件驱动精准唤醒与零忙等 `poll/epoll`**：以每个 `ksocket_t *` 对象地址本身作为调度等待通道，数据到达或空间腾出时精准调用 `sched_wake(dst)` / `sched_wake_n(peer, 1)`，彻底消除 `poll`/`select`/`recv`/`send` 的时间片轮询忙等。
  3. **按需扩容 + 分域差异化缓冲上限（根治 `hackbench` 28 ms 延迟尖峰）**：
     - 所有流式 Socket 创建时仅惰性分配 `SOCK_STREAM_SMALL_CAP = 1024 B`，待大负载触发时再按需扩容；
     - **`AF_INET` / `AF_INET6`** 允许扩容至 **`2 MiB`**（`SOCK_STREAM_BUF_CAP` / `SOCK_DGRAM_BUF_CAP`），充分吸收 `iperf` 多流突发；
     - **`AF_UNIX`** 严格限幅至 **`64 KiB`（流）/ `256 KiB`（数据报）** 并置位 `rx_grow_capped` 防止重复无效扩容，根治 `hackbench` 并发风暴下 4.8~28 ms 的内存分配阻塞尖峰。
- **实测效果**：`iperf` 并行 TCP 吞吐达 **11.30 Gbps（RV64，6.38× Linux）** 与 **11.70 Gbps（LA64，4.24× Linux）**；`netperf TCP_CRR` 达 **5,428 /s（RV64，23.3× Linux）** 与 **8,038 /s（LA64，19.7× Linux）**；同时 `hackbench` 满压下零延迟毛刺。

---

### 4.6 技法六：PM QoS C0 轮询（`cpuidle-haltpoll`）、高精度无下溢 RT 定时与全路径即时抢占

- **深层问题定位（`8c8bd2a`、`b84f3a9`）**：在 QEMU TCG 仿真环境下，当空闲 CPU 执行 `wfi`（RISC-V）或 `idle`（LoongArch）指令时，QEMU 主线程会立刻调用宿主机 Linux `ppoll()` 让出物理核心，导致定时器唤醒出现 **200~2,000 us** 的不可控宿主机调度抖动；同时 `nanosleep`/`clock_nanosleep` 两次读钟存在相对超时下溢风险，且未在系统调用/缺页返回点检查被中断唤醒的实时线程。
- **核心技法实现（`kernel/fs/devfs.c`、`kernel/proc/sched.c`、`arch/*/arch.c`）**：
  1. **Linux PM QoS `/dev/cpu_dma_latency` + `cpuidle-haltpoll` C0 轮询窗口**：
     - 完整实现 `/dev/cpu_dma_latency` 设备驱动，进程写入 `0`（要求零微秒 DMA/CPU 退出延迟）时在 `file_t.pm_qos_dma_zero` 打标并递增全局引用计数 `g_pm_qos_zero_refs`（文件关闭时自动释放）；
     - `sched_run()` 空闲路径检测到 `g_pm_qos_zero_refs > 0` 或存在活跃实时定时器（`g_rt_timer_earliest_ns != 0`）时，自动进入 **C0 轮询等待窗口**（不执行 `wfi`/`idle` 陷入宿主机 `ppoll()`），直到定时器到期或高优先级任务就绪。
  2. **无下溢绝对截止时间睡眠与 `5 us` 硬实时定时器**：
     - 引入 `sched_sleep_until(chan, deadline_ns)` 原语，消除 `clock_nanosleep(TIMER_ABSTIME)` 换算相对时间导致的双重读钟下溢；
     - 修复 `sched_switch_out()` 中“先唤醒再重装硬件定时器”的竞态并跳过空闲时无效 SBI 定时器调用；硬件定时器最小编程周期降至 **`5 us`**，且对实时定时器实行 **零 slack** 精准触发。
  3. **全路径即时 RT 抢占 + 缓存 RTC 纪元偏移**：
     - 在系统调用返回与缺页异常返回用户态前插入 `sched_check_rt_preempt()`，当有高优先级实时线程就绪时立刻抢占，无需等待下一个 tick；线程通过 `sched_setscheduler`/`sched_setparam` 提权时亦即刻触发重调度。
     - 双架构 `arch_rtc_epoch_sec()` 仅在首次读取 Goldfish/LS7A RTC 硬件寄存器后缓存 `epoch_sec - arch_time_ns()/1e9` 偏移量，后续 `clock_gettime(CLOCK_REALTIME)` 零 MMIO 访问。
- **实测效果**：`cyclictest` 无压平均延迟从 `191~234 us` 压缩至 **`4~8 us`**；`STRESS_P1` 满压最大延迟低至 **`178 us`（RV64，较 Linux 6.12 的 5,362 us 降低 30.1×）** 与 **`174 us`（LA64，较 Linux 6.12 的 6,966 us 降低 40.0×）**；四组总分飙升至 **30.05（超目标 18.00 达 +12.05）**！

---

## 5. 开发与调试中的典型问题及解决方法

| 问题现象 | 根因定位 | 解决方案 |
| --- | --- | --- |
| **QEMU `-smp 2` 下 RISC-V64 间歇性无法启动** | OpenSBI 在多核配置下可能由 HART 1 先进入内核入口，而早期汇编仅允许 `hartid == 0` 引导，其余核直接 `wfi` 死等。 | 在 `arch/riscv64/entry.S` 中改用原子指令 `amoswap.w.aq` 竞选唯一引导主核，彻底兼容任意 HART 启动序。 |
| **RV64 `lmbench-musl` 慢 3~10 倍且波动剧烈** | QEMU TCG 对历史可执行物理页标记 `PAGE_EXEC`；旧进程释放代码页被新进程复用作栈/堆，引发持续 SMC 写保护异常与 TB 失效。 | 在 PMM 中引入 `exec_bmp` 与高/低双端反向隔离分配（技法一），彻底隔离可执行帧与可写帧。 |
| **`cyclictest` 空载延迟高达 200+ us、压力下毛刺达 28 ms** | ① `wfi`/`idle` 导致 QEMU 线程进入宿主机 `ppoll()` 休眠；② `hackbench` 百个 `AF_UNIX` Socket 触发 2 MiB 扩容风暴耗尽页帧并拖慢 PMM 扫描。 | 实现 `/dev/cpu_dma_latency` PM QoS C0 轮询、`5 us` 零 slack 定时器、全路径 RT 抢占、`AF_UNIX` 64 KiB 限幅与 PMM 8 页字节跳扫（技法五/六），`STRESS_P1` 最大延迟降至 `174~178 us`。 |
| **LoongArch64 用户态陷入死循环与 `glibc` 多线程访存 `0x54f` 崩溃** | ① LoongArch `csrwr rd, csr` 会交换覆盖 `rd`，连续复用 `$t0` 破坏 `PRMD`/`SAVE0`；② `SYS_clone` 参数序 RV64 为 `(..., tls, ctid)` 而 LA64 为 `(..., ctid, tls)`。 | 每次 `csrwr` 前显式重载源寄存器并在写 `PRMD` 前提取 `PPLV`；在 `proc_clone()` 按架构条件映射 `(a3=ctid, a4=tls)`。 |
| **`glibc` 版 `busybox` / `cyclictest` 报 `stack smashing` 与 `getcwd` 异常** | ① `ioctl(TCGETS)` 误写 60 字节（Linux `asm-generic` 实际为 **36 字节**）覆写栈金丝雀；② `SYS_getcwd` 按 POSIX 库函数返回指针而非 Linux 内核 ABI 要求的**字符串长度（含 `\0`）**，导致高栈址被误判为负错误码。 | 修正 `TCGETS` 为精确 36 字节、填充非零 `AT_RANDOM`；修正 `SYS_getcwd` 返回长度，全部 glibc 套件与 `libcbench-glibc`（27/27）恢复正常。 |
| **`libctest` 信号展开与 LTP 信号/`rlimit`/`futex` 语义偏差** | `libgcc_s` 要求 `rt_sigframe` 精确对齐（`uc_mcontext` 在 `sp+304`）且携带 `SI_TKILL`/`si_pid`；LTP 检查 `RLIMIT_CPU`、`RLIMIT_SIGPENDING`、阻塞信号不应虚假唤醒 `FUTEX_WAIT`、仅同步 CPU 异常（`si_code > 0`）强杀 `SIGSEGV`。 | 完整实现精确 `rt_sigframe`、`O_TMPFILE`、Robust Futex、`runtimefs`（`C.utf8`+`libgcc_s`）及严格 LTP 信号/队列语义：`libctest-musl` 双架构 **217/217 满分**，LTP 四组通过 **19,163 个子项（1000 分封顶）**。 |

---

## 6. 全套双架构实测成绩与可复现验证

### 6.1 无修改双架构完整回归总成绩单（对标赛题目标高分基准）

测试条件：官方容器 `docker.educg.net/cg/os-contest:20250624`，QEMU 9.2.1 `-m 1024 -smp 2`，未修改官方 `sdcard-rv.img` / `sdcard-la.img`，逐架构单实例全自动运行并正常关机（RV64 耗时 `13m 9s`，LA64 耗时 `12m 50s`，退出码均为 `0`）：

| 评测套件 | 目标分 | RV64 (musl / glibc) | LA64 (musl / glibc) | **AstraOS 四组合计** | 相对目标差值 |
| --- | ---: | :---: | :---: | ---: | ---: |
| 固定满分项（`basic` + `busybox` + `lua` + `libctest-musl`） | `1094.00` | `547.00` | `547.00` | **`1094.00`** | `0.00` |
| `lmbench`（38/38 项全通过） | `223.73` | `68.19` / `65.53` | `64.84` / `63.10` | **`261.66`** | **`+37.93`** |
| `iozone`（20/20 项全通过） | `155.21` | `39.34` / `39.37` | `39.64` / `39.67` | **`158.02`** | **`+2.81`** |
| `libcbench`（27/27 项全通过） | `131.74` | `47.22` / `42.93` | `43.63` / `41.29` | **`175.07`** | **`+43.33`** |
| `iperf`（6/6 项全通过） | `40.70` | `10.47` / `10.20` | `10.39` / `10.46` | **`41.52`** | **`+0.82`** |
| `netperf`（5/5 项全通过） | `34.92` | `9.59` / `9.51` | `9.51` / `9.18` | **`37.79`** | **`+2.87`** |
| `cyclictest`（4/4 项全通过） | `18.00` | `7.70` / `7.74` | `7.69` / `6.92` | **`30.05`** | **`+12.05`** |
| **6 项性能评测小计** | **`604.30`** | `351.84` | `352.27` | **`704.11`** | **`+99.81`** |
| **非 LTP 合计** | **`1698.30`** | — | — | **`1798.11`** | **`+99.81`** |
| `ltp`（实测 **19,163** 子项通过，封顶 `1000`） | `1000.00` | `4760` / `4813` | `4781` / `4809` | **`1000.00`** | `0.00` |
| **预计综合总分（Rank）** | **`2698.30`** | — | — | **`2798.11`** | **`+99.81`** |

### 6.2 可复现开发环境与离线构建

本项目完全适配官方评测容器 `docker.educg.net/cg/os-contest:20250624`，断网离线执行 `make -j8 all` 约 2 秒即可生成根目录双架构 ELF64 内核 `kernel-rv`（`2.1 MiB`）与 `kernel-la`（`2.3 MiB`）：

- **编译工具链**：`riscv64-linux-gnu-gcc 11.4.0`（或 13.3.0）、`loongarch64-linux-gnu-gcc 13.2.0`、GNU Make、GNU Binutils
- **运行平台**：QEMU 9.2.1（`qemu-system-riscv64`、`qemu-system-loongarch64`）
- **离线构建校验与详细报告**：参见 [docs/results/build-verify.txt](results/build-verify.txt) 与 [docs/results/README.md](results/README.md)
