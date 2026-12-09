#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
set -euo pipefail

if (( $# < 2 || $# > 3 )); then
    echo "usage: $0 rv|la TEST-IMAGE [GROUP[,GROUP...]]" >&2
    exit 2
fi

repo=$(cd -- "$(dirname -- "$0")/.." && pwd)
arch=$1
image=$(realpath -- "$2")
drive="file=$(printf '%s' "$image" | sed 's/,/,,/g'),if=none,format=raw,id=x0"
case ${CSCC_DISK_MODE:-snapshot} in
    snapshot) drive+=',snapshot=on' ;;
    raw) ;;
    *) echo "CSCC_DISK_MODE must be snapshot or raw" >&2; exit 2 ;;
esac

case $arch in
    rv)
        qemu=qemu-system-riscv64
        devices=(-bios default -device virtio-blk-device,drive=x0,bus=virtio-mmio-bus.0
                 -device virtio-net-device,netdev=net)
        ;;
    la)
        qemu=qemu-system-loongarch64
        devices=(-device virtio-blk-pci,drive=x0 -device virtio-net-pci,netdev=net)
        ;;
    *) echo "unsupported architecture: $arch" >&2; exit 2 ;;
esac

kernel="$repo/kernel-$arch"
[[ -r $kernel && -f $image ]] || { echo "need $kernel and $image" >&2; exit 2; }

cmdline=
if (( $# == 3 )); then
    [[ $3 =~ ^[a-zA-Z0-9_-]+(,[a-zA-Z0-9_-]+)*$ ]] ||
        { echo "invalid group selection: $3" >&2; exit 2; }
    cmdline="cscc.groups=$3"
fi
if [[ -n ${CSCC_LTP_GROUP_SECONDS:-} ]]; then
    if ! [[ $CSCC_LTP_GROUP_SECONDS =~ ^[1-9][0-9]{0,6}$ ]] ||
        (( CSCC_LTP_GROUP_SECONDS > 2147483 )); then
        echo "CSCC_LTP_GROUP_SECONDS must be between 1 and 2147483" >&2
        exit 2
    fi
    cmdline="${cmdline:+$cmdline }cscc.ltp_group_seconds=$CSCC_LTP_GROUP_SECONDS"
fi
extra=()
if [[ -n $cmdline ]]; then extra=(-append "$cmdline"); fi

exec "$qemu" -machine virt -kernel "$kernel" -m "${CSCC_MEM:-1024}" \
    -smp "${CSCC_SMP:-2}" -nographic -monitor none -no-reboot -rtc base=utc \
    -drive "$drive" "${devices[@]}" -netdev user,id=net "${extra[@]}"
