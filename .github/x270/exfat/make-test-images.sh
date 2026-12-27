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

# loop.img: read.img with the file "fragmented" on a FAT chain that loops
# back to its first cluster halfway through the file; reading it must fail,
# not return the first clusters again. Linux may have written the file in
# one piece (NoFatChain); then the chain is written here.
cp "$out/read.img" "$out/loop.img"
python3 - "$out/loop.img" <<'PY'
import struct, sys
data = bytearray(open(sys.argv[1], "rb").read())
fat_offset, fat_length, heap_offset, cluster_count, root = \
	struct.unpack_from("<IIIII", data, 80)
sector = 1 << data[108]
cluster_size = sector << data[109]
def fat(c, value=None):
	at = fat_offset * sector + 4 * c
	if value is not None:
		struct.pack_into("<I", data, at, value)
	return struct.unpack_from("<I", data, at)[0]
def chain(c):
	while 2 <= c <= cluster_count + 1:
		yield c
		c = fat(c)
# byte offsets of the root directory, in order
offsets = [heap_offset * sector + (c - 2) * cluster_size + k
	for c in chain(root) for k in range(cluster_size)]
at = lambda i: offsets[i]
found = None
for i in range(0, len(offsets), 32):
	if data[at(i)] != 0x85:
		continue
	count = data[at(i) + 1]
	entry = lambda k: data[at(i + 32 * k):at(i + 32 * k) + 32]
	name = b"".join(entry(k)[2:] for k in range(2, count + 1)) \
		.decode("utf-16-le")[:entry(1)[3]]
	if name == "fragmented":
		found = (i, count)
assert found is not None, "fragmented not found"
i, count = found
stream = at(i + 32)
first, = struct.unpack_from("<I", data, stream + 20)
length, = struct.unpack_from("<Q", data, stream + 24)
clusters = (length + cluster_size - 1) // cluster_size
if data[stream + 1] & 2:
	# NoFatChain: one piece; put it on a FAT chain
	data[stream + 1] &= ~2
	for k in range(clusters):
		fat(first + k, first + k + 1 if k + 1 < clusters else 0xffffffff)
	# the entry set checksum covers the flags
	checksum = 0
	for k in range(32 * (count + 1)):
		if k in (2, 3):
			continue
		checksum = (((checksum << 15) | (checksum >> 1)) + data[at(i + k)]) & 0xffff
	struct.pack_into("<H", data, at(i) + 2, checksum)
cluster_list = list(chain(first))
assert len(cluster_list) == clusters, (len(cluster_list), clusters)
middle = cluster_list[clusters // 2]
fat(middle, first)
print("loop.img: fragmented has %d clusters, %d now points back to %d"
	% (clusters, middle, first))
open(sys.argv[1], "wb").write(data)
PY

# rodir.img: read.img with the read-only attribute on the folder "deep", as
# Windows sets it on customised folders (desktop.ini), and on the file
# "name with spaces"
cp "$out/read.img" "$out/rodir.img"
python3 - "$out/rodir.img" <<'PY'
import struct, sys
data = bytearray(open(sys.argv[1], "rb").read())
fat_offset, fat_length, heap_offset, cluster_count, root = \
	struct.unpack_from("<IIIII", data, 80)
sector = 1 << data[108]
cluster_size = sector << data[109]
def fat(c):
	return struct.unpack_from("<I", data, fat_offset * sector + 4 * c)[0]
def chain(c):
	while 2 <= c <= cluster_count + 1:
		yield c
		c = fat(c)
offsets = [heap_offset * sector + (c - 2) * cluster_size + k
	for c in chain(root) for k in range(cluster_size)]
at = lambda i: offsets[i]
done = set()
for i in range(0, len(offsets), 32):
	if data[at(i)] != 0x85:
		continue
	count = data[at(i) + 1]
	entry = lambda k: data[at(i + 32 * k):at(i + 32 * k) + 32]
	name = b"".join(entry(k)[2:] for k in range(2, count + 1)) \
		.decode("utf-16-le")[:entry(1)[3]]
	if name not in ("deep", "name with spaces"):
		continue
	data[at(i) + 4] |= 0x01
	checksum = 0
	for k in range(32 * (count + 1)):
		if k in (2, 3):
			continue
		checksum = (((checksum << 15) | (checksum >> 1)) + data[at(i + k)]) & 0xffff
	struct.pack_into("<H", data, at(i) + 2, checksum)
	done.add(name)
assert done == {"deep", "name with spaces"}, done
open(sys.argv[1], "wb").write(data)
PY
fsck.exfat -n "$out/rodir.img"

# huge.img: read.img with a length for the file "gap-a" whose last cluster
# wraps around with 32 bits; deleting it must not free all clusters.
# upcase.img: read.img with a wrong checksum of the up-case table.
for i in huge upcase; do cp "$out/read.img" "$out/$i.img"; done
python3 - "$out/huge.img" "$out/upcase.img" <<'PY'
import struct, sys
def load(path):
	data = bytearray(open(path, "rb").read())
	fat_offset, fat_length, heap_offset, cluster_count, root = \
		struct.unpack_from("<IIIII", data, 80)
	sector = 1 << data[108]
	size = sector << data[109]
	offsets = []
	while 2 <= root <= cluster_count + 1:
		offsets += [heap_offset * sector + (root - 2) * size + k
			for k in range(0, size, 32)]
		root, = struct.unpack_from("<I", data, fat_offset * sector + 4 * root)
	return data, offsets, size
data, offsets, size = load(sys.argv[1])
done = 0
for i, at in enumerate(offsets):
	if data[at] != 0x85:
		continue
	entries = offsets[i:i + data[at + 1] + 1]
	name = b"".join(data[e + 2:e + 32] for e in entries[2:]) \
		.decode("utf-16-le")[:data[entries[1] + 3]]
	if name != "gap-a":
		continue
	stream = entries[1]
	first, = struct.unpack_from("<I", data, stream + 20)
	data[stream + 1] |= 2
	struct.pack_into("<Q", data, stream + 24, (2 ** 32 + 3 - first) * size)
	checksum = 0
	for k, e in enumerate(entries):
		for b in range(32):
			if k == 0 and b in (2, 3):
				continue
			checksum = (((checksum << 15) | (checksum >> 1)) + data[e + b]) \
				& 0xffff
	struct.pack_into("<H", data, at + 2, checksum)
	done += 1
assert done == 1
open(sys.argv[1], "wb").write(data)
data, offsets, size = load(sys.argv[2])
table = [at for at in offsets if data[at] == 0x82]
assert len(table) == 1
data[table[0] + 4] ^= 0xff
open(sys.argv[2], "wb").write(data)
PY

# the images are mostly empty: ship them compressed, the test unpacks
# them to work copies
for i in read small big damaged loop rodir huge upcase; do
	gzip -9 "$out/$i.img"
done

# the CI disk: QEMU attaches it as a second disk, the test finds it by
# its label, and the runner checks it with fsck.exfat afterwards
truncate -s 256M "$here/ci-disk.img"
mkfs.exfat -q -c 32K -L RKEXFATCI "$here/ci-disk.img"

cp "$here/test-exfat.sh" "$out/"
ls -l "$out"
