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
# expected attributes as Haiku shows them: path, name, catattr type and
# SHA-256 of the raw value
python3 - "$tree" > "$tree/ATTRS" <<'PY'
import hashlib, os, sys
tree = sys.argv[1]
for root, dirs, files in sorted(os.walk(tree)):
	for n in sorted(dirs + files):
		p = os.path.join(root, n)
		if os.path.islink(p):
			continue
		for k in sorted(os.listxattr(p)):
			v = os.getxattr(p, k)
			if k.startswith("user.haiku.") and len(v) >= 4:
				name, t, v = k[11:], int.from_bytes(v[:4], "little"), v[4:]
			else:
				name, t = "linux." + k, 0x58415452
			t = "string" if t == 0x43535452 else "'%s'" % t.to_bytes(4, "big").decode()
			print("\t".join([os.path.relpath(p, tree), name, t,
				hashlib.sha256(v).hexdigest()]))
PY

for c in gzip xz zstd lzma lzo lz4; do
	mksquashfs "$tree" "$out/$c.sqfs" -comp $c -noappend -quiet
done
# 4 KiB blocks with the x86 branch filter, and 1 MiB blocks without the
# export table, to cover the block size limits and ".." without exports
mksquashfs "$tree" "$out/xz-bcj-4k.sqfs" -comp xz -Xbcj x86 -b 4096 \
	-noappend -quiet
mksquashfs "$tree" "$out/gzip-1m-noexport.sqfs" -comp gzip -b 1M \
	-no-exports -noappend -quiet
# the other algorithm variants and 4 KiB blocks for lzo and lz4
mksquashfs "$tree" "$out/lzo-999-4k.sqfs" -comp lzo -Xalgorithm lzo1x_999 \
	-b 4096 -noappend -quiet
mksquashfs "$tree" "$out/lz4hc-4k.sqfs" -comp lz4 -Xhc -b 4096 \
	-noappend -quiet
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
