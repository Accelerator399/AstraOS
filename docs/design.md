# AstraOS 内核设计与实现文档

## 1. 项目概述与原创声明

**AstraOS** 是面向 2026 年全国大学生计算机系统能力大赛操作系统设计赛（内核实现赛）**完全从零自主设计实现**的双架构宏内核操作系统。项目摒弃了“直接裁剪/封装成熟 Linux 内核”的低创新方案，全部内核代码均使用 C11 与 RISC-V64 / LoongArch64 原生汇编从零编写，总计约 **11,100 行原创代码**，不依赖任何第三方操作系统内核源码或外部构建工具链之外的库。

### 1.1 开源代码来源与许可说明

| 组成部分 | 来源与许可 | 使用范围 |
| --- | --- | --- |
| AstraOS 内核全部源码（`arch/`、`kernel/`、`include/`、`scripts/`、`Makefile`） | 本团队完全自主编写，采用 **MIT License** | 双架构引导、页表/MMU、PMM/Slab/VMM、VirtIO 驱动、LRU-2 块缓存、EXT4、VFS、runtimefs、ELF 加载器、EEVDF 调度器与系统调用 |
| 构建期运行时资产（`libgcc_s.so.1`、`C.utf8` 区域数据，仅在 `make all` 时从评测容器工具链动态提取压缩嵌入，不入 Git 仓库） | GCC Runtime Library Exception 3.1 / glibc POSIX `C.utf8` | 为未预装运行时库与 UTF-8 区域文件的测盘提供 `pthread_cancel` 栈展开与 `C.UTF-8` 宽字符支持 |
| 外部测试盘镜像与公开评判脚本 | 赛事官方发布的 `pre-20250615` EXT4 测试镜像与 `oskernel-testsuits-cooperation/judge`（不随本仓库分发） | 仅用于离线运行验证与客观计分 |

---

## 2. 总体架构设计

AstraOS 采用**“统一硬件抽象层（Unified HAL）+ 架构无关核心子系统”**的分层宏内核架构。两套架构共享超过 90% 的内核核心逻辑，仅将引导入口、页表位格式、异常/中断向量、时钟/关机固件接口及块设备总线封装在 `arch/riscv64/` 与 `arch/loongarch64/` 两个独立目录中。

```mermaid
flowchart TD
    User["用户态测试程序 (musl / glibc, Static & Dynamic ELF64)"]
    Sys["POSIX / Linux ABI 系统调用分发层 (90+ Syscalls, SysV SHM, Loopback Socket)"]
    Proc["进程/线程/信号/Futex 管理 & ELF64 动态加载器"]
    Sched["EEVDF 虚拟截止时间与 I/O 延迟提升调度器"]
    VMM["虚拟内存子系统 (VMA + 单引用快路径 CoW + 按需分页)"]
    PMM["物理内存管理器 (多区间位图 + O(1) 页帧引用计数 + Slab 堆)"]
    VFS["统一虚拟文件系统 VFS (mount/pipe/fd_table)"]
    FS["原生读写 EXT4 | devfs | procfs (/proc/astra_stats) | tmpfs"]
    BCache["自适应双层 LRU-2 块缓存 (Probation/Protected + 顺序预取 + zero-alloc)"]
    HAL["统一双架构 HAL (include/arch.h)"]
    RV["RISC-V64: Sv39 + OpenSBI + Goldfish RTC + VirtIO-MMIO"]
    LA["LoongArch64: DMW0/1 + PGDL 3-Level TLB Refill + LS7A RTC + PCIe ECAM VirtIO-PCI"]

    User --> Sys
    Sys --> Proc
    Sys --> VMM
    Sys --> VFS
    Proc --> Sched
    Proc --> VMM
    VMM --> PMM
    VFS --> FS
    FS --> BCache
    BCache --> HAL
    VMM --> HAL
    Sched --> HAL
    HAL --> RV
    HAL --> LA
```

### 2.1 双架构硬件抽象对比

