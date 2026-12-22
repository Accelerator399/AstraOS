#!/usr/bin/env bash
# Build and run AstraOS on QEMU RISC-V64 or LoongArch64
set -euo pipefail

if (( $# != 2 )); then
    echo "usage: $0 rv|la SDCARD_EXT4_IMAGE" >&2
    exit 2
fi

arch=$1
image=$(realpath -- "$2")
repo=$(cd -- "$(dirname -- "$0")/.." && pwd)
kernel="$repo/kernel-$arch"

if [[ ! -r "$kernel" || ! -f "$image" ]]; then
    echo "error: need $kernel and $image (run 'make all' first)" >&2
    exit 2
fi

case "$arch" in
    rv)
        exec qemu-system-riscv64 -machine virt -kernel "$kernel" \
            -m "${ASTRA_MEM:-1024}" -smp "${ASTRA_SMP:-2}" -nographic -monitor none \
            -bios default -no-reboot -rtc base=utc \
            -drive "file=$image,if=none,format=raw,id=x0,snapshot=on" \
            -device virtio-blk-device,drive=x0,bus=virtio-mmio-bus.0
        ;;
    la)
        exec qemu-system-loongarch64 -machine virt -kernel "$kernel" \
            -m "${ASTRA_MEM:-1024}" -smp "${ASTRA_SMP:-2}" -nographic -monitor none \
            -no-reboot -rtc base=utc \
            -drive "file=$image,if=none,format=raw,id=x0,snapshot=on" \
            -device virtio-blk-pci,drive=x0
        ;;
    *)
        echo "unsupported arch: $arch (use rv or la)" >&2
        exit 2
        ;;
esac
