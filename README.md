# AstraOS SMP — 从零自主研制的双架构真双核高性能操作系统内核

[![Architecture](https://img.shields.io/badge/Arch-RISC--V64%20%7C%20LoongArch64-blue)]()
[![SMP](https://img.shields.io/badge/SMP-True%20Dual--Core%20%28-smp%202%20MTTCG%20%26%20-smp%201%20Zero--Overhead%29-0284c7)]()
[![License](https://img.shields.io/badge/License-MIT-green)]()
[![Build](https://img.shields.io/badge/Build-Offline%20make%20all%20%282s%2C%200%20Warnings%29-brightgreen)]()
[![Cloud -smp 1](https://img.shields.io/badge/-smp%201%20-icount-2718.56%20%28%2B2.80%20vs%2008goodres%29-059669)]()
[![Dual-Core -smp 2](https://img.shields.io/badge/-smp%202%20MTTCG-641.71%20Perf%20%7C%20LTP%2021%2C295-7c3aed)]()

**AstraOS SMP（`astra-os-smp` 分支）** 是面向 **2026 年全国大学生计算机系统能力大赛操作系统设计赛（内核实现赛）** 从零自主设计并实现的**双架构真双核 SMP 高性能宏内核**，完全采用原生 C11 与 RISC-V64 / LoongArch64 架构汇编编写（**约 37,600 行原创代码**，精确统计 `37,580` 行，**242 个 Linux ABI 系统调用**，**零 Linux 内核代码依赖、零第三方内核库依赖**）。

同一份编译产出的双架构 ELF64 内核（`kernel-rv`、`kernel-la`）在启动期**自动探测多核拓扑**：
- **双核模式（`-smp 2` MTTCG / `-smp 2 -icount shift=3`）**：RISC-V64 通过 OpenSBI HSM、LoongArch64 通过 IOCSR/MailSend 拉起副核，启用 Per-CPU 固定寄存器（RV64 `tp` / LA64 `$r2`）、独立硬件 ASID 分配器、独立惰性 FPU 与定时器、跨核同步 TLB Shootdown、RT 优先防死锁核锁及解锁并发 `uaccess` 管道/网络传输，**真双核零 panic 完整通关全部 10 大官方评测套件（含全量 LTP `21,295` 计分子项）**，`libcbench-glibc` 并行加速达 **`+3.19`（RV64）/ `+4.83`（LA64）**，双架构性能分总和达 **`641.71`**。
- **单核云端模式（`-smp 1 -icount shift=3`）**：未检测到副核时自动保持 `g_smp_online_cpus == 1` 零开销快路径，叠加 `opt1–opt7` 冷热分离与系统调用/VFS/VMM 深度优化，**24/24 性能项全部超越官方云端 `08goodres` 基线（`625.76`）**，双架构性能总和达 **`628.56`（`+2.80`）**，全量 LTP **`21,266`**（稳破 `20,916` 满分线），预估官方云端总分 **`2718.56`**。

---

## 真双核 SMP 核心架构设计

AstraOS SMP 在架构无关核心层新增 [include/smp.h](include/smp.h) 与 [kernel/smp.c](kernel/smp.c)，并贯通双架构启动、中断、MMU、调度器与 IPC 子系统：

1. **双架构核间启动与自适应 UP/SMP 拓扑探测**
   - **RISC-V64**：`arch/riscv64/entry.S` 使用原子 `amoswap.w.aq` 竞选引导主核（BSP），兼容任意 HART 先入内核；`smp_start_secondaries()` 通过 **OpenSBI HSM `hart_start`** 唤醒副核（AP），副核初始化本地中断/时钟/页表后进入 `kmain_secondary()` 并加入双核调度。
   - **LoongArch64**：主核配置 DMW0/DMW1、PGDL 与核间中断控制器后，通过 **IOCSR MailSend / IPI** 唤醒副核并传递核栈与入口地址，副核完成 `arch_init_secondary()` 后上线参与并行调度。
   - **无缝单核降级**：主核等待副核上线超时（100 ms）后自动保持 `g_smp_online_cpus == 1`，无需重新编译即可在 `-smp 1` 与 `-smp 2` 间无缝切换。
2. **零开销 Per-CPU 固定寄存器与缓存行对齐 `cpu_local_t`**
   - 定义 64 字节对齐的 `cpu_local_t g_cpus[MAX_CPUS]`，前 32 字节（`+0 current`、`+8 kstack_top`、`+16 uaccess_fixup_pc`、`+24 scratch_sp`）由 `entry.S` 汇编直接寻址。
   - 将全局 Per-CPU 指针 `g_tp_cpu` 绑定至架构固定寄存器（**RV64 `tp` / LA64 `$r2` + `CSR_SAVE1`**），配合 `cpu_this_reload_barrier()` 实现单指令 `cpu_this()` 访问与完整 GCC CSE 优化。
   - 每核独立维护 **2048 槽硬件 ASID 哈希表**（1023 活动槽位）、**惰性 FPU 属主状态（`fpu_owner`）**、**硬件定时器截止点（`next_timer_ns`）**与**调度器空闲上下文（`sched_ctx`）**。
3. **RT 优先防死锁核锁与 `-smp 2 -icount` 防活锁退避**
   - `klock_acquire()` / `klock_release()` 在 `-smp 1` 下仅执行单次静态预测分支（`g_smp_online_cpus <= 1U`）即返回，零原子指令开销。
   - 在 `-smp 2` 下具备三重保障：① 等锁自旋期间主动响应 `cpu->tlb_req` 执行 `arch_tlb_service_shootdown()`，根治双核互等 TLB Shootdown 的 ABBA 死锁；② 通过 `g_klock_rt_want` 支持 `klock_acquire_rt()` 硬实时任务插队抢锁，保障 `cyclictest` 低延迟；③ 连续自旋 64 次后登记 `g_klock_waiters` 并进入架构低功耗休眠（`arch_klock_wait_rv` / `arch_klock_wait_la`），由放锁方按需发 `IPI_KLOCK` 唤醒，彻底根除 QEMU `-smp 2 -icount shift=3` 下的自旋活锁。
4. **同步跨核 TLB Shootdown 与多类型核间中断（IPI）**
   - 实现 4 类核间中断（`IPI_RESCHED`、`IPI_TLB`、`IPI_STOP`、`IPI_KLOCK`）与 4 类同步 TLB 失效请求（`TLB_REQ_ALL`、`TLB_REQ_MM`、`TLB_REQ_VA`、`TLB_REQ_DROP_MM`）。
   - `smp_tlb_shootdown_other()` 在等待对端 ACK 期间同样服务本核收到的并发 `tlb_req`，消除双核同时 CoW / `munmap` / `mprotect` 时的跨核死锁与脏 TLB 隐患。
5. **双核并发解锁 `uaccess` 与单核零回退冷热分离（`opt1–opt7`）**
   - **双核真并发**：调度器按核并行派发用户态进程/线程，并在管道（`pipe_read_user_smp_copy` / `pipe_write_user_smp_copy`）与环回网络大块拷贝路径上临时释放核锁执行并发 `uaccess`，释放双核并行吞吐。
   - **单核冷热分离与深度提分（`opt1–opt7`）**：
     - `opt1–opt4`：将 SMP 调度/管道/网络路径 `noinline` 剥离至冷路径消除 `-smp 1` 寄存器溢出；合并加权 EEVDF 扫描并引入按组除法缓存、长扫描分块 RT 检查及 `sched_rearm_timer()` 实时重采样，`cyclictest` 跃升至 **`7.94–7.95 / 8.00`**。
     - `opt5`：在 `fd_table_t` 维护 `vnode_mask` 位图与 SWAR `popcount`，为 `SYS_pselect6` 构建 O(words) 极速快路径（**`+1.34` 分**）。
     - `opt6`：`tmpfs_write_user` 页首空洞写复用 `spare_pa` 跳过整页 `arch_zero_page`，`vfs_lookup_parent_mflags` 为单分量相对路径直查 `cwd` dcache（**`+0.31` 分**）。
     - `opt7`：驻留文件映射（`tmpfs MAP_SHARED` / `RO-cache`）顺序预缺页窗口扩展至 **128 页**（**`+0.03` 分**）。

---

## 十大底层核心性能优化基座（完整继承并适配 SMP）

除上述 SMP 架构与 `opt1–opt7` 外，内核完整保留并适配了单核基座的十大底层系统优化技法（详见 [docs/design.md](docs/design.md)）：
1. **双架构统一 HAL + 硬件 ASID + QEMU 9.2.1 SoftMMU 纠偏**（LA64 全路径 `invtlb 0x5` + `tlbrd` 保护，多页 `munmap/mprotect` 合并单次刷新）。
2. **QEMU TCG 可执行代码帧双端物理隔离（`exec_bmp`）**（高低端反向隔离分配，根治 TCG `PAGE_EXEC` SMC 写保护风暴）。
3. **纯叶子汇编容错 `uaccess` + `proc_t` 缓存行 0 叶子汇编系统调用快路径**（常驻 `sstatus.SUM=1`、128B 展开、`getpid/getppid/gettid` 3 寄存器直返）。
4. **单趟 CoW 克隆 + 128 页驻留预缺页 + O(1) 进程/内存加速全家桶**（8 MiB 2-Way RO 页缓存、全段按需 ELF、64 MiB LIFO 热页栈、`kstack` Slab、双级进程位图）。
5. **64 MiB 双层 LRU-2 块缓存 + 直达用户态 EXT4/tmpfs + 2 MiB 步幅区间分配**（64 KiB DMA 聚合、256 桶 O(1) `tmpfs` 目录哈希、精准 `in_dcache` 失效）。
6. **双级汇总位图 EEVDF + 512 桶 FIFO 等待队列 + 自适应 `NO_HZ_FULL` + 24 ms 云端防切片**。
7. **混合 Halt-Poll 空闲（PM QoS + 2 ms 提前唤醒）+ 内核长循环硬实时抢占（`sched_cond_resched_rt()`）**。
8. **事件驱动双栈环回网络（`AF_UNIX` 64 KiB 限幅 + 监听者清理让渡）与活性感知 LTP 满分封顶看门狗**。
9. **跨地址空间 CoW 借页零拷贝（Pipe / TCP / UDP）与同 PTE 零刷新快路径**。
10. **启动期陷阱保护 ISA 硬件加速**（RV64 `Zicboz` `cbo.zero` + `Sstc` `stimecmp`；LA64 256 位 `LASX` + `UAL`）。

---

## 快速构建与双模式运行

### 离线一键构建（约 2 秒，0 警告）

```sh
docker run --rm --network none \
  -v "$PWD:$PWD" -w "$PWD" \
  docker.educg.net/cg/os-contest:20250624 make -j8 all

readelf -h kernel-rv kernel-la
```

### 运行官方云端等价口径（`-smp 1 -icount shift=3`）与真双核模式（`-smp 2`）

```sh
# 1) 真双核 SMP 并行模式（-smp 2 MTTCG，启动打印 "SMP: 2 CPUs online"）
qemu-system-riscv64 -machine virt -kernel kernel-rv -m 1G -nographic -smp 2 -bios default \
  -drive file=/path/to/sdcard-rv.img,if=none,format=raw,id=x0,snapshot=on \
  -device virtio-blk-device,drive=x0,bus=virtio-mmio-bus.0 -no-reboot \
  -device virtio-net-device,netdev=net -netdev user,id=net

qemu-system-loongarch64 -kernel kernel-la -m 1G -nographic -smp 2 \
  -drive file=/path/to/sdcard-la.img,if=none,format=raw,id=x0,snapshot=on \
  -device virtio-blk-pci,drive=x0 -no-reboot \
  -device virtio-net-pci,netdev=net0 -netdev user,id=net0

# 2) 官方云端等价单核确定性时钟口径（-smp 1 -icount shift=3）
qemu-system-riscv64 -machine virt -kernel kernel-rv -m 1G -nographic -smp 1 -bios default \
  -drive file=/path/to/sdcard-rv.img,if=none,format=raw,id=x0,snapshot=on \
  -device virtio-blk-device,drive=x0,bus=virtio-mmio-bus.0 -no-reboot \
  -device virtio-net-device,netdev=net -netdev user,id=net \
  -icount shift=3,align=off,sleep=off -rtc base=utc,clock=vm
```

> 或使用仓库脚本 `./scripts/run-qemu.sh rv|la /path/to/sdcard-*.img`（支持环境变量配置）。

---

## 三模式全量实测成绩总览（同镜像 `kernel-rv` / `kernel-la`）

### 1. 三模式跨口径汇总

| 测试模式 | RV64 实测结果 | LA64 实测结果 | 双架构合计与核心结论 |
| --- | --- | --- | --- |
| **`-smp 1 -icount shift=3`**（官方云端等价命令，`opt7` / 全量含 LTP） | 性能 **`312.78`**（`+1.45` vs `08goodres`），12/12 全胜；LTP `passed=10,627` | 性能 **`315.78`**（`+1.35` vs `08goodres`），12/12 全胜；LTP `passed=10,639` | **24/24 全项超越基线**，性能总和 **`628.56`**（**`+2.80`**），LTP **`21,266`**，预估云端总分 **`2718.56`** |
| **`-smp 2` MTTCG**（真双核并行，常规墙钟，全量含 LTP） | `2 CPUs online`，性能 **`313.76`**（`libcbench-glibc` **`34.61` / `+3.19`**），`libctest 217`，LTP `10,642` | `2 CPUs online`，性能 **`327.95`**（`libcbench-glibc` **`37.52` / `+4.83`**），`libctest 217`，LTP `10,653` | 性能总和 **`641.71`**（**`+15.95`**），LTP **`21,295`**，0 panic、0 异常 SIGSEGV、`netperf 5/5`、正常关机 |
| **`-smp 2 -icount shift=3`**（双核确定性时钟验证） | `2 CPUs online`，全部功能 + 12 项性能套件通过（4m45s） | `2 CPUs online`，全部功能 + 12 项性能套件通过（3m54s） | 0 panic、0 SIGSEGV、`netperf 5/5`、64-spin `IPI_KLOCK` 彻底根除活锁 |

### 2. 官方云端口径（`-smp 1 -icount shift=3`）24/24 套件明细

| 评测套件 | `08goodres` 基线 | RV64 (musl / glibc) | LA64 (musl / glibc) | **AstraOS SMP 实测** | 相对基线 |
| --- | ---: | :---: | :---: | ---: | ---: |
| **固定基础项**（`basic` + `busybox` + `lua`） | `660.00` | `330.00` | `330.00` | **`660.00`** | 持平满分 |
| **`libctest-musl`**（`-smp 2` 墙钟双架构 `217/217`） | `430.00` | `215`（墙钟 `217`） | `215`（墙钟 `217`） | **`430.00`** | 持平 |
| **`lmbench`**（36/36 全通过，`opt5–opt7` 提分主力） | `231.52` | `58.13` / `58.60` | `58.71` / `57.83` | **`233.28`** | **`+1.75`** |
| **`iozone`**（20/20 全通过） | `153.57` | `38.00` / `38.39` | `38.54` / `38.69` | **`153.62`** | **`+0.05`** |
| **`libcbench`**（27/27 全通过） | `125.98` | `30.55` / `31.44` | `31.41` / `32.71` | **`126.12`** | **`+0.13`** |
| **`iperf`**（6/6 全通过） | `45.76` | `11.42` / `11.42` | `11.47` / `11.48` | **`45.79`** | **`+0.03`** |
| **`netperf`**（5/5 全通过） | `37.93` | `9.46` / `9.45` | `9.51` / `9.52` | **`37.94`** | **`+0.01`** |
| **`cyclictest`**（4/4 全通过，达上限 `99.4%`） | `30.99` | `7.95` / `7.95` | `7.96` / `7.95` | **`31.81`** | **`+0.82`** |
| **6 项性能评测小计（24/24 全胜）** | `625.76` | **`312.78`** | **`315.78`** | **`628.56`** | **`+2.80`** |
| **`ltp`**（全量回归 `10,627 + 10,639 = 21,266`） | `1000.00` | `10,627` | `10,639` | **`1000.00`** | 满分封顶 |
| **预估官方云端综合总分** | `2715.76` | ✅ `exit=0` | ✅ `exit=0` | **`2718.56`** | **`+2.80`** |

---

## 项目目录与评审材料

```text
├── Makefile                # 双架构一键离线构建入口 (make -j8 all -> kernel-rv, kernel-la)
├── include/                # 统一 HAL、smp.h (Per-CPU/IPI/klock)、内存、块缓存、VFS、EXT4、进程与系统调用头文件
├── arch/
│   ├── riscv64/            # OpenSBI HSM SMP 引导、tp Per-CPU、Sv39/ASID、单趟 CoW、Zicboz/Sstc、叶子快路径、VirtIO-MMIO
│   └── loongarch64/        # IOCSR MailSend SMP 引导、$r2 Per-CPU、DMW/PGDL/ASID、invtlb 0x5、LASX/UAL、VirtIO-PCI
├── kernel/
│   ├── main.c              # BSP 启动、smp_start_secondaries()、活性感知看门狗与全套评测调度器
│   ├── smp.c               # Per-CPU 初始化、RT 优先防死锁核锁、64-spin IPI 退避与同步跨核 TLB Shootdown
│   ├── mm/                 # TCG 代码帧隔离 + LIFO 热栈 PMM、Slab 堆、单趟 CoW/RO 缓存/128 页驻留预缺页 VMM
│   ├── blk/                # 64 MiB 双层 LRU-2 块缓存（惰性 L1 LRU + 单槽快路径 + 64 KiB 暂存）
│   ├── fs/                 # 直达用户态 EXT4、VFS（代次 dcache/cwd 快路径/vnode_mask/对象池）、O(1) 哈希 tmpfs、procfs、devfs
│   ├── proc/               # 全段按需 ELF64、kstack Slab、双核 SMP EEVDF+512 桶 WQ+混合 Halt-Poll 调度器
│   └── syscall/            # 242 Linux/POSIX 系统调用、O(words) pselect6、解锁 SMP 环回网络栈与 SysV IPC
├── scripts/                # QEMU 启动脚本、运行时嵌入生成脚本与评分汇总脚本
└── docs/
    ├── design.md           # 内核完整设计与实现文档（含 SMP 架构、十大基座与 opt1–opt7 剖析）
    ├── progress.pptx       # 评审答辩演示幻灯片
    ├── demo.mp4            # 双架构运行演示视频
    └── results/            # 离线构建校验日志与三模式全量测试报告（docs/results/README.md）
```

---

## 开源许可与原创声明

本仓库全部内核源代码与构建/评测脚本均由参赛团队自主设计并编写，采用 **MIT License** 开源（详见 [LICENSE](LICENSE)）。项目不依赖任何第三方内核源码，未对大赛官方评测磁盘镜像作任何修改。
