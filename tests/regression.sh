#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
set -euo pipefail

repo=$(cd -- "$(dirname -- "$0")/.." && pwd)
images=${1:-"$repo/images"}
out=${2:-"$repo/logs"}
mkdir -p "$out"
stage=$(mktemp -d)
trap 'rm -rf -- "$stage"' EXIT

for arch in rv la; do
    case $arch in
        rv) name=riscv64; machine='RISC-V'; cross=${RV_CROSS:-riscv64-linux-gnu-} ;;
        la) name=loongarch64; machine='LoongArch'; cross=${LA_CROSS:-loongarch64-linux-gnu-} ;;
    esac

    readelf -h "$repo/kernel-$arch" > "$stage/elf"
    grep -q 'Class:.*ELF64' "$stage/elf"
    grep -q "Machine:.*$machine" "$stage/elf"
    root="$stage/root-$arch"
    mkdir -p "$root/aux" "$root/ltp/testcases/bin"
    debugfs -R "dump /musl/busybox $root/busybox" "$images/sdcard-$arch.img" 2>/dev/null
    chmod 0755 "$root/busybox"
    "${cross}gcc" -std=c11 -O2 -Wall -Wextra -Werror -static "$repo/tests/probe.c" -o "$root/probe"
    cat > "$root/alpha_testcode.sh" <<'SCRIPT'
#!/bin/sh
echo "#### OS COMP TEST GROUP START alpha ####"
./probe || exit 1
mount -t tmpfs none /aux || exit 1
touch /aux/alpha-only || exit 1
(sleep 1; echo "PROBE: background leaked") &
echo "#### OS COMP TEST GROUP END alpha ####"
SCRIPT
    cat > "$root/beta_testcode.sh" <<'SCRIPT'
#!/bin/sh
echo "#### OS COMP TEST GROUP START beta ####"
test ! -e /aux/alpha-only || exit 1
./nested.sh || exit 1
sleep 2 || exit 1
echo "#### OS COMP TEST GROUP END beta ####"
SCRIPT
    printf '%s\n' 'echo "PROBE: executed executable text without a shebang"' > "$root/nested.sh"
    cat > "$root/unixbench_testcode.sh" <<'SCRIPT'
echo "#### OS COMP TEST GROUP START unixbench ####"
test -s ./sort.src || exit 1
./multi.sh || exit 1
echo "#### OS COMP TEST GROUP END unixbench ####"
SCRIPT
    printf '%s\n' '#!/bin/sh' './tst.sh' > "$root/multi.sh"
    printf '%s\n' '#!/bin/sh' 'echo "PROBE: launcher restored the helper execute bit"' > "$root/tst.sh"
    : > "$root/ltp_testcode.sh"
    cat > "$root/ltp/testcases/bin/01-background" <<'SCRIPT'
#!/bin/sh
mkdir /tmp/retained || exit 1
dd if=/dev/zero of=/tmp/retained/payload bs=1M count=16 || exit 1
ln -s /ltp /tmp/retained/suite || exit 1
losetup -f /tmp/retained/payload || exit 1
mkdir /tmp/cgroups || exit 1
mount -t cgroup2 none /tmp/cgroups || exit 1
mkdir -p "/tmp/cgroups/ltp/test-$$/retained" || exit 1
umount /tmp/cgroups || exit 1
cat /proc/sys/vm/min_free_kbytes /proc/sys/vm/overcommit_memory > /vm-before || exit 1
vm_min=$(cat /proc/sys/vm/min_free_kbytes) || exit 1
vm_overcommit=$(cat /proc/sys/vm/overcommit_memory) || exit 1
printf '%s\n' "$((vm_min + 1024))" > /proc/sys/vm/min_free_kbytes || exit 1
printf '%s\n' "$((vm_overcommit == 0))" > /proc/sys/vm/overcommit_memory || exit 1
(sleep 1; echo "PROBE: background leaked") &
exit 0
SCRIPT
    cat > "$root/ltp/testcases/bin/02-status" <<'SCRIPT'
#!/bin/sh
test ! -e /tmp/retained || exit 1
mkdir /tmp/cgroups || exit 1
mount -t cgroup2 none /tmp/cgroups || exit 1
test ! -e /tmp/cgroups/ltp || exit 1
umount /tmp/cgroups || exit 1
cat /proc/sys/vm/min_free_kbytes /proc/sys/vm/overcommit_memory > /vm-after || exit 1
cmp /vm-before /vm-after || exit 1
dd if=/dev/zero of=/tmp/new-payload bs=1M count=16 || exit 1
mount -t vfat /dev/vda2 /aux || exit 1
umount /aux || exit 1
sleep 2 || exit 1
test -r /proc/config.gz || exit 1
scale_timeout()
{
    eval "local timeout=\$$1"
    test "$timeout" -eq 300 || return 1
    eval "$1='$((timeout * 2))'"
}
check_timeout()
{
    local seconds=300
    scale_timeout seconds && test "$seconds" -eq 600
}
check_timeout || exit 1
printf 'PROBE: prompt without newline'
exit 32
SCRIPT
    printf '%s\n' '#!/bin/sh' 'exit 99' > "$root/ltp/testcases/bin/crash01"
    chmod 0755 "$root/"*.sh "$root/ltp/testcases/bin/"*
    chmod 0644 "$root/multi.sh" "$root/tst.sh"
    truncate -s 32M "$stage/$arch.img"
    mkfs.ext4 -q -F -d "$root" "$stage/$arch.img"

    log="$out/regression-$arch.log"
    # QEMU has to exit on its own. timeout reports a failed self-test.
    timeout 45s "$repo/scripts/run-qemu.sh" "$arch" "$stage/$arch.img" > "$log" 2>&1
    tr -d '\r' < "$log" > "$stage/serial.txt"
    grep -Fx "PROBE: syscall, ELF, namespaces, EXT4 and FAT passed on $name" "$stage/serial.txt"
    grep -Fx 'PROBE: executed executable text without a shebang' "$stage/serial.txt"
    grep -Fx 'FAIL LTP CASE 01-background : 0' "$stage/serial.txt"
    grep -Fx 'FAIL LTP CASE 02-status : 32' "$stage/serial.txt"
    grep -Fx 'PROBE: launcher restored the helper execute bit' "$stage/serial.txt"
    grep -Fx 'SKIP LTP CASE crash01 : whole-VM crash stress' "$stage/serial.txt"
    if grep -Fq 'PROBE: background leaked' "$stage/serial.txt"; then
        echo "$arch left a descendant from the previous group" >&2
        exit 1
    fi
    "$repo/scripts/audit-run.py" "$stage/$arch.img" "$log" > "$out/regression-$arch.json"
done
