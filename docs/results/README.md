# 双架构自测记录

环境为 Intel Core i7-10510U 宿主机、QEMU 9.2.1 TCG、每台虚拟机 1024 MiB 和 2 vCPU。使用题面引用的 `pre-20250615` 整盘 EXT4 镜像。完整自测使用一次性磁盘快照，前期 LTP 长测使用原镜像的独立可写副本。正式自动评测结果以赛事平台为准。[镜像版本](https://github.com/oscomp/testsuits-for-oskernel/releases/tag/pre-20250615)

## 离线构建

独立 Ubuntu 24.04 容器从仓库源码运行 `make -j4 all`。容器网络模式为 `none`，环境没有 Flex、Bison 和 bc。命令正常退出，`readelf` 识别出两架构的 ELF64 文件。[构建核验](offline-build.txt)

题面指定的 `docker.educg.net/cg/os-contest:20250624` 也在网络模式 `none` 下完成双架构构建。归档记录了工具镜像摘要、GitLab 提交、交叉编译器版本和两个内核的 ELF 头。[评测工具镜像构建](evaluator-build.txt)

## 整轮自测

2026 年 12 月 10 日，用从 GitLab 提交 `98cb770c1245e89eb23312ccb16c0fa66c14e3e1` 干净构建的两个 ELF 运行测试。构建和运行相关文件与当时的 GitLab `main` 提交 `2fc9d81985b9642db4c4616ca33564fdc482bcef` 一致。运行前逐字节核对两份测盘与发布压缩包的解包内容，每套 ABI 的 LTP 限时设为 7200 秒。[构建记录](evaluator-build.txt) · [运行命令](../../README.md#运行和自测)

每个架构从一次启动串行跑完 24 组，组进程均以状态 0 退出，两台 QEMU 主动关机。RISC-V64 耗时 2 小时 12 秒，LoongArch64 耗时 2 小时 12 分 17 秒，串口审计均通过。[RISC-V64 审计](submission-full-rv.json) · [LoongArch64 审计](submission-full-la.json)

| 架构 | ABI | LTP 镜像条目 | 已记录退出 | 退出码 0 | 单项超时 | 明确跳过 | 缺记录 |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| RISC-V64 | musl | 2820 | 2818 | 1430 | 56 | 2 | 0 |
| RISC-V64 | glibc | 2840 | 2838 | 1468 | 61 | 2 | 0 |
| LoongArch64 | musl | 2820 | 2818 | 1416 | 58 | 2 | 0 |
| LoongArch64 | glibc | 2840 | 2838 | 1452 | 58 | 2 | 0 |

两套 ABI 均明确跳过需要独占虚拟机的 `crash01` 和 `crash02`。完整退出码分布保存在各组的 `indicators.exit_codes` 中。`memcontrol01` 和 `memcontrol02` 在两架构的两套 ABI 上均以状态 0 退出。[RISC-V64 串口](submission-full-rv.log.gz) · [LoongArch64 串口](submission-full-la.log.gz)

## 功能自测与公开评分

在评测工具镜像中从空目录构建 GitLab 提交 `98cb770c1245e89eb23312ccb16c0fa66c14e3e1` 后，两架构的项目回归均通过。包括 ELF 加载、进程号、pipe、fork、exec、wait、文件 mmap、真实 EXT4 和 FAT 挂载、无 shebang 脚本派发、UnixBench 两层辅助脚本、跨组及 LTP 用例的子进程清理，以及 LTP shell 计时器使用的局部变量。32 MiB 回归盘上，第一个 LTP 用例留下 16 MiB 的 loop 文件，下一项成功重新写入 16 MiB 并挂载辅助 FAT 卷。QEMU 均主动关机。[构建和回归记录](evaluator-build.txt) · [RISC-V64 回归样本](regression-rv.json) · [LoongArch64 回归样本](regression-la.json)

在整轮自测中，每套 ABI 的 cyclictest 和 Netperf 分别成功执行 4 和 5 个场景，UnixBench 的三种 Shell 并发度均产生正数 COUNT。iperf 在 LoongArch64 的 musl 组完成 5/6，`PARALLEL_TCP` 报 `Connection refused`。其余三套 iperf 组均为 6/6。[RISC-V64 审计](submission-full-rv.json) · [LoongArch64 审计](submission-full-la.json)

用相同内核和测盘复跑两套 ABI 的 basic、BusyBox、cyclictest、IOzone 和 iperf 后，四组 iperf 均为 6/6，两台 QEMU 主动关机。原测盘脚本会紧接着启动下一个客户端，iperf3 参考实现会在场景之间关闭并重新打开服务端监听。[RISC-V64 复测](submission-iperf-rv.json) · [LoongArch64 复测](submission-iperf-la.json) · [iperf3 监听代码](https://github.com/oscomp/testsuits-for-oskernel/blob/8b58dd16d26d30f7c74d48d5832d870d3051b703/iperf/src/iperf_server_api.c#L382)

以下是固定提交的公开判分脚本对整轮自测串口给出的功能分项。`missed` 数组记录未通过的评分项。[公开评分脚本](https://github.com/oscomp/oskernel-testsuits-cooperation/tree/44fa7ac65f292580c3974a8252f533c4484ebe6b/judge)

| 架构 | ABI | basic | BusyBox | Lua | libctest |
| --- | --- | ---: | ---: | ---: | ---: |
| RISC-V64 | musl | 58/102 | 54/55 | 9/9 | 217/220 |
| RISC-V64 | glibc | 57/102 | 54/55 | 9/9 | 181/220 |
| LoongArch64 | musl | 58/102 | 54/55 | 9/9 | 217/220 |
| LoongArch64 | glibc | 57/102 | 54/55 | 9/9 | 182/220 |

- basic 挂载测试实际返回 `mount return: 0`、`umount return: 0`，公开脚本用带换行的读入行与无换行字符串做精确比较。公开分数保留这一失分。取进程号、写入、进程和映射由项目回归独立验证。
- basic 的 `brk` 用例通过 `brk(0)` 读取断点，串口未显示预期的两次增长。项目回归直接调用 Linux `SYS_brk`，验证扩展 64 字节、写入新增空间和恢复原断点。管道用例中的两个进程可能交错打印 `cpid`，管道传输由项目回归独立验证。
- BusyBox 分项还要求固定字符串 `kill 10`，镜像脚本用 `$!` 终止当次实际后台进程。分数表保留该差异。
- libctest 表保留 C locale、正则、取消点等源码测试的实际失分和缺项，具体条目在 JSON 的 `missed` 数组中。

构建时携带目标架构的 `libgcc_s.so.1` 后，两台 QEMU 从原版测盘完成 libctest 复测。动态 `pthread_cancel` 在两架构上通过，另一个动态 `pthread_cancel_points` 用例仍报告取消状态断言失败。公开脚本给出的两架构 musl、glibc 得分分别为 217/220 和 181/220。[RISC-V64 审计](libctest-unwind-rv.json) · [LoongArch64 审计](libctest-unwind-la.json)

修正 glibc 的 `AI_ADDRCONFIG` 运行前提后，两个架构的 Netperf 在 musl 和 glibc 各 5 个场景全部成功，QEMU 均正常退出。[RISC-V64](netperf-rv.json) · [LoongArch64](netperf-la.json)

两份官方原镜像各完成 10 组验收，覆盖 basic、BusyBox、Lua、cyclictest 与 Netperf 的两套 ABI。两台 QEMU 正常退出，串口协议审计均通过。[RISC-V64](release-rv.json) · [LoongArch64](release-la.json)

## 性能样本

下表取自整轮自测的 musl 组串口。IOzone 数值为 4 个子进程的聚合吞吐，iperf 取回环接口上的 `BASIC_TCP` 场景。CSV 同时记录 glibc、LMbench 和 UnixBench Dhrystone 数据。[性能 CSV](performance.csv)

| 指标 | RISC-V64 | LoongArch64 |
| --- | ---: | ---: |
| IOzone 4 进程初次顺序写 | 181,096.11 kB/s | 491,668.79 kB/s |
| IOzone 4 进程顺序读 | 503,384.39 kB/s | 806,580.59 kB/s |
| iperf 单流 TCP 发送 | 6.41 Gbit/s | 6.21 Gbit/s |
| cyclictest 单线程无压力平均延迟 | 142 μs | 64 μs |

## 前期常规组记录

整轮测试前，同一份干净构建在两架构的原版测盘上分别跑过全部 22 个常规组。每套 ABI 的 iperf 六个场景均成功。[RISC-V64 审计](evaluator-fresh-rv.json) · [LoongArch64 审计](evaluator-fresh-la.json)

补齐 glibc 的 GCC 运行库前，评测工具镜像已在每个架构完成 22 个非 LTP 组，两架构的 libctest 为 musl 217/220、glibc 179/220。[RISC-V64 审计](evaluator-rv.json) · [LoongArch64 审计](evaluator-la.json) · [首轮判分](report.json)

首轮串口在进入 LTP 前截断，保留当时镜像缺件导致的 Netperf 和 UnixBench 子项输出。[RISC-V64](matrix-rv.log.gz) · [LoongArch64](matrix-la.log.gz)

UnixBench 使用发布镜像中的 looper、multi.sh 和 tst.sh，执行官方的 20 秒、1/8/16 并发参数。两架构、两套 ABI 共 12 个 Shell 场景均产生正数 COUNT。原始排序输入来自 UnixBench 5.1.3。[RISC-V64](unix-shell-rv.json) · [LoongArch64](unix-shell-la.json) · [输入来源](../../third_party/unixbench/README.md)

## LTP 挂载复测

从 LoongArch64 原镜像提取 fs_bind01.sh、fs_bind02.sh、fs_bind_move01.sh 和同套 ABI 的原始辅助程序，构建用于定向复测的 EXT4 镜像。修正 shell 后，musl 与 glibc 共 6 项均以状态 0 退出，LTP 计时器报告 5 分钟的内置默认值，QEMU 正常关机。[串口](ltp-mount-la.log.gz) · [审计](ltp-mount-la.json)

## 单独运行的 LTP 长测

使用 GitLab 提交 `4e435e764ac425f35fdff3c8762d9db492210887` 的冻结内核单独启动 LTP 组。两架构并行运行，每套 ABI 限时 7200 秒。两台 QEMU 主动关机，审计覆盖完整，明确跳过的 `crash01` 和 `crash02` 需要独占虚拟机。后续常规组验证使用的提交加入了 glibc 所需的 GCC 运行库。[内核构建记录](evaluator-build.txt)

| 架构 | ABI | 镜像条目 | 已记录退出 | 退出码 0 | 单项超时 | 明确跳过 | 无退出记录 |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: |
| RISC-V64 | musl | 2820 | 2818 | 1428 | 59 | 2 | 0 |
| RISC-V64 | glibc | 2840 | 2838 | 1455 | 62 | 2 | 0 |
| LoongArch64 | musl | 2820 | 2818 | 1413 | 62 | 2 | 0 |
| LoongArch64 | glibc | 2840 | 2838 | 1429 | 59 | 2 | 0 |

退出码分布、跳过项和缺项保存在审计的 `indicators` 中。LoongArch64 musl 组耗时约 65 分钟，超过原先使用的 60 分钟组限时。LoongArch64 在内存压力期间仍出现 RCU 停滞告警，之后继续执行并正常关机。两架构的 `memcontrol01` 和 `memcontrol02` 均在长测序列中以状态 0 退出。[RISC-V64 审计](ltp-extended-rv.json) · [LoongArch64 审计](ltp-extended-la.json)

### 清理回归

单项限时回归使用 32 MiB 的 EXT4 盘。首项占用 16 MiB 并保持 loop 设备打开，30 秒后记录为超时。两架构的下一项均成功写入新的 16 MiB 文件并挂载辅助 FAT 卷，QEMU 随后主动关机。[RISC-V64](ltp-timeout-cleanup-rv.json) · [LoongArch64](ltp-timeout-cleanup-la.json)

强制超时回归中，首个用例改写 `vm.min_free_kbytes` 和 `vm.overcommit_memory` 后等待回收。旧版 LoongArch64 的后续用例读到被改过的值。修复后，两架构均记录超时状态 124，下一项读到原始值并以状态 0 结束。[修复前串口](ltp-vm-settings-before-la.log.gz) · [RISC-V64](ltp-vm-settings-rv.json) · [LoongArch64](ltp-vm-settings-la.json)

另一个复测先留下 LTP 使用的 cgroup 子目录，再运行同一镜像的原始 `memcontrol02`。修复前复现清理阶段的 `EBUSY`。修复后两架构均完成 27 项检查、退出状态为 0，并主动关机。[修复前串口](ltp-cgroup-before-la.log.gz) · [RISC-V64](ltp-cgroup-rv.json) · [LoongArch64](ltp-cgroup-la.json)

### 前期长测

应用空间回收修复后，两架构使用题面评测镜像生成的内核，在原始测试盘的独立可写副本上运行 LTP。每台 QEMU 使用 2 vCPU 和 1024 MiB 内存，每套 ABI 的组限时为 60 分钟。两台虚拟机均执行了 musl 和 glibc 组，结束后主动关机，测试盘分别还剩 901 MiB 和 633 MiB 可用块。[RISC-V64 串口](ltp-rv.log.gz) · [LoongArch64 串口](ltp-la.log.gz)

| 架构 | ABI | 镜像条目 | 已记录退出 | 退出码 0 | 单项超时 | 明确跳过 | 无退出记录 |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: |
| RISC-V64 | musl | 2820 | 2818 | 1423 | 63 | 2 | 0 |
| RISC-V64 | glibc | 2840 | 2235 | 1324 | 70 | 2 | 603 |
| LoongArch64 | musl | 2820 | 1634 | 970 | 48 | 2 | 1184 |
| LoongArch64 | glibc | 2840 | 2623 | 1344 | 68 | 2 | 215 |

三个组达到 60 分钟上限，审计将缺项列在 `missing` 里。LoongArch64 双核运行出现 RCU 停滞，使用相同内核和 1 vCPU 的对照也复现了停滞，对照留存第一组结果后在第二组人工结束。[RISC-V64 审计](ltp-rv.json) · [LoongArch64 审计](ltp-la.json) · [单核对照串口](ltp-la-one-cpu.log.gz)

清理临时目录与 loop 设备的修复前，RISC-V64 两套 ABI 的全部 5,660 个条目均有记录。5,656 项执行并记录退出码，其中 2,676 项为 0、124 项超时。4 项需要独占虚拟机的测试明确跳过，QEMU 正常关机。[串口](ltp-before-cleanup-rv.log.gz) · [审计](ltp-before-cleanup-rv.json)

同阶段 LoongArch64 musl 组达到组内限时，1,802 项记录了退出码。测试盘当时已耗尽，导致 glibc 组准备阶段失败。虚拟机仍主动关机。[串口](ltp-before-cleanup-la.log.gz) · [审计](ltp-before-cleanup-la.json)

## 原始数据

- iperf 定向复测的 10 组串口。[RISC-V64](submission-iperf-rv.log.gz) · [LoongArch64](submission-iperf-la.log.gz)
- 干净构建的 22 个非 LTP 组串口。[RISC-V64](evaluator-fresh-rv.log.gz) · [LoongArch64](evaluator-fresh-la.log.gz)
- 每套 ABI 预留两小时的 LTP 串口。[RISC-V64](ltp-extended-rv.log.gz) · [LoongArch64](ltp-extended-la.log.gz)
- 补齐 GCC 运行库前的 22 个非 LTP 组串口。[RISC-V64](evaluator-rv.log.gz) · [LoongArch64](evaluator-la.log.gz)
- 10 组验收串口 [RISC-V64](release-rv.log.gz) · [LoongArch64](release-la.log.gz)。
- UnixBench Shell 复测 [RISC-V64](unix-shell-rv.log.gz) · [LoongArch64](unix-shell-la.log.gz)。
- [演示记录](demo.md)对应视频中选择的快速功能组。
- Netperf 串口记录 [RISC-V64](netperf-rv.log.gz) · [LoongArch64](netperf-la.log.gz)。
- 回归串口记录 [RISC-V64](regression-rv.log.gz) · [LoongArch64](regression-la.log.gz)。
- LTP 单项限时触发后的清理回归串口 [RISC-V64](ltp-timeout-cleanup-rv.log.gz) · [LoongArch64](ltp-timeout-cleanup-la.log.gz)。
- 补齐 GCC 运行时后的 libctest 串口 [RISC-V64](libctest-unwind-rv.log.gz) · [LoongArch64](libctest-unwind-la.log.gz)。
