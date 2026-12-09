# Linux 6.12.101

`linux-6.12.101.tar.xz.00` 至 `.03` 依次拼接得到 kernel.org 发布的原始源码包。分片小于评测 GitLab 的单次 50 MiB 推送包限制。构建时校验完整源码包并解包，构建过程可以离线执行。

底座提供 Linux 系统调用 ABI、用户 ELF 加载、进程与虚拟内存、EXT4、网络以及 RISC-V 和 LoongArch 的平台支持。Linux 整体按 GPL-2.0-only 发布，个别文件以各自 SPDX 标识为准。原始版权、许可和例外全文随源码包保留。外层的构建脚本、配置和运行器为本项目开发的部分，许可见仓库根目录。

- [原始发布目录及 SHA-256 清单](https://cdn.kernel.org/pub/linux/kernel/v6.x/)
- [Linux 稳定版仓库标签](https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tag/?h=v6.12.101)
