# SPDX-License-Identifier: GPL-2.0-only
.DEFAULT_GOAL := all
.DELETE_ON_ERROR:

RV_CROSS ?= riscv64-linux-gnu-
LA_CROSS ?= loongarch64-linux-gnu-
BUILD := $(abspath build)
VENDOR := $(abspath third_party/linux)
LINUX := $(BUILD)/linux
ADAPTATIONS := $(abspath kernel)
UNIXBENCH_DATA := $(abspath third_party/unixbench/sort.src)
INIT_SOURCES := $(filter-out init/scheduler-compat.c,$(wildcard init/*.c))
INIT_HEADERS := $(wildcard init/*.h)

export KBUILD_BUILD_TIMESTAMP := Thu Jan  1 00:00:00 UTC 1970
export KBUILD_BUILD_USER := cscc
export KBUILD_BUILD_HOST := build
export KBUILD_BUILD_VERSION := 1
export SOURCE_DATE_EPOCH := 0

.PHONY: all clean rv-ready la-ready kernel-rv kernel-la
all: kernel-rv kernel-la

$(BUILD)/basic-fat.img: scripts/mkfat.py
	mkdir -p "$(@D)"
	python3 "$<" "$@"

$(BUILD)/la/libcscc-scheduler.so: init/scheduler-compat.c Makefile
	mkdir -p "$(@D)"
	$(LA_CROSS)gcc -std=c11 -Os -Wall -Wextra -Werror -fPIC -shared -nostdlib \
		-fno-stack-protector -Wl,-soname,libcscc-scheduler.so -o "$@" "$<"

$(LINUX)/.cscc-source: scripts/prepare-linux.sh $(wildcard $(VENDOR)/linux-*.tar.xz.*) $(VENDOR)/SHA256SUMS \
        $(ADAPTATIONS)/kbuild-parsers.tar.xz $(ADAPTATIONS)/timeconst.py $(wildcard $(ADAPTATIONS)/patches/*.patch)
	scripts/prepare-linux.sh "$(VENDOR)" "$(LINUX)" "$(ADAPTATIONS)"

# The recursive make owns kernel dependencies. The top-level make owns the
# initramfs and architecture-specific ELF packaging.
define target_rules
$(BUILD)/$(1)/init: $$(INIT_SOURCES) $$(INIT_HEADERS) Makefile
	mkdir -p "$$(@D)"
	$(3)gcc -std=c11 -Os -Wall -Wextra -Werror -static -s -o "$$@" $$(INIT_SOURCES)

$(BUILD)/$(1)/initramfs.list: Makefile
	mkdir -p "$$(@D)"
	printf '%s\n' 'dir /dev 0755 0 0' 'dir /proc 0755 0 0' \
		'dir /sys 0755 0 0' 'dir /suite 0755 0 0' \
		'nod /dev/console 0600 0 0 c 5 1' 'nod /dev/null 0666 0 0 c 1 3' \
		'file /init $(BUILD)/$(1)/init 0755 0 0' \
		'file /basic-fat.img $(BUILD)/basic-fat.img 0644 0 0' \
		'file /unixbench-sort.src $(UNIXBENCH_DATA) 0644 0 0' $(5) > "$$@"
	libgcc="$$$$($(3)gcc -print-file-name=libgcc_s.so.1)"; \
	if [ -f "$$$$libgcc" ] && $(3)readelf -d "$$$$libgcc" | grep -Fq '[libc.so.6]'; then \
		printf 'file /libgcc_s.so.1 %s 0644 0 0\n' "$$$$libgcc" >> "$$@"; \
	fi

$(BUILD)/$(1)/config.seed: config/common.config config/$(1).config Makefile
	mkdir -p "$$(@D)"
	cat config/common.config config/$(1).config > "$$@"
	printf '%s\n' 'CONFIG_INITRAMFS_SOURCE="$(BUILD)/$(1)/initramfs.list"' >> "$$@"

$(BUILD)/$(1)/kernel/.config: $(BUILD)/$(1)/config.seed $(LINUX)/.cscc-source
	mkdir -p "$$(@D)"
	+$$(MAKE) -C "$(LINUX)" O="$$(@D)" ARCH=$(2) CROSS_COMPILE=$(3) \
		KCONFIG_ALLCONFIG="$$<" allnoconfig

$(1)-ready: $(BUILD)/$(1)/kernel/.config $(BUILD)/$(1)/initramfs.list $(BUILD)/$(1)/init $(BUILD)/basic-fat.img $(UNIXBENCH_DATA) $(6)
	+$$(MAKE) -C "$(LINUX)" O="$(BUILD)/$(1)/kernel" ARCH=$(2) CROSS_COMPILE=$(3) $(4)

endef

$(eval $(call target_rules,rv,riscv,$(RV_CROSS),Image))
$(eval $(call target_rules,la,loongarch,$(LA_CROSS),vmlinux,\
	'file /libcscc-scheduler.so $(BUILD)/la/libcscc-scheduler.so 0755 0 0',$(BUILD)/la/libcscc-scheduler.so))

# Publish only after Kbuild completes. The recursive targets update their
# files behind this Makefile, so the recipes cannot use a cached mtime.
kernel-rv: rv-ready boot/riscv-image.S boot/riscv-image.ld
	$(RV_CROSS)gcc -c -x assembler-with-cpp \
		-DCSCC_IMAGE='"$(BUILD)/rv/kernel/arch/riscv/boot/Image"' \
		-o "$(BUILD)/rv/boot.o" boot/riscv-image.S
	$(RV_CROSS)ld -T boot/riscv-image.ld -o "$(BUILD)/kernel-rv.tmp" "$(BUILD)/rv/boot.o"
	mv "$(BUILD)/kernel-rv.tmp" "$@"

kernel-la: la-ready
	$(LA_CROSS)objcopy --strip-debug "$(BUILD)/la/kernel/vmlinux" "$(BUILD)/kernel-la.tmp"
	mv "$(BUILD)/kernel-la.tmp" "$@"

clean:
	rm -rf "$(BUILD)" kernel-rv kernel-la
