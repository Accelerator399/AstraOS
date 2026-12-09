# 内核设计与实现

## 目标与来源

作品基于 Linux 6.12.101，用同一份启动运行器和共享配置覆盖 QEMU RISC-V64、LoongArch64。Linux 提供 Linux ABI、ELF 加载、进程调度和虚拟内存、VFS 和 EXT4、虚拟 I/O 与网络协议。本项目负责双架构打包、直接启动适配、官方镜像的程序运行环境、进程清理及本地验证。源码和版权说明随输入版本一并固定。[源码来源和使用范围](../third_party/linux/README.md)

## 构建与启动

| 组件 | RISC-V64 | LoongArch64 |
| --- | --- | --- |
| 评测文件 | `kernel-rv` | `kernel-la` |
| 启动入口 | QEMU 把封装后的 Linux Image 放在物理地址 `0x80200000`，OpenSBI 在 S 态交接 | QEMU 加载内核 `vmlinux` 的 ELF 段并在其入口启动，提供 EFI 引导表和 FDT |
| 系统控制台 | FDT 声明的 8250 串口 | FDT 声明的 8250 串口 |
| 测例盘 | virtio-blk-mmio | virtio-blk-pci |
| 关机 | Linux poweroff，经 SBI 或平台 syscon | Linux poweroff，经虚拟板 syscon |

RISC-V Linux 的链接地址用于内核运行期虚拟地址；评测载入的是单独封装的物理启动 ELF。该文件的可加载段承载上游 `arch/riscv/boot/Image`，入口指向 Image 头，保留 OpenSBI 提供的 hart ID 与 FDT 地址。LoongArch 保留 Linux 原始 ELF 入口和程序头，去掉调试节。两个文件都内置 initramfs，无需额外启动盘。[RISC-V ELF 链接脚本](../boot/riscv-image.ld) · [构建规则](../Makefile)

共享 Kconfig 片段启用 SMP、抢占、高精度计时、ELF 与解释脚本、虚拟块设备、EXT4、FAT、IPv4/IPv6、Unix socket、命名空间和常见 Linux IPC。架构片段固定各自引导接口。运行目录、编译时间戳和源码校验记录保存在构建配置中，便于相同工具链重建。[共享配置](../config/common.config)

## 磁盘与用户程序

1. 内置 initramfs 的 `/init` 作为 PID 1 启动。挂载 devtmpfs、proc、sysfs，按序探测 QEMU 的整盘 virtio 块设备，选择含 `*_testcode.sh` 的 EXT4 文件系统。
2. 枚举镜像根目录、`/musl` 和 `/glibc` 中的组脚本。同一时刻只运行一组。组进程进入独立的挂载、PID、IPC、UTS 和网络命名空间，在本组 ABI 根目录运行。回环接口供 iperf 和 netperf 的本机服务使用。
3. 运行目录内准备设备节点视图、对应 PID 视图、pty、共享内存和消息队列。BusyBox 提供镜像脚本的工具。临时文件、性能用例的工作目录与其写入落在真实 EXT4 上。
4. 默认执行测试组原脚本，保留脚本输出的官方分组标记。每组外围由运行器输出脚本范围、退出码和耗时。LTP 使用同一镜像里的原测试程序和分组格式，并给每个程序独立的 PID 树与 30 秒等待上限。LTP 通过 /proc/config.gz 读取实测内核的构建配置。组到达时间预算时记录状态并写出分组结束标记。需要独占虚拟机的 crash01 和 crash02 单独记录为跳过，避免整批测例停在同一虚拟机。常规组在两套 ABI 都运行结束后再运行 LMbench、UnixBench 和 LTP。
   LoongArch64 镜像把 BusyBox 的 `sh` 设为 Hush，LTP 的 shell 计时器依赖读取调用函数中的局部变量。当 `/bin/sh` 由 BusyBox 提供且镜像带有 Ash 时，运行器在 LTP 组里使用 Ash。两套 ABI 的原始挂载用例均已复测。[LTP 复测](results/ltp-mount-la.json)
   每个 LTP 用例的 `/tmp` 绑定到测试盘上独立的 EXT4 临时目录。进程树退出后，运行器释放该盘文件占用的 loop 设备并删除临时目录。这样到达限时的用例也能交还留给后续用例的磁盘空间。[空间回归](results/regression-la.json)
   运行器在每项执行前读取 `vm.min_free_kbytes` 和 `vm.overcommit_memory`。进程树回收后恢复改动过的值，并删除 cgroup v2 下 LTP 使用的空闲目录，避免后续用例沿用前一用例的全局状态。
5. 每组结束后，Linux 清理其命名空间内的剩余子进程。PID 1 输出汇总，卸载测例盘、同步写入，再主动发起关机。无有效盘的启动也会报告状态并关机。[实现入口](../init/main.c) · [组调度](../init/suite.c) · [进程监管](../init/supervise.c)

