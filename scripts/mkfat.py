#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Write an empty 1.44 MiB FAT12 volume for the basic mount/umount tests."""
from pathlib import Path
from struct import pack_into
import sys


def main(path):
    sector = 512
    fat_sectors = 9
    volume = bytearray(2880 * sector)
    volume[:11] = b"\xeb\x3c\x90MSDOS5.0"
    pack_into("<HBHBHHBHHHII", volume, 11, sector, 1, 1, 2, 224, 2880,
              0xF0, fat_sectors, 18, 2, 0, 0)
    pack_into("<BBBI11s8s", volume, 36, 0, 0, 0x29, 0x43534343,
              b"NO NAME    ", b"FAT12   ")
    volume[510:512] = b"\x55\xaa"
    for start in (sector, (1 + fat_sectors) * sector):
        volume[start:start + 3] = b"\xf0\xff\xff"
    Path(path).write_bytes(volume)


if __name__ == "__main__":
    main(sys.argv[1])
