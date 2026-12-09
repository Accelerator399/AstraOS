# 演示视频对应记录

视频保留实际 ELF 文件头与 QEMU 串口节选，并演示两架构回归测试。每个架构使用 pre-20250615 EXT4 原镜像、1024 MiB、2 vCPU 和磁盘快照。运行范围为 basic、BusyBox、Lua 的 musl 与 glibc 两套脚本。两次 QEMU 进程正常退出，串口分别记录 6 组结束及关机。

| 架构 | 原始串口 | 分项审计 |
| --- | --- | --- |
| RISC-V64 | [demo-rv.log.gz](demo-rv.log.gz) | [demo-rv.json](demo-rv.json) |
| LoongArch64 | [demo-la.log.gz](demo-la.log.gz) | [demo-la.json](demo-la.json) |

示范构建包含提交 `69051f1` 的内核运行代码和 `bac3c13` 的回归脚本。运行时 ELF 散列对应下方两个文件。

```text
43670ffc2a044461a21f5c3e2ed942804fa962401c03de1ea1a31476d1dd69a1  kernel-rv
e465f54f1783cf650a0ae558d7fdaa1b5e3fd68f0e4675ba6cbf3288317379ae  kernel-la
```