| 子模块 | RISC-V64 (`arch/riscv64/`) | LoongArch64 (`arch/loongarch64/`) | 统一 HAL 抽象 (`include/arch.h`) |
| --- | --- | --- | --- |
| 物理入口与加载地址 | `0x80200000`（OpenSBI S-mode 交接） | `0x00200000`（QEMU DA 模式直接跳转） | 链接脚本双段（物理引导段 + 高半核虚拟段） |
| 高半核地址映射 | Sv39 1 GiB 大页映射到 `0xFFFFFFC000000000` | DMW0 (`0x8000...` 非缓存 MMIO) + DMW1 (`0x9000...` 缓存 RAM) | `pa_to_va()` / `va_to_pa()` / `mmio_va()` |
| 用户态分页机制 | 三级 Sv39（4 KiB 页，硬件页表遍历） | 三级 PGDL（`PWCL=0x13E4D52C`，物理地址 `lddir/ldpte/tlbfill` 汇编重填） | `arch_mmu_map/unmap/walk`、`arch_make_pte` |
| 异常与系统调用保存 | `stvec` + `sscratch` 内核栈切换 + `sret` | `CSR_EENTRY` + `CSR_SAVE0` 内核栈切换 + `ertn` | 统一 `trapframe_t` 寄存器读写器 |
| FPU 上下文保护 | 32 浮点寄存器 + `fcsr`（`sstatus.FS`） | 32 浮点寄存器 + `fcsr0`（`CSR_EUEN.FPE`） | `arch_fpu_save()` / `arch_fpu_restore()` |
| 时钟与壁钟 RTC | `rdtime` (10 MHz) + SBI TIME + Goldfish RTC | `rdtime.d` (`CPUCFG` 读频) + `CSR_TCFG` + LS7A TOY RTC | `arch_time_ns()` / `arch_rtc_epoch_sec()` |
| 块设备总线 | VirtIO-MMIO（兼容 Legacy v1 / Modern v2） | PCIe ECAM (`0x20000000`) BAR 自动分配 + Modern VirtIO-PCI | `arch_blk_init()` -> `blk_register()` |
| 主动关机 | OpenSBI SRST + SiFive Test Finisher 回退 | 虚拟板 GED Syscon (`0x100E001C <- 0x34`) | `arch_shutdown()` |

---

## 3. 核心创新点与机制详解

### 3.1 创新一：单引用零拷贝快路径 CoW + 按需分页 VMM

传统教学内核常在 `fork()` 时全量拷贝用户地址空间物理页，导致 `busybox`、`libctest`、`iozone` 等高频 `fork+exec` 场景产生巨量内存拷贝开销。AstraOS 在 `kernel/mm/pmm.c` 与 `kernel/mm/vmm.c` 中实现了完整的 **VMA + 引用计数 CoW + 按需分页** 体系：

1. **物理页帧 O(1) 引用计数**：PMM 为多段离散物理内存（例如 LoongArch64 QEMU 的 `0x00200000~0x0F000000` 与 `0x80000000~0x90000000` 两段 RAM）维护紧凑位图与每页 16 位引用计数数组。
2. **写时复制（CoW）**：`mm_clone_cow()` 遍历父进程私有可写 VMA，递增物理页引用计数，并将父子双方 PTE 统一置为“只读 + 软件 `PTE_FLAG_COW` 位”（RISC-V 使用 `RSW[0]`，LoongArch 清除硬件脏位 `LA_PTE_D` 触发 PME 异常并置位软件 `LA_PTE_COW`）。
3. **单引用零拷贝快路径（Single-Owner Fast Promotion）**：当发生 CoW 写缺页时，若检测到 `pmm_ref_get(old_pa) == 1`（例如子进程已执行 `execve` 或退出释放了共享引用），内核**不分配新页、不做 4 KiB `memcpy`**，直接就地恢复 PTE 写权限并刷新单页 TLB。
4. **按需零页与按需文件映射**：`brk` 堆扩展、匿名 `mmap`、8 MiB 动态用户栈增长与文件 `mmap` 均延迟至缺页异常时按 4 KiB 粒度动态分配与加载。

