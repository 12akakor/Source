#!/bin/bash
# Test images only: builds the SquashFS test images that go into
# /boot/home/tests/squashfs. Runs on the CI runner, needs squashfs-tools.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
out=$here/out
tree=$(mktemp -d)/tree
rm -rf "$out"; mkdir -p "$out"

bash "$here/make-tree.sh" "$tree"
(cd "$tree" && find . -type f ! -name SHA256SUMS -print0 | sort -z \
	| xargs -0 sha256sum > SHA256SUMS)
(cd "$tree" && find . -type l -printf '%p -> %l\n' | sort > SYMLINKS)

for c in gzip xz zstd; do
	mksquashfs "$tree" "$out/$c.sqfs" -comp $c -noappend -quiet
done
# 4 KiB blocks with the x86 branch filter, and 1 MiB blocks without the
# export table, to cover the block size limits and ".." without exports
mksquashfs "$tree" "$out/xz-bcj-4k.sqfs" -comp xz -Xbcj x86 -b 4096 \
	-noappend -quiet
mksquashfs "$tree" "$out/gzip-1m-noexport.sqfs" -comp gzip -b 1M \
	-no-exports -noappend -quiet
# must be refused with "compressor 5 is not supported"
mksquashfs "$tree" "$out/lz4.sqfs" -comp lz4 -noappend -quiet
# damaged data blocks and tables: reading may fail, nothing may crash
cp "$out/gzip.sqfs" "$out/corrupt.sqfs"
python3 - "$out/corrupt.sqfs" <<'PY'
import random, sys
data = bytearray(open(sys.argv[1], "rb").read())
inodes = int.from_bytes(data[64:72], "little")
used = int.from_bytes(data[40:48], "little")
random.seed(271)
for _ in range(20):
	data[random.randrange(96, inodes)] = random.randrange(256)
for _ in range(4):
	data[random.randrange(inodes, used)] = random.randrange(256)
open(sys.argv[1], "wb").write(data)
PY
cp "$here/test-squashfs.sh" "$out/"
ls -l "$out"
