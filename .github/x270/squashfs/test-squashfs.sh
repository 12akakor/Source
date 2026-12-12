#!/bin/bash
# Test images only: mounts every SquashFS test image in this directory and
# checks its contents. Run: bash /boot/home/tests/squashfs/test-squashfs.sh
cd "$(dirname "$0")"
fail=0

mount_image() {	# image mountpoint -> prints the device
	local device
	device=$(diskimage register "$1" | sed -n 's/.*device "\(.*\)" with.*/\1/p')
	mkdir -p "$2"
	if [ -z "$device" ] || ! mount -t squashfs -ro "$device" "$2"; then
		echo "$1: could not mount ($device)"
		[ -n "$device" ] && diskimage unregister "$device" >/dev/null
		return 1
	fi
	echo "$device"
}

unmount_image() {	# mountpoint device
	unmount "$1" && rmdir "$1"
	diskimage unregister "$2" >/dev/null
}

for image in gzip xz zstd xz-bcj-4k gzip-1m-noexport; do
	mnt=/tmp/sq-$image
	if ! device=$(mount_image $image.sqfs $mnt); then
		echo "FAIL $image: $device"; fail=1; continue
	fi
	result=OK
	(cd $mnt && sha256sum --quiet -c SHA256SUMS) || result=FAIL
	links=$(cd $mnt && find . -type l -printf '%p -> %l\n' | sort)
	[ "$links" = "$(cat $mnt/SYMLINKS)" ] || { echo "symlinks differ"; result=FAIL; }
	[ "$(cat $mnt/deep/up-link)" = "Hello from SquashFS" ] || result=FAIL
	[ "$(ls $mnt/wide | wc -l)" = 1200 ] || { echo "wide: wrong count"; result=FAIL; }
	# /tmp is a symbolic link, so compare with the resolved mount point
	up=$(cd -P $mnt/deep/a/b/c/d/../.. && pwd -P)
	[ "$up" = "$(cd -P $mnt && pwd -P)/deep/a/b" ] \
		|| { echo ".. is wrong: $up"; result=FAIL; }
	[ "$(stat -c %i $mnt/deep/a/b/c/d/../..)" = "$(stat -c %i $mnt/deep/a/b)" ] \
		|| { echo ".. has the wrong inode"; result=FAIL; }
	touch $mnt/new 2>/dev/null && { echo "writing worked"; result=FAIL; }
	echo "$result $image"
	[ $result = OK ] || fail=1
	unmount_image $mnt $device
done

# lz4 is not supported: the mount must fail cleanly
if device=$(mount_image lz4.sqfs /tmp/sq-lz4 2>/dev/null); then
	echo "FAIL lz4: mounted"; fail=1; unmount_image /tmp/sq-lz4 $device
else
	echo "OK lz4 refused"
fi

# a damaged image: errors are fine, a crash or hang is not
if device=$(mount_image corrupt.sqfs /tmp/sq-corrupt 2>/dev/null); then
	find /tmp/sq-corrupt -type f -exec cat {} + >/dev/null 2>&1
	unmount_image /tmp/sq-corrupt $device
fi
echo "OK corrupt image survived"

[ $fail = 0 ] && echo "ALL TESTS PASSED" || echo "SOME TESTS FAILED"
exit $fail
