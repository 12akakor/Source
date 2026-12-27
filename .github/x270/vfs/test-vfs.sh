#!/bin/bash
# Test images only: mounts disc images right after they were written, on BFS,
# FAT and NTFS. Runs at boot from the UserBootscript and by hand:
# bash /boot/home/tests/vfs/test-vfs.sh
here=$(cd "$(dirname "$0")" && pwd)
cd "$here"
fail=0
mnt=/tmp/vfs-mnt
pass() { echo "OK $*"; }
bad() { echo "FAIL $*"; fail=1; }
mkdir -p $mnt

fresh_check() {	# file system of the image, directory, name, count
	local i n=0
	for i in $(seq 1 "$4"); do
		gzip -dc "$here/$1.img.gz" > "$2/$1-$i" || break
		if mount -t "$1" "$2/$1-$i" $mnt; then
			(cd $mnt && sha256sum -c sha256) >/dev/null 2>&1 && n=$((n + 1))
			unmount $mnt
		fi
	done
	[ $n = "$4" ] && pass "$3: $n of $4 read correctly" \
		|| bad "$3: $n of $4 read correctly"
}

synced_check() {	# the images of fresh_check() are on the disk now
	local i n=0
	for i in $(seq 1 "$4"); do
		mount -t "$1" "$2/$1-$i" $mnt || continue
		(cd $mnt && sha256sum -c sha256) >/dev/null 2>&1 && n=$((n + 1))
		unmount $mnt
	done
	[ $n = "$4" ] && pass "$3, after sync: $n of $4 read correctly" \
		|| bad "$3, after sync: $n of $4 read correctly"
	# keep the files until here, so that every image got new blocks
	rm -f "$2/$1"-*
}

mkdir -p /tmp/vfs-bfs
for fs in iso9660 udf; do
	fresh_check $fs /tmp/vfs-bfs "$fs on bfs" 6
	sync
	synced_check $fs /tmp/vfs-bfs "$fs on bfs" 6
done

for outer in fat ntfs; do
	gzip -dc $outer.img.gz > /tmp/vfs-$outer.img
	sync
	mkdir -p /tmp/vfs-$outer
	if mount -t $outer /tmp/vfs-$outer.img /tmp/vfs-$outer; then
		for fs in iso9660 udf; do
			fresh_check $fs /tmp/vfs-$outer "$fs on $outer" 2
			sync
			synced_check $fs /tmp/vfs-$outer "$fs on $outer" 2
		done
		unmount /tmp/vfs-$outer || bad "$outer: unmount"
	else
		bad "$outer: mount"
	fi
	rm -f /tmp/vfs-$outer.img; rmdir /tmp/vfs-$outer
done
rm -rf /tmp/vfs-bfs; rmdir $mnt
[ $fail = 0 ] && echo "ALL TESTS PASSED" || echo "SOME TESTS FAILED"
exit $fail
