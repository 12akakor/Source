#!/bin/bash
# Test images only: builds the exFAT test images that go into
# /boot/home/tests/exfat, and the empty CI disk the QEMU run attaches.
# Runs on the CI runner; needs exfatprogs and sudo (loop mounts).
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
out=$here/out
rm -rf "$out"; mkdir -p "$out"
mnt=$(mktemp -d)

# read.img: files written by Linux, including a fragmented file (its
# clusters are not contiguous, so it uses the FAT chain), names in
# several scripts and sizes around cluster borders
truncate -s 24M "$out/read.img"
mkfs.exfat -q -c 4K -L EXREAD "$out/read.img"
sudo mount -o loop,uid=$(id -u),gid=$(id -g) "$out/read.img" "$mnt"
(
	cd "$mnt"
	for s in 0 1 4095 4096 4097 65536 1000000; do
		head -c $s /dev/urandom > size-$s
	done
	head -c 300000 /dev/urandom > gap-a
	head -c 300000 /dev/urandom > gap-b
	head -c 300000 /dev/urandom > gap-c
	rm gap-b
	# fills the hole left by gap-b and continues after gap-c
	head -c 900000 /dev/urandom > fragmented
	mkdir -p deep/a/b/c/d/e && echo deep > deep/a/b/c/d/e/file
	echo name > "Überlange naam ñ 日本語 файл.txt"
	echo spaces > "name with spaces"
	mkdir wide && for i in $(seq 1 300); do echo $i > wide/entry-$i; done
	find . -type f ! -name SHA256SUMS -print0 | sort -z \
		| xargs -0 sha256sum > SHA256SUMS
)
sudo umount "$mnt"
fsck.exfat -n "$out/read.img"

# small.img: to fill the volume completely
truncate -s 8M "$out/small.img"
mkfs.exfat -q -c 4K -L EXSMALL "$out/small.img"

# big.img: 128 KiB clusters, for the stress test and large files
truncate -s 128M "$out/big.img"
mkfs.exfat -q -c 128K -L EXBIG "$out/big.img"

# damaged.img: read.img with random bytes in its FAT and directories;
# errors are fine, a crash or hang is not
cp "$out/read.img" "$out/damaged.img"
python3 - "$out/damaged.img" <<'PY'
import random, sys
data = bytearray(open(sys.argv[1], "rb").read())
random.seed(270)
for _ in range(200):
	data[random.randrange(512 * 24, 2 * 1024 * 1024)] = random.randrange(256)
open(sys.argv[1], "wb").write(data)
PY

# the images are mostly empty: ship them compressed, the test unpacks
# them to work copies
for i in read small big damaged; do
	gzip -9 "$out/$i.img"
done

# the CI disk: QEMU attaches it as a second disk, the test finds it by
# its label, and the runner checks it with fsck.exfat afterwards
truncate -s 256M "$here/ci-disk.img"
mkfs.exfat -q -c 32K -L RKEXFATCI "$here/ci-disk.img"

cp "$here/test-exfat.sh" "$out/"
ls -l "$out"
