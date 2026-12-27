#!/bin/bash
# Test images only: builds the EROFS images that go into
# /boot/home/tests/erofs. Runs on the CI runner. mkfs.erofs is built from
# source, as the version of the runner's package differs per release.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
out=$here/out
work=$(mktemp -d)
rm -rf "$out"; mkdir -p "$out"

if [ -z "${MKFS:-}" ]; then
	git clone -q --depth 1 -b v1.9.4 https://github.com/erofs/erofs-utils "$work/utils"
	(cd "$work/utils" && ./autogen.sh && ./configure --enable-lzma --disable-fuse \
		&& make -j"$(nproc)") > "$work/build.log" 2>&1 \
		|| { tail -30 "$work/build.log"; exit 1; }
	MKFS=$work/utils/mkfs/mkfs.erofs
fi
"$MKFS" -V

# sizes around block, inline and chunk borders, holes, links, deep and wide
# directories, names that sort in unusual ways
T=$work/tree; mkdir -p "$T"; cd "$T"
: > empty
echo "Hello from EROFS" > hello.txt
for n in 1 511 512 513 4000 4032 4064 4095 4096 4097 8191 8192 8193 65535 \
		65536 65537 131073 1000000; do
	head -c $n /dev/urandom > r$n
done
(yes "a line of text for erofs" || true) | head -c 1000000 > text
truncate -s 2M sparse; printf 'end' >> sparse
mkdir -p deep/a/b/c/d/e/f/g/h/i/j; echo deep > deep/a/b/c/d/e/f/g/h/i/j/file
mkdir wide; for i in $(seq 1 1200); do echo $i > wide/file-$i; done
mkdir sort; touch sort/a sort/ab sort/a.b sort/A sort/é "sort/a b"
ln -s hello.txt link-to-hello; ln -s deep/a/b/c link-to-dir
ln -s /nonexistent dangling; ln -s ../hello.txt deep/up-link
mkdir emptydir; echo x > "$(printf 'n%.0s' $(seq 1 255))"
echo hard > hard1; ln hard1 hard2
cp /bin/true hosttrue; chmod 600 r4095
touch -d @1700000000 hello.txt
find . -type f ! -name SHA256SUMS -print0 | sort -z | xargs -0 sha256sum > SHA256SUMS
find . -type l -printf '%p -> %l\n' | sort > SYMLINKS

make_image() {	# name options
	local name=$1; shift
	"$MKFS" --quiet --all-root "$@" "$out/$name.erofs" "$T"
}
make_image inline -L inline
make_image plain -L plain -Enoinline_data
make_image compact -T1700000000 -Eforce-inode-compact
make_image block512 -L block512 -b512
make_image chunk4k -L chunk4k --chunksize=4096
make_image chunk64k -L chunk64k --chunksize=65536 -Eforce-chunk-indexes
# refused for now
make_image lz4 -zlz4
# 64 MiB in one file, to measure reading
mkdir "$work/big"; head -c 64M /dev/urandom > "$work/big/data"
(cd "$work/big" && sha256sum data > SHA256SUMS)
"$MKFS" --quiet -L speed "$out/speed.erofs" "$work/big"

# damaged inodes and directories: reading may fail, nothing may crash
python3 - "$out/inline.erofs" "$out/corrupt.erofs" <<'PY'
import random, sys
data = bytearray(open(sys.argv[1], "rb").read())
random.seed(271)
data[1024 + 8] &= 0xfe	# no checksum
for _ in range(400):
	data[random.randrange(1024 + 128, len(data))] = random.randrange(256)
# mkfs.erofs puts the inodes and directories at the end, except the root
for _ in range(60):
	data[random.randrange(len(data) - 120000, len(data))] = random.randrange(256)
open(sys.argv[2], "wb").write(data)
data = bytearray(open(sys.argv[1], "rb").read())
data[1024 + 0x40] ^= 1	# the checksum no longer matches
open(sys.argv[2].replace("corrupt", "badsum"), "wb").write(data)
PY
# the root directory turned into a regular file
python3 - "$out/inline.erofs" "$out/rootfile.erofs" <<'PY'
import struct, sys
data = bytearray(open(sys.argv[1], "rb").read())
data[1024 + 8] &= 0xfe	# no checksum
nid, = struct.unpack_from("<H", data, 1024 + 14)
meta, = struct.unpack_from("<I", data, 1024 + 40)
offset = (meta << data[1024 + 12]) + nid * 32 + 4
mode, = struct.unpack_from("<H", data, offset)
assert mode & 0o170000 == 0o040000, oct(mode)
struct.pack_into("<H", data, offset, 0o100000 | (mode & 0o7777))
open(sys.argv[2], "wb").write(data)
PY
# sizes at and behind the limits, and a directory that is damaged halfway
L=$work/limits; mkdir -p "$L/many"
ln -s "$(printf 'a%.0s' $(seq 1 1023))" "$L/link1023"
ln -s "$(printf 'a%.0s' $(seq 1 1024))" "$L/link1024"
echo huge > "$L/huge"; echo endless > "$L/endless"
for i in $(seq 1 1200); do : > "$L/many/file-$i"; done
"$MKFS" --quiet --all-root -L limits -Enoinline_data -Eforce-inode-extended \
	-x-1 "$work/limits.erofs" "$L"
python3 - "$work/limits.erofs" "$out/limits.erofs" "$out/limits.txt" <<'PY'
import struct, sys
data = bytearray(open(sys.argv[1], "rb").read())
data[1024 + 8] &= 0xfe	# no checksum
bits = data[1024 + 12]
meta, = struct.unpack_from("<I", data, 1024 + 40)

def inode(nid):
	return (meta << bits) + nid * 32

def blocks(nid):
	size, = struct.unpack_from("<Q", data, inode(nid) + 8)
	start, = struct.unpack_from("<I", data, inode(nid) + 16)
	result = [(start << bits) + i for i in range(0, size, 1 << bits)]
	# directories have their last block behind the inode
	if data[inode(nid)] >> 1 & 7 == 2:
		result[-1] = inode(nid) + 64
	return result

def entries(block):
	return struct.unpack_from("<H", data, block + 8)[0] // 12

root, = struct.unpack_from("<H", data, 1024 + 14)
found = {}
for block in blocks(root):
	for i in range(entries(block)):
		nid, name = struct.unpack_from("<QH", data, block + i * 12)
		for wanted in (b"huge", b"many", b"endless"):
			if data[block + name:].startswith(wanted):
				found[wanted] = nid
assert struct.unpack_from("<Q", data, inode(found[b"huge"]) + 8)[0] == 5
struct.pack_into("<Q", data, inode(found[b"huge"]) + 8, 2 ** 63 - 1)
# inline data, but with the size of a file that has other blocks as well
offset = inode(found[b"endless"])
struct.pack_into("<H", data, offset, 2 << 1 | 1)
struct.pack_into("<QI", data, offset + 8, 2 ** 49 + 4, 0xffffffff)
many = blocks(found[b"many"])
assert len(many) > 4
# "." and ".." are in the first block and ls does not show them
print(sum(entries(block) for block in many[:3]) - 2,
	file=open(sys.argv[3], "w"))
struct.pack_into("<H", data, many[3] + 8, 1)
open(sys.argv[2], "wb").write(data)
PY
# cut off in the middle of a block, among the inodes at the end
head -c -112640 "$out/inline.erofs" > "$out/truncated.erofs"
cp "$here/test-erofs.sh" "$out/"
ls -l "$out"
