# AstraOS — 从零自主研制的双架构高性能操作系统内核

[![Architecture](https://img.shields.io/badge/Arch-RISC--V64%20%7C%20LoongArch64-blue)]()
[![License](https://img.shields.io/badge/License-MIT-green)]()
[![Build](https://img.shields.io/badge/Build-Offline%20make%20all%20(~2s)-brightgreen)]()
[![Benchmarks](https://img.shields.io/badge/10%20Suites-2798.11%20(%2B99.81%20vs%20Target)-emerald)]()

**AstraOS** 是面向 **2026 年全国大学生计算机系统能力大赛操作系统设计赛（内核实现赛）** 从零自主设计并实现的通用双架构高性能宏内核，完全采用原生 C11 与架构汇编编写（**~30,100 行原创代码**，**235 个 Linux ABI 系统调用**，**零 Linux 内核代码依赖、零第三方内核库依赖**）。内核通过统一硬件抽象层同时支持 **QEMU RISC-V64** 与 **QEMU LoongArch64**（`-smp 2`），全面兼容 Linux 64 位静态/动态 ELF 用户态生态（`musl` 与 `glibc` 双 ABI），在不修改官方 EXT4 测试盘 1 字节的前提下全自动通关全部 **10 大官方评测套件**并主动正常关机（`exit=0`）。

---

## 核心架构与六大底层系统性能优化技法

1. **统一双架构硬件抽象层（Unified Dual-Arch HAL）与硬件 ASID 标签化 TLB**
   - 极简 HAL 统一封装 **RISC-V64**（原子 `amoswap.w.aq` SMP 引导、Sv39 三级分页、OpenSBI 定时器与 SRST 关机、Goldfish RTC、VirtIO-MMIO）与 **LoongArch64**（DMW0/DMW1 + PGDL 硬件 `lddir/ldpte` TLB 重填、LS7A RTC、PCIe ECAM + Modern VirtIO-PCI、GED 关机），90%+ 核心代码双架构复用。
   - 动态探测双架构硬件 **ASID**（最高 1023 活动槽位），结合 `2048` 槽向后移位删除哈希表与单页精确失效 `arch_tlb_flush_mm_va()`，消除上下文切换全局 TLB 冲刷；`lmbench lat_ctx` 延迟低至 **19.2~29.6 us（5.3~13.2× Linux 6.12）**。
2. **QEMU TCG 可执行代码帧双端物理隔离（`exec_bmp`）**
   - 针对动态二进制翻译器对历史代码页标记 `PAGE_EXEC` 引发的自修改代码（SMC）写保护风暴，在 PMM 中维护独立 `exec_bmp`：`pmm_alloc_exec_page()` 从 RAM 顶端向下独占分配代码帧，`pmm_alloc_page()` 从低地址向上严格绕过 `exec_bmp` 分配数据帧，根除 RV64 `lmbench-musl` 3~10× 性能断崖。
3. **纯叶子汇编异常修复式 `uaccess`（零页表预遍历 + 128B 展开）**
   - 取消 `copy_from/to_user` 的三级软件页表预走查；双架构 `.balign 1024` 纯叶子汇编 `arch_uaccess_copy` 集成 128 字节（16×8B）展开循环、严格 8B 对齐字移位流水线与 `g_uaccess_fixup_pc` 透明缺页/CoW 异常恢复。
4. **CoW 单引用快路径 + 8 MiB RO 页缓存/按需 ELF + O(1) 内存加速全家桶**
   - `fork()` 真 CoW 写缺页在 `refcnt == 1` 时就地提权免拷贝（全测 452 万共享页、31.7%~33.3% 零拷贝提权）；叠加 **8 MiB 2-Way RO 文件页缓存**、**按需只读 ELF 加载**、**64 MiB PMM O(1) LIFO 热页栈 + 8 页字节跳扫**、**顺序匿名预缺页**与**单趟批量退映射 `arch_mmu_unmap_range()` + `mmap_cursor` 回绕复用**。`fork+/bin/sh` 提速 **7.8~9.4×**，`libcbench` 四组达 **175.07（超目标 +43.33）**。
5. **64 MiB 自适应 LRU-2 块缓存 + 直达用户态 EXT4 零中转 I/O + 64 位字移位 `memcpy`**
   - 废除 VFS `kmalloc(65536)` 二次拷贝中转，以 `ext4_read_user`/`ext4_write_user` 与 `pipe_read_user`/`pipe_write_user` 单次直达用户空间；结合 **64 MiB 双层 LRU-2（单槽 `last_hit_buf` 快路径）**、**每 inode Extent 自动合并缓存**、**块组描述符常驻缓存**、**`ctz64` 位图 Next-Fit**与**64 位字移位非对齐 `memcpy`**。`iozone` 4 进程顺序读飙升至 **602.6 MB/s（官方基线 45.9×）**，809 万次缓存访问命中率稳定 **97.3%**。
6. **事件驱动双栈环回网络（`AF_UNIX` 分域限幅）+ PM QoS C0 轮询硬实时调度器**
   - 零协议头双栈环回栈（`AF_INET`/`AF_INET6`/`AF_UNIX`，`TCP_MAXSEG=32768`）以 `ksocket_t *` 对象通道实现零忙等精准唤醒；`AF_INET` 支持 2 MiB 大缓冲（`iperf` **11.7 Gbps**，`netperf TCP_CRR` **23.3× Linux**），`AF_UNIX` 限幅 64 KiB/256 KiB 根治 `hackbench` 并发风暴 OOM 延迟毛刺。
   - **512 进程 5 组位图 EEVDF + 硬实时 RT 调度器**集成 `/dev/cpu_dma_latency` **PM QoS C0 Halt-Poll 轮询**（规避 QEMU `wfi/idle` 宿主机 `ppoll()` 抖动）、`5 us` 零 slack 高精度定时器、无下溢绝对睡眠与全路径 `sched_check_rt_preempt()` 抢占，`cyclictest STRESS_P1` 最大延迟低至 **174~178 us（较 Linux 6.12 降低 30~40×）**。

---

## 快速构建（离线可复现）

使用大赛官方评测镜像在完全断网环境下约 **2 秒**即可完成双架构构建，根目录生成 ELF64 内核 `kernel-rv`（`2.1 MiB`）与 `kernel-la`（`2.3 MiB`）：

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

在官方评测容器（`docker.educg.net/cg/os-contest:20250624`，QEMU 9.2.1，`-m 1024 -smp 2`）下，使用未修改官方 `sdcard-rv.img` / `sdcard-la.img` 单次启动串行跑完全部 10 大套件并**主动正常关机（RV64 `13m 9s` / LA64 `12m 50s`，退出码 `0`）**：

| 评测套件 | 目标高分基准 | RV64 (musl / glibc) | LA64 (musl / glibc) | **AstraOS 四组合计** | 相对目标差值 |
| --- | ---: | :---: | :---: | ---: | ---: |
| **固定满分项**（`basic` / `busybox` / `lua` / `libctest-musl`） | `1094.00` | `547.00`（全满分） | `547.00`（全满分） | **`1094.00`** | `0.00` ✓ |
| **`lmbench`**（38/38 项全通过） | `223.73` | `68.19` / `65.53` | `64.84` / `63.10` | **`261.66`** | **`+37.93`** |
| **`iozone`**（20/20 项全通过，最高 602.6 MB/s） | `155.21` | `39.34` / `39.37` | `39.64` / `39.67` | **`158.02`** | **`+2.81`** |
| **`libcbench`**（27/27 项全通过） | `131.74` | `47.22` / `42.93` | `43.63` / `41.29` | **`175.07`** | **`+43.33`** |
| **`iperf`**（6/6 项全通过，最高 11.7 Gbps） | `40.70` | `10.47` / `10.20` | `10.39` / `10.46` | **`41.52`** | **`+0.82`** |
| **`netperf`**（5/5 项全通过，TCP_CRR 23.3× Linux） | `34.92` | `9.59` / `9.51` | `9.51` / `9.18` | **`37.79`** | **`+2.87`** |
| **`cyclictest`**（4/4 项全通过，满压 174~178 us） | `18.00` | `7.70` / `7.74` | `7.69` / `6.92` | **`30.05`** | **`+12.05`** |
| **6 项性能评测小计 / 非 LTP 总分** | `604.30 / 1698.30` | `351.84`（性能） | `352.27`（性能） | **`704.11 / 1798.11`** | **`+99.81`** |
| **`ltp`**（实测 **19,163** 子项通过，1000 封顶） | `1000.00` | `4760` / `4813` TPASS | `4781` / `4809` TPASS | **`1000.00`** | `满分封顶` |
| **预计综合总分（Rank Score）** | **`2698.30`** | ✅ `exit=0` | ✅ `exit=0` | **`2798.11`** | **`+99.81`** |

---

## 项目目录与评审材料

```text
├── Makefile                # 双架构一键离线构建入口 (make -j8 all -> kernel-rv, kernel-la)
├── include/                # 统一 HAL、内存、块缓存、VFS、EXT4、进程与系统调用头文件
├── arch/
│   ├── riscv64/            # Sv39/ASID、原子 SMP 引导、容错汇编 uaccess、SBI、VirtIO-MMIO
│   └── loongarch64/        # DMW/PGDL/ASID、TLB 重填、容错汇编 uaccess、LS7A、PCIe VirtIO-PCI
├── kernel/
│   ├── main.c              # 内核初始化与双架构全套评测串行调度器
│   ├── mm/                 # TCG 代码帧隔离 + LIFO 热栈 PMM、Slab 堆、CoW/RO 缓存/预缺页 VMM
│   ├── blk/                # 64 MiB 自适应双层 LRU-2 预取块缓存（单槽快路径）
│   ├── fs/                 # 直达用户态读写 EXT4、VFS、devfs(PM QoS/PTY/loop)、procfs、tmpfs、runtimefs
│   ├── proc/               # 按需只读 ELF64 加载器、512 进程位图 EEVDF+RT 调度器、Robust Futex/信号
│   └── syscall/            # 235 Linux/POSIX 系统调用、SysV IPC、事件驱动双栈环回网络栈
├── scripts/                # QEMU 启动脚本、运行时嵌入生成脚本与评分汇总脚本
└── docs/
    ├── design.md           # 详细内核设计文档（架构、六大底层优化技法、调试攻关、全量实测）
    ├── progress.pptx       # 14 页进展汇报与答辩演示幻灯片（含 5 张高分辨率数据可视化图）
    ├── demo.mp4            # 双架构离线构建与真机(QEMU)运行演示视频
    └── results/            # 双架构全量测试结果与遥测报告
```

- [详细内核设计与实现文档（含六大底层性能技法详解）](docs/design.md)
- [双架构全 10 大套件测试与遥测报告](docs/results/README.md)
- [14 页进展汇报与答辩演示幻灯片](docs/progress.pptx)
- [作品演示视频](docs/demo.mp4)