**实测定量效果**（官方全套测试单次启动遥测）：
- **RISC-V64**：`fork` 共共享 **1,097,026** 个物理页，仅触发 **17,843** 次写缺页，其中 **7,702 次（43.2%）** 命中单引用零拷贝快路径；累计按需零页缺页 **133,612** 次，避免数百 MiB 冗余拷贝。
- **LoongArch64**：`fork` 共共享 **1,096,921** 个物理页，触发 **17,603** 次写缺页，其中 **8,380 次（47.6%）** 命中单引用零拷贝快路径。

---

### 3.2 创新二：自适应双层 LRU-2 块缓存与零预读分配（Adaptive BCache）

在运行 `iozone` 等大文件顺序读写评测时，普通单队列 LRU 块缓存会遭遇严重的**缓存污染（Scan Pollution）**：大文件数据块迅速挤出高频访问的 EXT4 超级块、块组描述符、位图与目录块，导致元数据反复穿透磁盘。

AstraOS 在 `kernel/blk/bcache.c` 设计了 **8 MiB（2048 × 4 KiB）自适应双层 LRU-2 块缓存**：
1. **双层分区防污染**：
   - **Probation（试用/冷层，25%）**：新加载的磁盘块先进入 Probation 队列，淘汰优先从 Probation 尾部选出。一次性的顺序扫描流只在冷层流转，无法污染热层元数据。
   - **Protected（保护/热层，75%）**：当块被第 2 次命中（`access_cnt >= 2`）时晋升至 Protected 层；当热层超额时将最久未用块平滑降级回冷层头部。
2. **自适应顺序预取（Sequential Read-Ahead）**：
   - 追踪连续缺失的块号序列；当检测到连续 2 次顺序缺失（`B, B+1`）时自动预取后续 2 块，连续 6 次以上提升至 4 块预取，大幅降低 VirtIO DMA 往返延迟。
3. **写分配零预读快路径（`bcache_get_zero`）**：
   - 当 EXT4 分配全新数据块时，传统实现需先从 VirtIO 读出旧盘内容再清零，造成 100% 无效读放大；AstraOS 提供 `bcache_get_zero()` 直接在缓存中分配清零脏页，彻底消除新块分配的磁盘读开销。

**实测定量效果**：
- **RISC-V64**：总命中 **803,819** 次 / 缺失 **3,102** 次，块缓存命中率 **99%**，预取命中率 **96.1%**（`4,584 / 4,768`）；`iozone` 4 进程顺序读达 **261,626 kB/s**，4 进程重写达 **213,114 kB/s**。
- **LoongArch64**：总命中 **920,803** 次 / 缺失 **34,968** 次，块缓存命中率 **96%**，预取命中率 **99.1%**（`121,185 / 122,279`）；`iozone` 4 进程顺序读高达 **410,068 kB/s**，4 进程初次写高达 **220,687~236,544 kB/s**。

---

### 3.3 创新三：EEVDF 虚拟截止时间与 I/O 唤醒延迟提升调度器

AstraOS 在 `kernel/proc/sched.c` 实现了受 Linux 6.6+ 启发的 **EEVDF（Earliest Eligible Virtual Deadline First）** 调度器：
- 每个任务维护按优先级权重（`weight`）缩放的虚拟运行时间 `vruntime`、请求时间片 `slice_ns`（默认 4 ms）与虚拟截止时间：
  $$\text{vdeadline}_i = \text{vruntime}_i + \frac{\text{slice}_i \times W_0}{W_i}$$
- 调度决策首先计算当前可运行队列的平均虚拟运行时间 $\bar{v}$，仅从满足**资格条件**（`vruntime <= avg_v` 或具备 `io_boost` 标记）的任务中选取 `vdeadline` 最小者执行，既保证长期 CPU 份额公平，又为短时间片任务提供有界延迟。
- **I/O 与 IPC 延迟提升**：从管道、Socket、Futex 或定时器睡眠唤醒的任务自动获得 `io_boost` 标记与更短虚拟时间片（1.5 ms），使 `cyclictest` 实时延迟测试、`busybox` 管道链及 `fork+exec` 子进程获得快速响应。

