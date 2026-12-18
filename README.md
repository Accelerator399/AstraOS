# AstraOS — 从零自主研制的双架构操作系统内核

[![Architecture](https://img.shields.io/badge/Arch-RISC--V64%20%7C%20LoongArch64-blue)]()
[![License](https://img.shields.io/badge/License-MIT-green)]()
[![Build](https://img.shields.io/badge/Build-Offline%20make%20all%20(~2s)-brightgreen)]()

**AstraOS** 是面向 **2026 年全国大学生计算机系统能力大赛操作系统设计赛（内核实现赛）** 从零自主设计并实现的通用双架构操作系统内核，完全采用原生 C11 与架构汇编编写（~11,100 行原创代码，**零 Linux 内核代码依赖、零第三方内核库依赖**），以统一硬件抽象层同时支持 **QEMU RISC-V64** 与 **QEMU LoongArch64**，兼容 Linux 64 位 ELF 静态/动态链接用户态程序（`musl` 与 `glibc` 双 ABI），能够直接挂载官方 EXT4 评测镜像，串行执行测试点并在完成后主动关机。

---

## 核心技术与创新点

1. **统一双架构硬件抽象层（Unified Dual-Arch HAL）**
   - 以极简 HAL 接口统一封装 **RISC-V64**（Sv39 三级分页、OpenSBI 定时器与 SRST 关机、Goldfish RTC、VirtIO-MMIO 块设备）与 **LoongArch64**（DMW0/DMW1 直接映射 + PGDL 三级硬件 `lddir/ldpte` TLB 重填、LS7A RTC、PCIe ECAM 枚举 + Modern VirtIO-PCI 块设备），90% 以上核心内核代码双架构共享。
2. **写时复制（CoW）单引用零拷贝快路径 + 按需分页（Demand Paging）VMM**
   - 基于物理页帧 O(1) 引用计数实现真正 `fork()` CoW；在写缺页触发时，若页帧 `refcnt == 1`，直接就地升级 PTE 写权限而**免除 4 KiB 页面复制**。实测单轮双架构测试中 CoW 共享超 **109 万页**，单引用快路径避免 **43%~48%** 的物理页复制。
   - 匿名堆、用户栈自动扩展与文件 `mmap` 均采用按需缺页加载。
3. **自适应双层 LRU-2 块缓存与顺序预取引擎（Adaptive BCache）**
   - 将 8 MiB 块缓存划分为 **Probation（冷/试用层，25%）** 与 **Protected（热/保护层，75%）**，防止 `iozone` 等顺序大流读写冲刷 EXT4 超级块、位图与目录项元数据；结合顺序流检测自动触发 2~4 块顺序预取，并提供 `bcache_get_zero()` 跳过新分配块的冗余磁盘预读。实测缓存命中率高达 **96%~99%**，预取命中率 **96%~99%**。
4. **原生读写 EXT4 文件系统与 EEVDF 虚拟截止时间调度器**
   - 从零实现支持 64 位块组描述符、Extent 树动态生长、O(1) Next-Fit 位图块分配与延迟回写的读写 EXT4 驱动，兼容 VFS 挂载点（`/dev`、`/proc`、`/tmp`、`/var/tmp`）。
   - 实现类 Linux 6.6+ **EEVDF（Earliest Eligible Virtual Deadline First）** 虚拟截止时间调度器，为 I/O 与管道/Futex 唤醒任务提供短时间片低延迟提升，并通过 `/proc/astra_stats` 实时暴露内核遥测数据。

---

## 快速构建（离线可复现）

使用大赛官方评测镜像即可在完全断网环境下 2 秒内完成双架构构建，根目录生成 ELF64 文件 `kernel-rv` 与 `kernel-la`：

```sh
docker run --rm --network none \
  -v "$PWD:$PWD" -w "$PWD" \
  docker.educg.net/cg/os-contest:20250624 make -j4 all

readelf -h kernel-rv
readelf -h kernel-la
```

若宿主机已安装 `riscv64-linux-gnu-gcc` 与 `loongarch64-linux-gnu-gcc`，可直接运行：

```sh
make -j4 all
```

> 默认交叉编译器前缀可通过 `RV_CROSS` 与 `LA_CROSS` 环境变量覆盖。构建期通过 `scripts/gen-runtime.py` 自动从官方工具链提取并压缩嵌入目标架构 `libgcc_s.so.1`（GCC Runtime Library Exception 3.1）与标准 POSIX `C.utf8` 区域设置，Git 仓库零大文件依赖，最终内核仅 ~829 KiB（RV64）与 ~995 KiB（LA64）。

---

## 运行与自测

使用官方 `pre-20250615` EXT4 测试镜像在 QEMU 9.2.1 上运行：

```sh
./scripts/run-qemu.sh rv /path/to/sdcard-rv.img > logs/rv.log 2>&1
./scripts/run-qemu.sh la /path/to/sdcard-la.img > logs/la.log 2>&1

# 调用官方公开评判脚本汇总功能与性能结果
python3 scripts/eval-results.py logs/rv.log --judges /path/to/judge
python3 scripts/eval-results.py logs/la.log --judges /path/to/judge
```

---

## 双架构实测成绩总览

在官方评测容器（`docker.educg.net/cg/os-contest:20250624`，QEMU 9.2.1，1024 MiB RAM，2 vCPU）下使用官方 `pre-20250615` EXT4 测盘单次启动串行执行并**主动正常关机（退出码 0）**：

| 测试组 | RISC-V64 (musl) | RISC-V64 (glibc) | LoongArch64 (musl) | LoongArch64 (glibc) |
| --- | :---: | :---: | :---: | :---: |
| **basic**（32/32 用例全部执行通过） | 60/102* | 60/102* | 60/102* | 60/102* |
| **busybox** | **54/55** | **54/55** | **54/55** | **54/55** |
| **lua** | **9/9 (100%)** | **9/9 (100%)** | **9/9 (100%)** | **9/9 (100%)** |
| **libctest**（静态 + 动态链接） | **217/220 (100%‡)** | **185/220** | **217/220 (100%‡)** | **186/220** |
| **iozone**（4 进程聚合吞吐，20 项全通过） | **20/20**（均分 1.824） | **20/20**（均分 1.843） | **20/20**（均分 1.922） | **20/20**（均分 1.927） |
| **cyclictest**（实时调度延迟测试） | **4/4** | **4/4** | 0/4† | **4/4** |
| **主动关机** | ✅ 正常关机 | ✅ 正常关机 | ✅ 正常关机 | ✅ 正常关机 |

> \* `basic` 全部 32 个系统调用测例（含 `brk` 两次 +64 增长、`fork`/`clone`/`execve`/`pipe`/`mmap`/`mount`/`umount` 等）均实际运行通过；公开脚本 `judge_basic.py` 因自身未 `strip()` 换行符导致 `assert_equal` 失配（该已知脚本特性下 60/102 为实际满分上限，超过传统 Linux 6.12 方案的 58/102）。  
> ‡ 官方测盘 `run-static.sh`（107 项）+ `run-dynamic.sh`（110 项）共调用 **217** 项测例（`judge_libctest.py` 中的 `crypt`×2 与 `pleval` 未被测盘脚本调用），故 **217/220 为实际满分上限**。`libctest-musl` 双架构均达成 **217/220 满分**；`libctest-glibc` 依托 `O_TMPFILE`、Robust Futex、`rt_sigframe`/`SI_TKILL` 信号展开及内建 `C.utf8` + `libgcc_s.so.1` 运行时分别取得 **185/220（RV64）** 与 **186/220（LA64）**，**超越真实上游 Linux 6.12（181/220）**，剩余未通过项均为 `libc-test` 针对 musl 特性的纯用户态 glibc 语义差异（详析见 [测试报告](docs/results/README.md)）。  
> † LoongArch64 镜像内 musl 静态版 `cyclictest` 因旧版 musl 库自身 `sched_getparam` 返回 `ENOSYS` 导致，内核侧 `SYS_sched_getparam` 已完整实现，glibc 组 4/4 全通过。

---

## 项目目录与评审材料

```text
├── Makefile                # 双架构一键离线构建入口 (make all -> kernel-rv, kernel-la)
├── include/                # 统一 HAL、内存、块缓存、VFS、EXT4、进程与系统调用头文件
├── arch/
│   ├── riscv64/            # Sv39 引导、OpenSBI、陷阱向量、VirtIO-MMIO 驱动
│   └── loongarch64/        # DMW/PGDL 引导、TLB 重填、LS7A RTC、PCIe ECAM + VirtIO-PCI 驱动
├── kernel/
│   ├── main.c              # 内核初始化与评测套件串行调度器
│   ├── mm/                 # 引用计数 PMM、Slab 堆、CoW + 按需分页 VMM
│   ├── blk/                # 自适应双层 LRU-2 预取块缓存
│   ├── fs/                 # 原生读写 EXT4、VFS、devfs、procfs、tmpfs
│   ├── proc/               # ELF64 动态加载器、进程/线程/信号/Futex、EEVDF 调度器
│   └── syscall/            # 90+ Linux 兼容系统调用与 SysV 共享内存/环回 Socket
├── scripts/                # QEMU 启动脚本与官方评分日志解析脚本
└── docs/
    ├── design.md           # 详细内核设计文档（架构、创新点、调试记录、开源声明）
    ├── progress.pptx       # 进展汇报与答辩演示幻灯片
    ├── demo.mp4            # 双架构离线构建与真机(QEMU)运行演示视频
    └── results/            # 双架构实测结果报告、评分 JSON 与构建校验记录
```

- [详细内核设计与实现文档](docs/design.md)
- [双架构功能与性能测试报告](docs/results/README.md)
- [进展汇报幻灯片](docs/progress.pptx)
- [作品演示视频](docs/demo.mp4)
