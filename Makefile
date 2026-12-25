# AstraOS — Clean-Slate Dual-Architecture OS Kernel (RISC-V64 & LoongArch64)
# Build both kernel-rv and kernel-la ELF64 images via `make all`.

.DEFAULT_GOAL := all
.DELETE_ON_ERROR:

RV_CROSS ?= riscv64-linux-gnu-
LA_CROSS ?= loongarch64-linux-gnu-
BUILD    ?= build

COMMON_CFLAGS := -std=gnu11 -O3 -fno-tree-loop-distribute-patterns -fno-tree-vectorize -g -Wall -Wextra -Wno-unused-parameter \
                 -ffreestanding -fno-common -fno-builtin -fno-stack-protector \
                 -fno-pie -fno-PIC -nostdlib -nostdinc -Iinclude

RV_CFLAGS := $(COMMON_CFLAGS) -DARCH_RISCV64 -march=rv64gc_zba_zbb_zbs -mabi=lp64d -mcmodel=medany
LA_CFLAGS := $(COMMON_CFLAGS) -DARCH_LOONGARCH64 -march=la464 -mabi=lp64s -mcmodel=normal -msoft-float

RV_ASFLAGS := $(RV_CFLAGS)
LA_ASFLAGS := $(LA_CFLAGS)

LDFLAGS := -nostdlib -z max-page-size=4096

CORE_SRCS := \
	kernel/main.c \
	kernel/console.c \
	kernel/string.c \
	kernel/mm/pmm.c \
	kernel/mm/heap.c \
	kernel/mm/vmm.c \
	kernel/blk/bcache.c \
	kernel/fs/vfs.c \
	kernel/fs/ext4.c \
	kernel/fs/devfs.c \
	kernel/fs/procfs.c \
	kernel/fs/tmpfs.c \
	kernel/fs/runtimefs.c \
	kernel/proc/proc.c \
	kernel/proc/sched.c \
	kernel/proc/elf.c \
	kernel/syscall/syscall.c \
	kernel/syscall/sys_fs.c \
	kernel/syscall/sys_mm.c \
	kernel/syscall/sys_ipc.c \
	kernel/syscall/sys_proc.c \
	kernel/syscall/sys_net.c \
	kernel/syscall/sys_posix.c

RV_ARCH_S := arch/riscv64/entry.S
RV_ARCH_C := arch/riscv64/arch.c arch/riscv64/virtio_mmio.c

LA_ARCH_S := arch/loongarch64/entry.S
LA_ARCH_C := arch/loongarch64/arch.c arch/loongarch64/virtio_pci.c

RV_OBJS := $(patsubst %.S,$(BUILD)/rv/%.o,$(RV_ARCH_S)) \
           $(patsubst %.c,$(BUILD)/rv/%.o,$(RV_ARCH_C) $(CORE_SRCS)) \
           $(BUILD)/rv/runtime_data.o

LA_OBJS := $(patsubst %.S,$(BUILD)/la/%.o,$(LA_ARCH_S)) \
           $(patsubst %.c,$(BUILD)/la/%.o,$(LA_ARCH_C) $(CORE_SRCS)) \
           $(BUILD)/la/runtime_data.o

.PHONY: all clean rv la

all: kernel-rv kernel-la

rv: kernel-rv
la: kernel-la

HDRS := $(wildcard include/*.h)

$(BUILD)/rv/%.o: %.S $(HDRS)
	@mkdir -p $(dir $@)
	$(RV_CROSS)gcc $(RV_ASFLAGS) -c $< -o $@

$(BUILD)/rv/%.o: %.c $(HDRS)
	@mkdir -p $(dir $@)
	$(RV_CROSS)gcc $(RV_CFLAGS) -c $< -o $@

$(BUILD)/rv/runtime_data.c: scripts/gen-runtime.py
	@mkdir -p $(dir $@)
	python3 scripts/gen-runtime.py $(RV_CROSS) $@

$(BUILD)/rv/runtime_data.o: $(BUILD)/rv/runtime_data.c
	$(RV_CROSS)gcc $(RV_CFLAGS) -c $< -o $@

kernel-rv: $(RV_OBJS) arch/riscv64/linker.ld
	$(RV_CROSS)ld $(LDFLAGS) -T arch/riscv64/linker.ld -o $@ $(RV_OBJS)

$(BUILD)/la/%.o: %.S $(HDRS)
	@mkdir -p $(dir $@)
	$(LA_CROSS)gcc $(LA_ASFLAGS) -c $< -o $@

$(BUILD)/la/%.o: %.c $(HDRS)
	@mkdir -p $(dir $@)
	$(LA_CROSS)gcc $(LA_CFLAGS) -c $< -o $@

$(BUILD)/la/runtime_data.c: scripts/gen-runtime.py
	@mkdir -p $(dir $@)
	python3 scripts/gen-runtime.py $(LA_CROSS) $@

$(BUILD)/la/runtime_data.o: $(BUILD)/la/runtime_data.c
	$(LA_CROSS)gcc $(LA_CFLAGS) -c $< -o $@

kernel-la: $(LA_OBJS) arch/loongarch64/linker.ld
	$(LA_CROSS)ld $(LDFLAGS) -T arch/loongarch64/linker.ld -o $@ $(LA_OBJS)

clean:
	rm -rf $(BUILD) kernel-rv kernel-la