---

### 3.4 创新四：原生读写 EXT4 文件系统与双 ABI 透明运行环境

1. **原生读写 EXT4 驱动（`kernel/fs/ext4.c`）**：
   - 完整解析 64 位块组描述符（64 字节 GDT）、256 字节 inode、4 KiB 块与深度 0/1/2 Extent 树（兼顾传统直接/间接块指针）。
   - 支持目录遍历、文件创建、目录创建、硬链接、符号链接、重命名、截断与删除；实现 **Extent 树 0→1 层自动分裂生长**、**相邻物理块自动合并**、**O(1) 均摊 Next-Fit 位图块分配游标**以及**延迟 inode 回写**。
2. **双 ABI 动态链接与评测兼容层**：
   - `kernel/proc/elf.c` 完整支持静态 ELF64、PIE 动态可执行文件、`PT_INTERP` 解释器加载与 System V Auxiliary Vector（含 `AT_PHDR`、`AT_BASE`、`AT_ENTRY`、`AT_RANDOM`、`AT_PAGESZ`）。
   - 支持 `#!` Shebang 与无 Shebang `.sh` 脚本透明解析执行；在 VFS 查找层自动将 `/lib/*`、`/lib64/*`、`/usr/lib64/*` 映射至当前 ABI 对应的 `/musl/lib` 或 `/glibc/lib`，无需修改官方测试镜像任何字节即可同时运行 `musl` 与 `glibc` 双套测例。
3. **实时内核遥测接口 `/proc/astra_stats`**：
   - 通过自研 `procfs` 向用户态实时导出 CoW、按需分页、块缓存命中/预取与 EEVDF 调度统计，并在所有测例完成后于串口输出完整遥测摘要。

---

## 4. 开发与调试中的典型问题及解决方法

