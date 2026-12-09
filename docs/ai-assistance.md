# AI 辅助开发披露

项目开发使用了 OpenAI Codex。参赛者提供赛题目标和 GitLab 仓库，授权在本地开发、自测并同步。Codex 参与方案选择，直接编写和修改了构建、启动、测例运行和验证代码，并参与制作提交材料。[赛事赛题列表（内核赛题 `proj62`）](https://cscc.educg.net/#/sList?TYPE=26OS_XB)

## 使用场景与记录

以下记录对应 2026 年 12 月 9 日至 10 日的开发和验证工作。

| 使用场景 | Codex 的参与 | 对应记录 |
| --- | --- | --- |
| 双架构构建和启动 | 基于 Linux 6.12.101 编写交叉构建与 ELF 封装规则，编写启动程序，挂载 EXT4 测盘并串行执行测例。 | [构建规则](../Makefile) · [启动程序](../init/main.c) · [测试组运行器](../init/suite.c) · [离线构建记录](results/evaluator-build.txt) |
| 兼容性排查和修复 | 根据串口和定向复测排查 LTP 用例间的状态残留及 glibc 线程取消问题，实现 LTP 清理和还原逻辑，补齐所需的 GCC 展开运行库。 | [LTP 状态清理](https://gitlab.eduxiji.net/T2026107309913689/project3328627-428223/-/commit/4e435e764ac425f35fdff3c8762d9db492210887) · [补齐运行库](https://gitlab.eduxiji.net/T2026107309913689/project3328627-428223/-/commit/98cb770c1245e89eb23312ccb16c0fa66c14e3e1) |
| 双架构自测与性能记录 | 编写回归和串口审计工具，使用评测镜像构建并启动 QEMU。检查串行分组、关机和用例记录，整理实际失分、超时和性能样本。 | [回归脚本](../tests/regression.sh) · [审计脚本](../scripts/audit-run.py) · [整轮自测与性能结果](results/README.md) |
| 材料整理与版本同步 | 编写和更新构建说明、内核设计说明，制作进展汇报和演示材料。按参赛者指定的仓库同步代码，并核对 GitLab 分支与本地文件一致。 | [设计文档](design.md) · [汇报幻灯片](progress.pptx) · [演示视频和对应测试](results/demo.md) · [GitLab 提交记录](https://gitlab.eduxiji.net/T2026107309913689/project3328627-428223/-/commits/main) |

采用的开源底座、版本、许可证与项目增量分别记录在源码说明和设计文档中。[Linux 源码和许可](../third_party/linux/README.md) · [内核设计](design.md)
