# CSCC 双架构内核

本项目面向 2026 年全国大学生计算机系统能力大赛操作系统设计赛西北区域赛内核赛题。以内置 Linux 6.12.101 为底座，支持 QEMU RISC-V64 与 LoongArch64，从官方 EXT4 测盘读取 glibc、musl 两套程序，依次执行测试组并在串口输出完成后关机。[赛事赛题列表](https://cscc.educg.net/#/sList?TYPE=26OS_XB) · [赛题任务截图](request/request.png) · [评审要点](request/standard.png)

## 构建

在仓库根目录运行 `make -j4 all`。根目录会生成可直接交给 QEMU 的 ELF64 文件 `kernel-rv` 和 `kernel-la`。源码包跟随仓库提交，构建校验其 SHA-256，因此构建阶段可以断网。首次构建约需数分钟，取决于 CPU 和并行度。

使用题面参考测例指定的评测工具镜像。Docker 挂载路径与宿主保持一致，可以重用宿主构建目录。

```sh
docker pull docker.educg.net/cg/os-contest:20250624
docker run --rm --network none --user "$(id -u):$(id -g)" \
  -v "$PWD:$PWD" -w "$PWD" docker.educg.net/cg/os-contest:20250624 make -j4 all
readelf -h kernel-rv
readelf -h kernel-la
```

也可以在 Linux 上使用 GNU Make、宿主 GCC、Python 3、tar、xz、patch、GNU coreutils，以及自带静态 C 库的两套交叉编译器。默认前缀为 `riscv64-linux-gnu-` 和 `loongarch64-linux-gnu-`。可用 `RV_CROSS` 和 `LA_CROSS` 覆盖。如果更换工具链或挂载路径，先运行 `make clean`。本地验证使用的 RISC-V GCC 为 13.3.0，LoongArch GCC 为 13.2.0，QEMU 为 9.2.1。

## 运行和自测

```sh
scripts/fetch-tests.sh
mkdir -p logs
tests/regression.sh images logs
CSCC_LTP_GROUP_SECONDS=7200 scripts/run-qemu.sh rv images/sdcard-rv.img > logs/rv.serial.log 2>&1
CSCC_LTP_GROUP_SECONDS=7200 scripts/run-qemu.sh la images/sdcard-la.img > logs/la.serial.log 2>&1
scripts/audit-run.py images/sdcard-rv.img logs/rv.serial.log
scripts/audit-run.py images/sdcard-la.img logs/la.serial.log
```

下载脚本校验题面参考仓库的 `pre-20250615` EXT4 发布镜像。运行脚本默认使用 1024 MiB、2 vCPU 和一次性磁盘快照。两个架构的串口日志可分别保存。LoongArch 的 virtio-blk-pci 由 QEMU 选择 PCI 总线。RV 使用参考命令的 virtio-mmio 总线。

可为运行脚本追加 `basic,busybox,lua` 等逗号分隔的组名做快速验证。审计相同日志时传入 `--groups basic,busybox,lua`。完整运行不传组名。可以用 `CSCC_MEM` 和 `CSCC_SMP` 调整虚拟机资源，用 `CSCC_DISK_MODE=raw` 对一次性镜像副本测量原始块设备性能。两套 LTP 共约 5,600 个文件，完整运行需要预留较长时间。

每套 ABI 的 LTP 组默认限时 3600 秒。上面的完整自测命令为每套 ABI 预留两小时，此前 LoongArch64 musl 组的一次长测耗时约 65 分钟。只复测 LTP 时可在运行命令末尾加 `ltp`，并为审计追加 `--groups ltp`。[整轮自测记录](docs/results/README.md#整轮自测)

要调用公开评分脚本，可检出配套仓库指定提交，再把 `judge` 目录传给 `audit-run.py --judges`。

```sh
git clone https://github.com/oscomp/oskernel-testsuits-cooperation.git
git -C oskernel-testsuits-cooperation checkout 44fa7ac65f292580c3974a8252f533c4484ebe6b
scripts/audit-run.py images/sdcard-rv.img logs/rv.serial.log \
  --judges oskernel-testsuits-cooperation/judge
```

审计脚本核对镜像发现的组、串行开始与结束、脚本退出值和关机记录。公开评分脚本给出的分项结果保存在 JSON 的 `judge` 字段。加上 `--require-functional` 可把公开功能评分中的失分作为命令失败处理。平台自动评测按当届官方镜像和程序计分。[公开测例与 QEMU 约定](https://github.com/oscomp/testsuits-for-oskernel/tree/pre-2025) · [公开镜像](https://github.com/oscomp/testsuits-for-oskernel/releases/tag/pre-20250615)

## 开发材料

- [测试结果与性能数据](docs/results/README.md) · [进展汇报幻灯片](docs/progress.pptx)
- [演示视频](docs/demo.mp4) · [视频对应串口与审计记录](docs/results/demo.md)
- [内核设计与实现](docs/design.md)
- [Linux 源码和许可](third_party/linux/README.md) · [内核补丁说明](kernel/README.md)
- [AI 辅助开发披露与记录](docs/ai-assistance.md)
- 开发记录可用 `git log --reverse --oneline` 查看。
