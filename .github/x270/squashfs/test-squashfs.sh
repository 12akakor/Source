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

for image in gzip xz zstd lzma lzo lz4 xz-bcj-4k gzip-1m-noexport \
		lzo-999-4k lz4hc-4k; do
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
	addattr test x $mnt/hello.txt 2>/dev/null \
		&& { echo "writing an attribute worked"; result=FAIL; }
	attrs=0
	while IFS=$'\t' read -r path name type hash; do
		attrs=$((attrs + 1))
		got=$(catattr "$name" "$mnt/$path" 2>/dev/null | head -n 1 \
			| awk -F ' : ' '{ print $2 }')
		[ "$got" = "$type" ] || { echo "attribute $path $name: type $got"; result=FAIL; }
		got=$(catattr -r "$name" "$mnt/$path" | sha256sum | cut -d ' ' -f 1)
		[ "$got" = "$hash" ] || { echo "attribute $path $name: wrong value"; result=FAIL; }
	done < $mnt/ATTRS
	[ $attrs -ge 7 ] || { echo "only $attrs attributes checked"; result=FAIL; }
	# the volume is named after the image file
	name=$(df $mnt | sed -n 's/^ *Volume Name: "\(.*\)"$/\1/p')
	[ "$name" = "$image" ] || { echo "volume name is '$name'"; result=FAIL; }
	echo "$result $image"
	[ $result = OK ] || fail=1
	unmount_image $mnt $device
done

# "mount" with a file instead of a device registers the file itself
mkdir -p /tmp/sq-file
if mount -t squashfs -ro zstd.sqfs /tmp/sq-file; then
	result=OK
	[ "$(cat /tmp/sq-file/hello.txt)" = "Hello from SquashFS" ] || result=FAIL
	name=$(df /tmp/sq-file | sed -n 's/^ *Volume Name: "\(.*\)"$/\1/p')
	[ "$name" = zstd ] || { echo "volume name is '$name'"; result=FAIL; }
	echo "$result mount of a file"
	[ $result = OK ] || fail=1
	unmount /tmp/sq-file
else
	echo "FAIL mount of a file"; fail=1
fi

# what a double-click in Tracker does: open the image with its preferred
# application (mountvolume), which mounts it at /<name> and opens a window
open lz4.sqfs
for i in $(seq 1 20); do
	[ -e /lz4/hello.txt ] && break
	sleep 1
done
type=$(catattr -r BEOS:TYPE lz4.sqfs 2>/dev/null | tr -d '\0')
if [ "$type" = application/x-squashfs-image ] \
		&& [ "$(cat /lz4/hello.txt 2>/dev/null)" = "Hello from SquashFS" ]; then
	echo "OK open lz4.sqfs"
else
	echo "FAIL open lz4.sqfs (type '$type', mounted: $(ls -d /lz4 2>&1))"; fail=1
fi
unmount /lz4 2>/dev/null

# a damaged image: errors are fine, a crash or hang is not
if device=$(mount_image corrupt.sqfs /tmp/sq-corrupt 2>/dev/null); then
	find /tmp/sq-corrupt -type f -exec cat {} + >/dev/null 2>&1
	unmount_image /tmp/sq-corrupt $device
fi
echo "OK corrupt image survived"

[ $fail = 0 ] && echo "ALL TESTS PASSED" || echo "SOME TESTS FAILED"
exit $fail
