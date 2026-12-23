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
	(cd "$work/utils" && ./autogen.sh && ./configure --enable-lzma --with-libzstd --with-zlib --disable-fuse \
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
# real text and binaries, with parts that occur more than once
mkdir code; cp "$here"/../../../src/system/kernel/fs/*.cpp code/
cp code/vfs.cpp code/vfs-copy.cpp; cp /bin/bash code/bash
(head -c 70000 code/vfs.cpp; cat r65537; tail -c 90000 code/vfs.cpp) > code/mixed
(echo shifted; cat code/bash) > code/shifted
head -c 14000000 /dev/zero > code/zeros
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
make_image lz4 -L lz4 -zlz4
make_image lz4old -L lz4old -zlz4 -Elegacy-compress
make_image lz4big -L lz4big -zlz4hc -C65536 -Eztailpacking
make_image lz4b512 -L lz4b512 -zlz4 -b512
make_image lzma -L lzma -zlzma -C65536 -Efragments
make_image deflate -L deflate -zdeflate -C16384 -Eztailpacking
make_image zstd -L zstd -zzstd -C131072 -Efragments
make_image two -L two -zlz4hc:lzma -C65536
# what the Fedora live images use
make_image fedora -L fedora -zlzma,6 -C1048576 -Eall-fragments,fragdedupe=inode
# refused for now
make_image 48bit -zlz4 -E48bit
# deduplicating the large file of zeros takes minutes
head -c 500000 /dev/zero > code/zeros
sed -i "s#^.*  ./code/zeros\$#$(sha256sum code/zeros | cut -d' ' -f1)  ./code/zeros#" SHA256SUMS
make_image dedupe -L dedupe -zlz4 -C65536 -Ededupe
# 64 MiB in one file, to measure reading
mkdir "$work/big"; head -c 64M /dev/urandom > "$work/big/data"
(cd "$work/big" && sha256sum data > SHA256SUMS)
"$MKFS" --quiet -L speed "$out/speed.erofs" "$work/big"

# the same with 64 MiB of source code, compressed like Fedora does and with LZ4
mkdir "$work/code"
(find "$here/../../../src" "$here/../../../headers" -type f -print0 | sort -z \
	| xargs -0 cat || true) 2>/dev/null | head -c 64M > "$work/code/data"
(cd "$work/code" && sha256sum data > SHA256SUMS)
"$MKFS" --quiet -L speedlzma -zlzma,6 -C1048576 -Eall-fragments \
	"$out/speedlzma.erofs" "$work/code"
"$MKFS" --quiet -L speedlz4 -zlz4hc -C65536 "$out/speedlz4.erofs" "$work/code"

# damaged inodes and directories: reading may fail, nothing may crash
for name in inline lz4big fedora; do
python3 - "$out/$name.erofs" "$out/corrupt-$name.erofs" <<'PY'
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
open(sys.argv[2].replace("corrupt-", "badsum-"), "wb").write(data)
PY
done
mv "$out/badsum-inline.erofs" "$out/badsum.erofs"; rm "$out"/badsum-*
# cut off in the middle of a block, among the inodes at the end
head -c -112640 "$out/inline.erofs" > "$out/truncated.erofs"
cp "$here/test-erofs.sh" "$out/"
ls -l "$out"
