#!/bin/bash
# Test images for test-f2fs.sh. linux.img and unclean.img were written by a
# Linux 6.8 kernel: one unmounted, the other switched off after an fsync().
# prealloc.img was filled with fallocate() by the same kernel, and flags.img has
# casefolded directories and compressed files of it, locked.img immutable and
# append-only ones.
# base.img was written with f2fs_shell; the bad ones are made from it.
set -e
cd "$(dirname "$0")"
mkdir -p out && cd out
make_image() {	# name size options
	local name=$1 size=$2; shift 2
	truncate -s "$size" "$name.img"
	mkfs.f2fs -q "$@" "$name.img"
}
make_image small 60M -l F2SMALL
make_image extra 200M -l F2EXTRA -O extra_attr,inode_checksum,sb_checksum,flexible_inline_xattr,inode_crtime,lost_found,verity,encrypt
make_image quota 100M -l F2QUOTA -O extra_attr,quota
gzip -dc ../linux.img.gz > damaged.img
python3 - <<'PY'
import random, struct
r = random.Random(4)
with open('damaged.img', 'r+b') as f:
    f.seek(1024 + 92); main = struct.unpack('<I', f.read(4))[0] * 4096
    f.seek(0, 2); end = f.tell()
    for i in range(20000):
        f.seek(r.randrange(main + 4096 * 8, end)); f.write(bytes([r.randrange(256)]))
PY
for name in own_node other_node volume_name missing_inode parent_is_file \
		parent_is_child root_is_file synced_circle missing_orphan \
		block_count; do
	gzip -dc ../base.img.gz > "bad-$name.img"
	python3 ../../../../src/tests/add-ons/kernel/file_systems/f2fs/damage_image.py \
		"bad-$name.img" "$name"
done
gzip -f *.img
cp ../linux.img.gz ../unclean.img.gz ../prealloc.img.gz ../flags.img.gz \
	../locked.img.gz ../test-f2fs.sh .
ls -la