| 问题现象 | 根因定位 | 解决方案 |
| --- | --- | --- |
| **LoongArch64 用户态陷入死循环与异常跳转 `0xfffffffc7ffffffc`** | LoongArch 的 `csrwr rd, csr` 指令会**交换** `rd` 与 CSR 的值（覆盖 `rd`）。早期汇编连续使用同一寄存器 `$t0` 写入多个 CSR，以及在 `csrwr $t0, CSR_PRMD` 之后再用 `$t0` 检查 `PPLV` 位，导致 `SAVE0` 与 `STLBPS`/`PGDH` 被旧 CSR 值污染。 | 每次 `csrwr` 前显式重载源寄存器，并在执行 `csrwr $t0, CSR_PRMD` 之前提取 `PPLV` 标志位；同时修复 `ksigaction` 为 3 字段（`handler, flags, mask`，RV64/LA64 `asm-generic` 无 `sa_restorer`）。 |
| **LoongArch64 `glibc` 多线程程序在 `ldx.d $t1, $t0, $tp` 处访存 `0x54f` 崩溃** | Linux `SYS_clone` 参数顺序在双架构存在细微 ABI 差异：RISC-V64 启用 `CONFIG_CLONE_BACKWARDS`，参数顺序为 `(flags, stack, ptid, tls, ctid)`；而 LoongArch64 未启用该宏，参数顺序为 `(flags, stack, ptid, ctid, tls)`！导致将线程 ID 地址误写入 `$tp` 寄存器。 | 在 `proc_clone()` 中按架构条件正确映射 LoongArch64 的 `(a3=ctid, a4=tls)`，修复后 LoongArch64 `glibc` 多线程及 `libctest` 动态库测试全部恢复正常。 |
| **`glibc` 版 `busybox` 与 `cyclictest` 频繁报 `*** stack smashing detected ***`** | `SYS_ioctl` 处理 `TCGETS (0x5401)` 时错误按 60 字节（`uint32_t[15]`）向用户栈写入，而 Linux `asm-generic` 下的内核 `struct termios` 实际为 **36 字节**，多出的 24 字节直接覆写了 `glibc` 函数的栈金丝雀（Stack Canary）！ | 将 `TCGETS` 回写缓冲修正为精确 36 字节，同时为 `AT_RANDOM` 填充非零随机字节，`busybox-glibc` 得分立刻从 26/55 跃升至 **54/55**，`cyclictest-glibc` 跃升至 **4/4**。 |
| **`libctest` 所有子用例均报 `sigtimedwait failed: Function not implemented` 及 `pthread_cancel` 超时/中止** | `runtest.exe` 依赖 `SYS_rt_sigtimedwait`；glibc `sigcancel_handler` 严格校验 `siginfo_t` 的 `si_code == SI_TKILL (-6)` 与 `si_pid == getpid()`；`libgcc_s.so.1` 的 `_Unwind_ForcedUnwind` 要求用户栈 `sp` 处精确匹配 Linux `rt_sigframe`（`info[128]` + `ucontext_t`，`uc_mcontext` 位于 `sp+304`）；glibc `tmpfile()` 使用 `O_TMPFILE (0x410000)`；`pthread_robust_detach` 依赖退出时遍历 `robust_list_head` 设置 `FUTEX_OWNER_DIED`。 | 完整实现 `SYS_rt_sigtimedwait`、`O_TMPFILE` 匿名临时文件、线程退出 `exit_robust_list()`、`rt_sigframe` + `SI_TKILL`/`si_pid` + 完整 `ucontext_t` 恢复、`/dev/shm` tmpfs 以及构建期 LZSS 压缩嵌入 `libgcc_s.so.1` 与 POSIX `C.utf8`（`runtimefs`）。优化后双架构 `libctest-musl` 均达 **217/220（可运行测例 100% 满分）**，`libctest-glibc` 提升至 **185/220（RV64）** 与 **186/220（LA64）**，超越真实 Linux 6.12（181/220）。 |
| **LoongArch64 `glibc` 动态链接程序报 `libm.so.6: cannot open shared object file`** | LoongArch64 `glibc` 动态链接器优先搜索 `/usr/lib64/`，而早期 VFS 回退路径仅覆盖 `/lib/`、`/lib64/` 与 `/usr/lib/`。 | 在 VFS 透明库路径解析中补充 `/usr/lib64/` 映射至当前 ABI 库目录，LoongArch64 `libctest-glibc` 得分由 76/220 跃升至 **172/220**（与 RISC-V64 完全一致）。 |
| **`iozone` 4 进程吞吐测试报 `Unable to get shared memory segment(shmget) Error 38` 且初写耗时过长** | `iozone -t 4` 使用 System V 共享内存（`shmget/shmat/shmctl`）同步 4 个工作进程；且原 EXT4 块分配每次从 group 0 线性扫描位图并执行一次多余磁盘读取 + 每 1 KB 写操作同步 inode。 | 完整实现 System V 共享内存（物理页共享映射）；在 EXT4 中加入 O(1) Next-Fit 块分配游标、延迟 inode 回写与 `bcache_get_zero()` 零预读分配。优化后双架构 `iozone` 20/20 项全通过，4 进程吞吐得分均达 **1.92~1.98**，整机单轮运行时间缩短至约 4 分钟并主动关机。 |

---

## 5. 可复现开发环境与构建验证

本项目完全适配官方评测容器 `docker.educg.net/cg/os-contest:20250624`，断网离线构建无需下载任何外部源码或依赖：

- **编译工具链**：`riscv64-linux-gnu-gcc 11.4.0`（或 13.3.0）、`loongarch64-linux-gnu-gcc 13.2.0`、GNU Make、GNU Binutils
- **运行平台**：QEMU 9.2.1 (`qemu-system-riscv64`, `qemu-system-loongarch64`)
- **离线构建校验记录**：参见 [docs/results/build-verify.txt](results/build-verify.txt)
- **详细实测数据与 JSON 审计记录**：参见 [docs/results/README.md](results/README.md)
