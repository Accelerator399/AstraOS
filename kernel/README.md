# Linux 内核改动

`patches/` 按文件名顺序应用到 Linux 6.12.101。原始源码包及许可保存在 `third_party/linux/`。

Kbuild 改动使评测环境能够用常规交叉 GCC 和 Python 3 离线构建。构建优先读取固定版本的 Kconfig 和设备树解析器生成源码。其他 Kbuild 目标仍可以调用 Flex 和 Bison。时间常量生成器将 Linux 的整型算式移植到 Python 3。用原版 bc 生成器验证了 HZ 为 100、250、300 和 1000 时的输出逐字节一致。

解析器包由 Linux 树中的原始 Kconfig 和 DTC 语法文件生成。包内 Bison 骨架随文件保留 GPL 许可和例外条款，Flex 骨架随生成文件保留原有权利声明。可以用 Flex 2.6.4 和 Bison 3.8.2 重建。

```sh
scripts/regen-kbuild.sh build/linux kernel/kbuild-parsers.tar.xz
```

Loongson RTC 映射改动识别 QEMU virt 的直接启动 FDT，在注册时启用 LS7A 计数器。该 FDT 仅声明 RTC 映射，因此该平台跳过访问外围 PM 寄存器的闹钟回调。[QEMU 9.2.1 LS7A 设备模型](https://github.com/qemu/qemu/blob/v9.2.1/hw/rtc/ls7a_rtc.c)
