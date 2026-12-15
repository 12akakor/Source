#!/bin/bash
# Test images only: the FAT disks the FAT32 test attaches to QEMU.
# Usage: make-disks.sh <dir>
set -euo pipefail
cd "$1"
rm -f fat32-super.img fat32-mbr.img fat32-fat1.img fat16.img

# FAT32 without partition table, mirrored FATs (what mkfs.fat writes)
truncate -s 64M fat32-super.img
mkfs.vfat -F 32 -n RKF32A fat32-super.img >/dev/null

# FAT32 in an MBR partition (type 0x0c), mirrored FATs
truncate -s 128M fat32-mbr.img
echo 'start=2048, type=c' | sfdisk -q fat32-mbr.img
mkfs.vfat -F 32 -n RKF32B --offset 2048 fat32-mbr.img $(( (128 * 1024 * 1024 / 512 - 2048) / 2 )) >/dev/null

# FAT32 with mirroring off and the second FAT active (BPB_ExtFlags 0x81),
# in the boot sector and its backup copy (sector 6)
truncate -s 64M fat32-fat1.img
mkfs.vfat -F 32 -n RKF32C fat32-fat1.img >/dev/null
for sector in 0 6; do
	printf '\x81\x00' | dd of=fat32-fat1.img bs=1 seek=$(( sector * 512 + 40 )) \
		conv=notrunc status=none
done

# FAT16, as before
truncate -s 64M fat16.img
mkfs.vfat -F 16 -n RKF16 fat16.img >/dev/null

for f in fat32-super.img fat32-mbr.img fat32-fat1.img fat16.img; do
	echo "== $f"; file -s "$f" | cut -c1-160
done