调度器通过 `pidfd` 等待组监督进程。超时后终止内层 PID 1，由内核回收仍存活的子进程，随后才允许下一组开始。退出值 `124` 表示到达等待上限，`125` 表示运行环境或监管错误。串口审计根据原始镜像列出实有组，检查每组只出现一次、官方标记配对并且关机汇总一致。[串口审计](../scripts/audit-run.py)

## 调试记录与增量贡献

| 现象 | 处理 |
| --- | --- |
| Linux Kconfig 和设备树源码构建依赖 Flex、Bison，时间常量依赖 bc | 用同版本语法生成的解析器源码随仓库携带，增加通用 Python 时间常量生成器。四个 HZ 值与上游 bc 输出逐字节对比 |
| LoongArch 直接加载 ELF 时跳过固件，虚拟 LS7A RTC 计数器未启动 | 内核驱动识别 QEMU virt 的 FDT，注册 RTC 前启用计数器，读取虚拟机的真实壁钟。虚拟板 FDT 只映射 RTC，驱动对该虚拟板关闭需要访问外围 PM 寄存器的闹钟能力 |
| `/musl/basic` 的预编译 ELF 请求 glibc 解释器，同时其他文件请求 musl 解释器 | 为 musl libc 建立其 PT_INTERP 链接，从同一测盘的 glibc 区复制所需加载器和版本化库。各测试 ELF 保持原有链接关系 |
| glibc 动态线程取消在加载 `libgcc_s.so.1` 时终止 | 构建器从交叉 GCC 定位目标架构的 glibc 版 `libgcc_s.so.1`，运行器为缺失该库的 glibc 测试根安装它 |
| 测盘内的 `basic/run-all.sh` 缺执行位，libctest 的下层脚本缺 shebang，Lua 请求 `/bin/busybox` | 保留原脚本内容，在工作盘恢复执行位并建立 BusyBox 路径，内核 `binfmt_misc` 提供 `.sh` 文本的解释器回退 |
| UnixBench 的两个嵌套脚本是 0644，公开镜像遗漏 sort.src | 恢复工作盘上 multi.sh 和 tst.sh 的执行位。在缺少数据时复制 UnixBench 5.1.3 的原始排序输入，并保持官方参数 |
| basic 的 mount、umount 请求 `/dev/vda2` 上的 FAT，主盘是整盘 EXT4 | 附加实际 FAT12 数据卷，通过 Linux loop 暴露设备路径。用例执行真实挂载、文件系统探测和卸载 |
| LoongArch 测盘的 musl 调度函数返回 ENOSYS | 仅在 LoongArch musl 环境载入调度兼容库。函数调用 Linux 原生 sched 系统调用，保留实际参数和 errno |
| LMbench 原脚本的辅助程序使用构建机绝对路径，多个子命令各自校准 | 在测试根映射该路径到镜像自带的程序。以同一程序的 enough、timing_o 和 loop_o 子命令实测计时常量，再交给原脚本使用 |
| Netperf 的 glibc 查询使用 AI_ADDRCONFIG，只有回环默认地址时返回 EAI_NONAME | 给测试组网络命名空间配置附加本地地址 `192.0.2.1/32`。测试脚本继续连接原来的 `127.0.0.1` |
| 长测例启动守护进程，脚本退出后仍可能持有端口 | 每个测试组和 LTP 用例都有独立进程树，由内核清理后再运行下一组 |

源代码、构建脚本、配置、运行器、串口审计、回归测试和展示材料均在同一仓库维护。官方测试输入取自公开发布的独立镜像，项目将串口输出交给公开评测仓库的程序解析。[内核差异](../kernel/README.md) · [评测源码](https://github.com/oscomp/testsuits-for-oskernel/tree/pre-2025) · [公开评分脚本](https://github.com/oscomp/oskernel-testsuits-cooperation/tree/44fa7ac65f292580c3974a8252f533c4484ebe6b/judge)

目标架构的 `libgcc_s.so.1` 来自构建时选择的 GNU Compiler Collection 工具链，使用范围是 glibc 用户程序的异常展开与线程取消。评测镜像的 RISC-V64 GCC 11.4.0 指向 Ubuntu 的 `libgcc-s1-riscv64-cross` 12.3.0，LoongArch64 由 GCC 13.2.0 工具链提供运行库。GCC 运行时文件随 GPLv3 或后续版本及 GCC Runtime Library Exception 3.1 分发。[GCC 源码](https://gcc.gnu.org/git.html) · [运行时库说明](https://gcc.gnu.org/onlinedocs/gccint/Libgcc.html) · [许可例外](https://www.gnu.org/licenses/gcc-exception-3.1.html)

## 回归覆盖

回归测试在两份新生成的 EXT4 镜像上分别启动内核，验证用户 ELF 的写入、取进程号、管道、fork、exec 和 wait，验证 `SYS_brk` 扩展与恢复程序断点、文件映射、EXT4、FAT 挂载卸载与环回接口。第二组检查前一组的后台任务和临时挂载已清理，并执行无 shebang 的脚本。测试要求 QEMU 在超时前自行退出。[回归脚本](../tests/regression.sh) · [系统调用探针](../tests/probe.c)
