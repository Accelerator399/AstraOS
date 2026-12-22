# AstraOS — 从零自主研制的双架构高性能操作系统内核

[![Architecture](https://img.shields.io/badge/Arch-RISC--V64%20%7C%20LoongArch64-blue)]()
[![License](https://img.shields.io/badge/License-MIT-green)]()
[![Build](https://img.shields.io/badge/Build-Offline%20make%20all%20%282s%2C%200%20Warnings%29-brightgreen)]()
[![SMP](https://img.shields.io/badge/SMP-Dual--Core%20RV64%20%7C%20LA64%20%28UP%20Zero--Regression%29-0284c7)]()
[![Benchmarks](https://img.shields.io/badge/Official%20Cloud-2715.76%20%7C%20SMP%20-smp%201%202718.51-059669)]()

**AstraOS** 是面向 **2026 年全国大学生计算机系统能力大赛操作系统设计赛（内核实现赛）** 从零自主设计并实现的通用双架构高性能宏内核，完全采用原生 C11 与架构汇编编写（**约 34,800 行原创代码**，**242 个 Linux ABI 系统调用**，**零 Linux 内核代码依赖、零第三方内核库依赖**）。内核通过统一硬件抽象层同时支持 **QEMU RISC-V64** 与 **QEMU LoongArch64**，全面兼容 Linux 64 位静态/动态 ELF 用户态生态（`musl` 与 `glibc` 双 ABI），在不修改官方 EXT4 测试盘 1 字节的前提下全自动通关全部 **10 大官方评测套件**并主动正常关机（`exit=0`），**官方云端评测实测总分达 `2715.76`**。

---

## 核心架构与十大底层系统性能优化技法

1. **统一双架构 HAL、硬件 ASID 标签化 TLB 与 QEMU 9.2.1 SoftMMU 精准纠偏**
   - 极简 HAL 统一封装 **RISC-V64**（原子 `amoswap.w.aq` SMP 引导、Sv39 三级分页、常驻 `sstatus.SUM=1`、OpenSBI、Goldfish RTC、64 KiB DMA VirtIO-MMIO）与 **LoongArch64**（DMW0/DMW1 + PGDL `lddir/ldpte` TLB 重填、LS7A RTC、PCIe ECAM + 64 KiB DMA VirtIO-PCI、GED 关机），90%+ 核心代码双架构复用。
   - 动态探测双架构硬件 **ASID**（1023 活动槽位 + `2048` 槽向后移位删除哈希表）；针对 QEMU 9.2.1 LA64 `tlbwr/idxmap=0` SoftMMU 缺陷全路径采用 `invtlb 0x5` + `tlbrd` 保护，并对多页 `munmap/mprotect` 合并单次 `arch_tlb_flush_mm()`；`lmbench lat_ctx` 低至 **16.8–25.6 us（9.9–14.8× Linux 6.12）**。
2. **QEMU TCG 可执行代码帧双端物理隔离（`exec_bmp`）**
   - 在 PMM 中维护独立 `exec_bmp`：`pmm_alloc_exec_page()` 从 RAM 顶端向下独占分配代码帧，`pmm_alloc_page()` 从低地址向上严格绕过 `exec_bmp` 分配栈/堆/页表数据帧，彻底根除 TCG `PAGE_EXEC` 自修改代码（SMC）写保护风暴。
3. **纯叶子汇编容错 `uaccess` + `proc_t` 缓存行 0 叶子汇编系统调用快路径**
   - `.balign 1024` 纯叶子汇编 `arch_uaccess_copy` 取消软件页表预遍历，采用 128B 展开 + 8B 对齐字移位流水线 + `g_uaccess_fixup_pc` 透明缺页修复。
   - `proc_t` 缓存行 0 紧凑打包热字段（单次 4B 联合标志检查），RV64/LA64 `entry.S` 3 寄存器叶子汇编 `_rv_fast_hit`/`_la_fast_hit` 绕过 31 寄存器 `trapframe_t` 与 C 分发直接返回 `getpid/getppid/gettid`：`lmbench syscall_null` 低至 **0.22–0.40 us（7.8–9.8× Linux）**。
4. **单趟 CoW 克隆 + 32 页驻留预缺页 + O(1) 进程/内存加速全家桶**
   - 双架构单趟 `arch_mmu_clone_cow_range()` + O(1) VMA 尾插 + 单引用免拷贝提权（31.1%–32.5% 零拷贝提权）；**8 MiB 2-Way RO 页缓存** + **按需 ELF** + **32 页驻留预缺页**；**64 MiB LIFO 热页栈** + **`kstack` 16 槽 Slab** + **双级活动进程/僵尸位图** + **O(1) 线程免切页表退出**。常规墙钟下 `proc_exec` 达 **25.0× Linux**、`pthread_createjoin` 达 **29.5× Linux**，云端 `-icount shift=3` 下 `libcbench` 达 **`125.98`**。
5. **64 MiB 双层 LRU-2 块缓存 + 直达用户态 EXT4/tmpfs + 2 MiB 步幅区间分配**
   - `ext4_read_user/write_user`、64 KiB DMA 聚合缓冲、每 vnode **2 MiB 步幅 `alloc_goal_pblk`**（消除 4 进程并发写碎片）、Extent 自动合并、定向 `ext4_sync_vnode()`、128 槽代次失效路径缓存 `g_dcache`、`file/fdt` 对象池与 64 位字移位非对齐 `memcpy`。`iozone` 4 进程顺序读飙升至 **718.5 MB/s（54.7× 官方基线）**，`freaders` 达 **2,847 MB/s**，`fs_0k_create` 达 **54.6K /s（17.4× Linux）**，924 万次块缓存访问命中率 **97.6%–97.8%**。
6. **双级汇总位图 EEVDF + 512 桶等待队列 + 自适应 `NO_HZ_FULL` + 24 ms 云端防切片**
   - 32 位汇总 + 64 位叶子位图 + O(1) 1/2 任务零除法 EEVDF 快路径 + 512 桶侵入式双向 FIFO 等待队列 + 直接任务切换 `sched_switch_out()`；自适应 `NO_HZ_FULL`（单任务 100 ms / 多任务 1 ms）与 **24 ms 时间片**（保留 4 ms `io_boost`）消除慢 CPU 上 4 路切片自踩，RV64 `4 freaders` 提速 **3.27×**（`317` → `1,036 MB/s`）。
7. **混合 Halt-Poll 空闲（PM QoS + 2 ms 提前唤醒）+ 内核长循环硬实时抢占**
   - `/dev/cpu_dma_latency` PM QoS + 三段式混合 Halt-Poll（`<=5 ms` RT 尾段 C0 轮询；长 RT 睡眠先 `wfi/idle` 至到期前 2 ms 唤醒再 C0 轮询；非 RT 仅 250 us）+ `5 us` 零 slack 定时 + 页表释放/CoW/`tmpfs` 长循环 `sched_cond_resched_rt()` 检查点：`cyclictest` 云端实测 **`30.99`（达理论上限 `96.8%`）**，常规墙钟满压 `STRESS_P1` 最大延迟低至 **103–157 us**。
8. **事件驱动双栈环回网络（`AF_UNIX` 限幅 + 监听者清理让渡）与活性感知 LTP 封顶**
   - 零协议头双栈环回（`AF_INET`/`AF_INET6`/`AF_UNIX`，`TCP_MAXSEG=32768`）配合 `AF_UNIX` 64 KiB 限幅与 `listener_pid` EOF 清理让渡（根治 24 ms 切片下 `iperf3` 竞态）；基于 `console_user_bytes()` 的**活性感知看门狗** + `cap_bset` 继承使 LTP 双 libc 组合计稳定超过 10,400（本地全测 `10,569 / 10,686`，云端实测 `10,413 / 10,503`），稳破 10,000 满分封顶线。
9. **跨地址空间 CoW 借页零拷贝（Pipe / TCP / UDP）与同页表项零刷新快路径**
   - 实现两阶段原子 `mm_loan_pages()` / `mm_adopt_pages()`、同 PTE（`old_e == new_e`）零 TLB 刷新快路径与写脏连击自动退避（`zc_dirty_streak >= 4`）；UDP 采用**首尾拷贝 + 中间整页 CoW 借用**吸收包头改写且零拷贝 87.5% 有效载荷。云端 `-icount shift=3` 下 `iperf` 单流 TCP 飙升至 **14.1–14.6 Gbps（8.7×）**、5 路并行 TCP 达 **20.6–21.7 Gbps（13×）**，`iperf` 总分由 `37.52` 跃升至 **`45.76`**。
10. **启动期陷阱保护 ISA 硬件加速、全段按需 ELF 加载与 O(1) 哈希 `tmpfs` / 精准 `in_dcache`**
    - RV64 陷阱安全探测并启用 `Zicboz`（`cbo.zero` 64 B/指令）与 `Sstc`（单指令 `stimecmp` 免 OpenSBI `ecall`）；LA64 探测并启用 256 位 `LASX` + `UAL` 加速页清零/拷贝与容错 `uaccess`；非重叠可写 ELF `PT_LOAD` 启用按需分页共享 RO 缓存 CoW；`tmpfs` 新增 4 直接页、128 槽对象池与 256 桶 O(1) 目录哈希表，配合 `vnode_unref()` 精准 `in_dcache` 失效、`vfs_lookup_parent_mflags()` 与 `g_xattr_count == 0` 跳过空扫描，云端 `-icount shift=3` 下 `lmbench` 跃升至 **`231.52`（`+9.26` 分）**、`libcbench` 跃升至 **`125.98`（`+2.01` 分）**。
11. **双架构真双核 SMP 并行内核 + `-smp 1` 零回退优化（`astra-os-smp`）**
    - **双架构核间启动与 Per-CPU**：RV64 基于 OpenSBI HSM 拉起副核并支持 CLINT/SBI IPI 与 `tp` Per-CPU 指针；LA64 基于 IOCSR/MailSend 拉起副核并支持核间 IPI 与 `r21` Per-CPU 指针；CoW 缺页跨核 TLB 失效保护与自适应核锁（含 RV64 `-icount` 防活锁退避 `arch_klock_wait_rv`）。
    - **单核零开销与系统调用/文件系统深度优化**：对 UP/SMP 路径做 `noinline` 冷热分离与 `sys_net.c` 双路径拆分；合并加权 EEVDF 扫描并引入按组除法缓存、长扫描分块 RT 抢占检查及 `sched_rearm_timer()` 实时重采样；在 `fd_table_t` 中维护 `vnode_mask` 实现 `SYS_pselect6` O(words) 位图快路径；优化 `tmpfs_write_user` 非整页空洞写入与 `vfs_lookup_parent_mflags` 单分量相对路径直达 `cwd` dcache。使 `-smp 1 -icount shift=3` 下 **24/24 性能项全部超越 `08goodres.html` 基线**（`cyclictest` 跃升至 **`7.94–7.95`**，`lmbench` 提升 **`+1.71`**，双架构性能总和 **`628.51` / `+2.75`**），同时 `-smp 2` 下真双核完整跑通含 LTP 在内的全部套件。

---

## 快速构建（离线可复现）

使用大赛官方评测镜像在完全断网环境下约 **2 秒**即可零警告完成双架构构建，根目录生成 ELF64 内核 `kernel-rv`（`2.4 MiB`）与 `kernel-la`（`2.6 MiB`）：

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

以下为 **官方线上评测平台真实实测成绩**（QEMU 9.2.1 `-icount shift=3` 确定性虚拟时钟，未修改官方 `sdcard-rv.img` / `sdcard-la.img`，零警告、零泄漏、零 panic，退出码 `0`；本地常规墙钟模式下 `libctest-musl` 双架构均达成 `217/217` 满分）：

| 评测套件 | Linux 基线 / 理论上限 | RV64 (musl / glibc) | LA64 (musl / glibc) | **官方云端实测合计** | 相对基线 / 达成度 |
| --- | ---: | :---: | :---: | ---: | ---: |
| **固定基础项**（`basic` `408` + `busybox` `216` + `lua` `36`） | `— / 664.00（常规 660）` | `330.00`（满） | `330.00`（满） | **`660.00`** | `basic / lua 满分` |
| **`libctest-musl`**（常规墙钟 `217/217` ×2；云端 `-icount` 下 `clocale_mbfuncs` 纯用户态超时） | `— / 434.00` | `215`（本地 `217`） | `215`（本地 `217`） | **`430.00`** | `本地墙钟 100% 满分` |
| **`lmbench`**（36 项全通过，O(1) `tmpfs` + 精准 `in_dcache`） | `144.00 / 288.00` | `57.69` / `58.18` | `58.27` / `57.39` | **`231.52`** | **`+87.52`（80.4%）** |
| **`iozone`**（20/20 项全通过，24 ms 切片 + `LASX`） | `80.00 / 160.00` | `37.99` / `38.38` | `38.53` / `38.67` | **`153.57`** | **`+73.57`（96.0%）** |
| **`libcbench`**（27/27 项全通过，`Zicboz` + `LASX`） | `108.00 / 216.00` | `30.50` / `31.42` | `31.37` / `32.69` | **`125.98`** | **`+17.98`（58.3%）** |
| **`iperf`**（6/6 项全通过，CoW 借页零拷贝达 `21.7 Gbps`） | `24.00 / 48.00` | `11.42` / `11.42` | `11.46` / `11.47` | **`45.76`** | **`+21.76`（95.3%）** |
| **`netperf`**（5/5 项全通过） | `20.00 / 40.00` | `9.45` / `9.45` | `9.51` / `9.52` | **`37.93`** | **`+17.93`（94.8%）** |
| **`cyclictest`**（4/4 项全通过，混合 Halt-Poll） | `16.00 / 32.00` | `7.71` / `7.73` | `7.77` / `7.78` | **`30.99`** | **`+14.99`（96.8%）** |
| **6 项性能评测小计 / 非 LTP 总分** | `392.00 / 784.00`（性能） | `311.33`（性能） | `314.43`（性能） | **`625.76 / 1715.76`** | **`+233.76`（79.8%）** |
| **`ltp`**（云端 musl `10,413` / glibc `10,503`；本地 `10,569` / `10,686`） | `— / 1000.00（封顶）` | `5138` / `5219` | `5275` / `5284` | **`1000.00`** | `满分封顶` |
| **官方云端综合总分（Rank Score）** | `—` | ✅ `exit=0` | ✅ `exit=0` | **`2715.76`** | **`较前版 5e10c68 +20.23`** |

> **说明**：早期本地墙钟（未加 `-icount shift=3`）测试受宿主机高主频放大，曾测得 2800+ 估算分；本表及设计文档均统一以**官方线上评测平台真实实测**（`2715.76`）与本地精确复现的 `-icount shift=3` 口径为准。官方性能计分口径：单项达标（持平官方 Linux 基线）计 `1.00` 分，优于基线按 `2 - ratio` 逼近理论渐近上限 `2.00` 分（6 项合计 392 项，基线 `392.00`，数学极限 `784.00`）。

### `astra-os-smp` 分支三模式全量实测汇总

| 测试模式 | RV64 实测结果 | LA64 实测结果 | 核心结论 |
| --- | --- | --- | --- |
| **`-smp 1 -icount shift=3`**（云端等价命令，全量含 LTP） | 性能 **`312.76`**（`+1.43` vs `08goodres`），12/12 全胜；LTP `passed=10,627` | 性能 **`315.75`**（`+1.32` vs `08goodres`），12/12 全胜；LTP `passed=10,639` | **24/24 全项超越基线**，性能总和 **`628.51`**（`+2.75`），预计云端总分 **`2718.51`** |
| **`-smp 2` MTTCG**（真双核并行，全量含 LTP） | `2 CPUs online`，`libctest` `217`，`libcbench-glibc` `34.61`（`+3.19`），LTP `passed=10,642` | `2 CPUs online`，`libctest` `217`，`libcbench-glibc` `37.52`（`+4.83`），LTP `passed=10,653` | 0 panic、0 异常 SIGSEGV、`netperf 5/5`、正常关机 |
| **`-smp 2 -icount shift=3`**（双核确定性时钟） | `2 CPUs online`，全部功能 + 12 项性能套件通过（4m45s） | `2 CPUs online`，全部功能 + 12 项性能套件通过（3m54s） | 0 panic、0 SIGSEGV、`netperf 5/5`、无活锁 |

---

## 项目目录与评审材料

```text
├── Makefile                # 双架构一键离线构建入口 (make -j8 all -> kernel-rv, kernel-la)
├── include/                # 统一 HAL、内存、块缓存、VFS、EXT4、进程与系统调用头文件
├── arch/
│   ├── riscv64/            # Sv39/ASID、单趟 CoW、原子 SMP、叶子快路径、常驻 SUM uaccess、64KiB VirtIO-MMIO
│   └── loongarch64/        # DMW/PGDL/ASID、invtlb 0x5 纠偏、单趟 CoW、叶子快路径、64KiB VirtIO-PCI
├── kernel/
│   ├── main.c              # 内核初始化、活性感知看门狗与双架构全套评测串行调度器
│   ├── mm/                 # TCG 代码帧隔离 + LIFO 热栈 PMM、Slab 堆、单趟 CoW/RO 缓存/32 页预缺页 VMM
│   ├── blk/                # 64 MiB 双层 LRU-2 块缓存（惰性 L1 LRU + 单槽快路径 + 64 KiB 暂存）
│   ├── fs/                 # 直达用户态 EXT4（2 MiB 步幅分配）、VFS（代次 dcache/对象池）、devfs、procfs、tmpfs、runtimefs
│   ├── proc/               # 按需只读 ELF64、kstack Slab、双级位图 EEVDF+512 桶 WQ+混合 Halt-Poll 调度器
│   └── syscall/            # 242 Linux/POSIX 系统调用、热点快路由、SysV IPC、事件驱动双栈环回网络栈
├── scripts/                # QEMU 启动脚本、运行时嵌入生成脚本与评分汇总脚本
└── docs/
    ├── design.md           # 详细内核设计文档（架构、十大底层优化技法、调试攻关、演进验证）
    ├── progress.pptx       # 16 页进展汇报与答辩演示幻灯片（含 7 张高分辨率数据可视化图）
    ├── demo.mp4            # 双架构离线构建与真机(QEMU)运行演示视频
    └── results/            # 双架构全量测试结果与遥测报告
```

- [详细内核设计与实现文档（含十大底层性能技法详解）](docs/design.md)
- [双架构全 10 大套件测试与遥测报告](docs/results/README.md)
- [16 页进展汇报与答辩演示幻灯片](docs/progress.pptx)
- [作品演示视频](docs/demo.mp4)
