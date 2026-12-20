# AstraOS — 从零自主研制的双架构高性能操作系统内核

[![Architecture](https://img.shields.io/badge/Arch-RISC--V64%20%7C%20LoongArch64-blue)]()
[![License](https://img.shields.io/badge/License-MIT-green)]()
[![Build](https://img.shields.io/badge/Build-Offline%20make%20all%20(~2s%2C%200%20Warnings)-brightgreen)]()
[![Benchmarks](https://img.shields.io/badge/10%20Suites-2826.34%20(%2B128.04%20vs%20Target)-emerald)]()

**AstraOS** 是面向 **2026 年全国大学生计算机系统能力大赛操作系统设计赛（内核实现赛）** 从零自主设计并实现的通用双架构高性能宏内核，完全采用原生 C11 与架构汇编编写（**~33,200 行原创代码**，**242 个 Linux ABI 系统调用**，**零 Linux 内核代码依赖、零第三方内核库依赖**）。内核通过统一硬件抽象层同时支持 **QEMU RISC-V64** 与 **QEMU LoongArch64**（`-smp 2`），全面兼容 Linux 64 位静态/动态 ELF 用户态生态（`musl` 与 `glibc` 双 ABI），在不修改官方 EXT4 测试盘 1 字节的前提下约 **10 分钟**单架构全自动通关全部 **10 大官方评测套件**并主动正常关机（`exit=0`）。

---

## 核心架构与八大底层系统性能优化技法

1. **统一双架构 HAL、硬件 ASID 标签化 TLB 与 QEMU 9.2.1 SoftMMU 精准纠偏**
   - 极简 HAL 统一封装 **RISC-V64**（原子 `amoswap.w.aq` SMP 引导、Sv39 三级分页、常驻 `sstatus.SUM=1`、OpenSBI、Goldfish RTC、64 KiB DMA VirtIO-MMIO）与 **LoongArch64**（DMW0/DMW1 + PGDL `lddir/ldpte` TLB 重填、LS7A RTC、PCIe ECAM + 64 KiB DMA VirtIO-PCI、GED 关机），90%+ 核心代码双架构复用。
   - 动态探测双架构硬件 **ASID**（1023 活动槽位 + `2048` 槽向后移位删除哈希表）；针对 QEMU 9.2.1 LA64 `tlbwr/idxmap=0` SoftMMU 缺陷全路径采用 `invtlb 0x5` + `tlbrd` 保护，并对多页 `munmap/mprotect` 合并单次 `arch_tlb_flush_mm()`；`lmbench lat_ctx` 低至 **16.8~25.6 us（9.9~14.8× Linux 6.12）**。
2. **QEMU TCG 可执行代码帧双端物理隔离（`exec_bmp`）**
   - 在 PMM 中维护独立 `exec_bmp`：`pmm_alloc_exec_page()` 从 RAM 顶端向下独占分配代码帧，`pmm_alloc_page()` 从低地址向上严格绕过 `exec_bmp` 分配栈/堆/页表数据帧，彻底根除 TCG `PAGE_EXEC` 自修改代码（SMC）写保护风暴。
3. **纯叶子汇编容错 `uaccess` + `proc_t` 缓存行 0 叶子汇编系统调用快路径**
   - `.balign 1024` 纯叶子汇编 `arch_uaccess_copy` 取消软件页表预遍历，采用 128B 展开 + 8B 对齐字移位流水线 + `g_uaccess_fixup_pc` 透明缺页修复。
   - `proc_t` 缓存行 0 紧凑打包热字段（单次 4B 联合标志检查），RV64/LA64 `entry.S` 3 寄存器叶子汇编 `_rv_fast_hit`/`_la_fast_hit` 绕过 31 寄存器 `trapframe_t` 与 C 分发直接返回 `getpid/getppid/gettid`：`lmbench syscall_null` 低至 **0.22~0.40 us（7.8~9.8× Linux）**。
4. **单趟 CoW 克隆 + 32 页驻留预缺页 + O(1) 进程/内存加速全家桶**
   - 双架构单趟 `arch_mmu_clone_cow_range()` + O(1) VMA 尾插 + 单引用免拷贝提权（32.3%~33.4% 零拷贝提权）；**8 MiB 2-Way RO 页缓存** + **按需只读 ELF** + **32 页驻留预缺页**（缺页陷阱锐减 **42%~65%**）；**64 MiB LIFO 热页栈** + **`kstack` 16 槽 Slab** + **双级活动进程/僵尸位图** + **O(1) 线程免切页表退出**。`proc_exec` 达 **25.0× Linux**，`pthread_createjoin` 达 **29.5× Linux**，`libcbench` 达 **182.07（超目标 +50.33）**。
5. **64 MiB 双层 LRU-2 块缓存 + 直达用户态 EXT4/tmpfs + 2 MiB 步幅区间分配**
   - `ext4_read_user/write_user`、64 KiB DMA 聚合缓冲、每 vnode **2 MiB 步幅 `alloc_goal_pblk`**（消除 4 进程并发写碎片）、Extent 自动合并、定向 `ext4_sync_vnode()`、128 槽代次失效路径缓存 `g_dcache`、`file/fdt` 对象池与 64 位字移位非对齐 `memcpy`。`iozone` 4 进程顺序读飙升至 **718.5 MB/s（54.7× 官方基线）**，`freaders` 达 **2,847 MB/s**，`fs_0k_create` 达 **54.6K /s（17.4× Linux）**，924 万次块缓存访问命中率 **97.6%~97.8%**。
6. **双级汇总位图 EEVDF + 512 桶等待队列 + 自适应 `NO_HZ_FULL` + 24 ms 云端防切片**
   - 32 位汇总 + 64 位叶子位图 + O(1) 1/2 任务零除法 EEVDF 快路径 + 512 桶侵入式双向 FIFO 等待队列 + 直接任务切换 `sched_switch_out()`；自适应 `NO_HZ_FULL`（单任务 100 ms / 多任务 1 ms）与 **24 ms 时间片**（保留 4 ms `io_boost`）消除慢 CPU 上 4 路切片自踩，RV64 `4 freaders` 提速 **3.27×**（`317` → `1,036 MB/s`）。
7. **混合 Halt-Poll 空闲（PM QoS + 2 ms 提前唤醒）+ 内核长循环硬实时抢占**
   - `/dev/cpu_dma_latency` PM QoS + 三段式混合 Halt-Poll（`<=5 ms` RT 尾段 C0 轮询；长 RT 睡眠先 `wfi/idle` 至到期前 2 ms 唤醒再 C0 轮询；非 RT 仅 250 us）+ `5 us` 零 slack 定时 + 页表释放/CoW/`tmpfs` 长循环 `sched_cond_resched_rt()` 检查点：`cyclictest STRESS_P1` 最大延迟低至 **103 us（LA64，低 67.6× Linux）** 与 **157 us（RV64，低 34.2× Linux）**，四组得分 **31.05（超目标 +13.05）**。
8. **事件驱动双栈环回网络（`AF_UNIX` 限幅 + 监听者清理让渡）与活性感知 LTP 封顶**
   - 零协议头双栈环回（`AF_INET`/`AF_INET6`/`AF_UNIX`，`TCP_MAXSEG=32768`）配合 `AF_UNIX` 64 KiB 限幅与 `listener_pid` EOF 清理让渡（根治 24 ms 切片下 `iperf3` 竞态）：`iperf` 达 **13.40 Gbps**，`netperf TCP_CRR` 达 **26.8× Linux**；基于 `console_user_bytes()` 的**活性感知看门狗** + `cap_bset` 继承使 LTP 双 libc 组合计达 **10,569 / 10,686**（`25,993` TPASS），稳破 10,000 满分封顶线。

---

## 快速构建（离线可复现）

使用大赛官方评测镜像在完全断网环境下约 **2 秒**即可零警告完成双架构构建，根目录生成 ELF64 内核 `kernel-rv`（`2.3 MiB`）与 `kernel-la`（`2.5 MiB`）：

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

## 双架构全 10 大评测套件实测成绩总览

在官方评测容器（`docker.educg.net/cg/os-contest:20250624`，QEMU 9.2.1，`-m 1024 -smp 2`）下，使用未修改官方 `sdcard-rv.img` / `sdcard-la.img` 单次启动串行跑完全部 10 大套件并**主动正常关机（RV64 `10m 30s` / LA64 `10m 0s`，零警告、零泄漏、退出码 `0`）**：

| 评测套件 | 目标高分基准 | RV64 (musl / glibc) | LA64 (musl / glibc) | **AstraOS 四组合计** | 相对目标差值 |
| --- | ---: | :---: | :---: | ---: | ---: |
| **固定满分项**（`basic` / `busybox` / `lua` / `libctest-musl`） | `1094.00` | `547.00`（全满分） | `547.00`（全满分） | **`1094.00`** | `0.00` ✓ |
| **`lmbench`**（38/38 项全通过，`syscall_null 0.22us`） | `223.73` | `71.38` / `69.75` | `70.33` / `68.83` | **`280.29`** | **`+56.56`** |
| **`iozone`**（20/20 项全通过，顺序读 718.5 MB/s） | `155.21` | `39.55` / `39.54` | `39.70` / `39.73` | **`158.52`** | **`+3.31`** |
| **`libcbench`**（27/27 项全通过，线程 29.5× Linux） | `131.74` | `47.40` / `43.61` | `46.66` / `44.40` | **`182.07`** | **`+50.33`** |
| **`iperf`**（6/6 项全通过，最高 13.40 Gbps） | `40.70` | `10.58` / `10.36` | `10.62` / `10.68` | **`42.24`** | **`+1.54`** |
| **`netperf`**（5/5 项全通过，TCP_CRR 26.8× Linux） | `34.92` | `9.70` / `9.61` | `9.57` / `9.29` | **`38.17`** | **`+3.25`** |
| **`cyclictest`**（4/4 项全通过，满压 103~157 us） | `18.00` | `7.65` / `7.78` | `7.74` / `7.88` | **`31.05`** | **`+13.05`** |
| **6 项性能评测小计 / 非 LTP 总分** | `604.30 / 1698.30` | `366.91`（性能） | `365.43`（性能） | **`732.34 / 1826.34`** | **`+128.04`** |
| **`ltp`**（musl `10,569` / glibc `10,686`，`25,993` TPASS） | `1000.00` | `5283` / `5338` passed | `5286` / `5348` passed | **`1000.00`** | `满分封顶` |
| **预计综合总分（Rank Score）** | **`2698.30`** | ✅ `exit=0` | ✅ `exit=0` | **`2826.34`** | **`+128.04`** |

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
    ├── design.md           # 详细内核设计文档（架构、八大底层优化技法、调试攻关、演进验证）
    ├── progress.pptx       # 16 页进展汇报与答辩演示幻灯片（含 7 张高分辨率数据可视化图）
    ├── demo.mp4            # 双架构离线构建与真机(QEMU)运行演示视频
    └── results/            # 双架构全量测试结果与遥测报告
```

- [详细内核设计与实现文档（含八大底层性能技法详解）](docs/design.md)
- [双架构全 10 大套件测试与遥测报告](docs/results/README.md)
- [16 页进展汇报与答辩演示幻灯片](docs/progress.pptx)
- [作品演示视频](docs/demo.mp4)
