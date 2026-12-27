#!/bin/bash
# Test images only: mounts the EROFS images in this directory and checks
# their contents. Run: bash /boot/home/tests/erofs/test-erofs.sh
cd "$(dirname "$0")"
fail=0

mount_image() {	# image mountpoint -> prints the device
	local device
	device=$(diskimage register "$1" | sed -n 's/.*device "\(.*\)" with.*/\1/p')
	mkdir -p "$2"
	if [ -z "$device" ] || ! mount -t erofs -ro "$device" "$2" 2>/dev/null; then
		[ -n "$device" ] && diskimage unregister "$device" >/dev/null
		rmdir "$2"
		return 1
	fi
	echo "$device"
}

unmount_image() {	# mountpoint device
	unmount "$1" && rmdir "$1"
	diskimage unregister "$2" >/dev/null
}

for image in inline plain compact block512 chunk4k chunk64k; do
	mnt=/tmp/er-$image
	if ! device=$(mount_image $image.erofs $mnt); then
		echo "FAIL $image: could not mount"; fail=1; continue
	fi
	result=OK
	wrong() { echo "  $image: $*"; result=FAIL; }
	# large reads first, before the files are cached: inline tails and holes
	for f in r65537 r131073 r1000000 sparse; do
		[ "$(dd if=$mnt/$f bs=1M 2>/dev/null | sha256sum | cut -d' ' -f1)" \
			= "$(grep " \./$f\$" $mnt/SHA256SUMS | cut -d' ' -f1)" ] \
			|| wrong "large read of $f"
	done
	(cd $mnt && sha256sum --quiet -c SHA256SUMS) || wrong "file contents differ"
	links=$(cd $mnt && find . -type l -printf '%p -> %l\n' | sort)
	[ "$links" = "$(cat $mnt/SYMLINKS)" ] || wrong "symlinks differ"
	[ "$(cat $mnt/deep/up-link)" = "Hello from EROFS" ] || wrong "link to ../hello.txt"
	[ "$(ls $mnt/wide | wc -l)" = 1200 ] || wrong "wide has the wrong count"
	[ "$(ls $mnt/sort | wc -l)" = 6 ] || wrong "sort has the wrong count"
	up=$(cd -P $mnt/deep/a/b/c/d/../.. && pwd -P)
	[ "$up" = "$(cd -P $mnt && pwd -P)/deep/a/b" ] || wrong ".. is $up"
	[ "$(stat -c '%h %Y' $mnt/hello.txt)" = "1 1700000000" ] \
		|| wrong "links and time are $(stat -c '%h %Y' $mnt/hello.txt)"
	[ "$(stat -c '%h %i' $mnt/hard1)" = "2 $(stat -c %i $mnt/hard2)" ] \
		|| wrong "hard links"
	[ "$(stat -c %o $mnt/hello.txt)" = 65536 ] || wrong "I/O size"
	[ "$(stat -c %a $mnt/r4095)" = 600 ] || wrong "mode of r4095"
	ls $mnt/not-there 2>/dev/null && wrong "found a missing file"
	touch $mnt/new 2>/dev/null && wrong "writing worked"
	label=$image; [ $image = compact ] && label=EROFS
	name=$(df $mnt | sed -n 's/^ *Volume Name: "\(.*\)"$/\1/p')
	[ "$name" = "$label" ] || wrong "volume name is '$name'"
	# once more, from parallel readers
	for i in 1 2 3 4; do
		(cd $mnt && sha256sum --quiet -c SHA256SUMS >/dev/null 2>&1) &
		pids[$i]=$!
	done
	for i in 1 2 3 4; do wait ${pids[$i]} || wrong "parallel reader $i"; done
	echo "$result $image"
	[ $result = OK ] || fail=1
	unmount_image $mnt $device
done

for image in lz4 badsum rootfile; do
	if device=$(mount_image $image.erofs /tmp/er-no); then
		echo "FAIL $image is refused"; fail=1
		unmount_image /tmp/er-no $device
	else
		echo "OK $image is refused"
	fi
done

if device=$(mount_image speed.erofs /tmp/er-speed); then
	start=$(date +%s%N)
	(cd /tmp/er-speed && sha256sum --quiet -c SHA256SUMS) \
		&& echo "OK 64 MiB file, $(( ($(date +%s%N) - start) / 1000000 )) ms" \
		|| { echo "FAIL 64 MiB file"; fail=1; }
	unmount_image /tmp/er-speed $device
else
	echo "FAIL speed: could not mount"; fail=1
fi

if device=$(mount_image limits.erofs /tmp/er-limits); then
	result=OK
	wrong() { echo "  limits: $*"; result=FAIL; }
	link=$(readlink /tmp/er-limits/link1023)
	[ ${#link} = 1023 ] || wrong "link of 1023 bytes gives ${#link}"
	link=$(readlink /tmp/er-limits/link1024) && wrong "link of 1024 bytes gives ${#link}"
	size=$(stat -c %s /tmp/er-limits/huge 2>/dev/null) && wrong "file of $size bytes"
	head -c 1 /tmp/er-limits/endless >/dev/null 2>&1 && wrong "read a file without blocks"
	count=$(ls /tmp/er-limits/many 2>/dev/null | wc -l)
	ls /tmp/er-limits/many >/dev/null 2>&1 && wrong "no error for the damaged directory"
	[ "$count" = "$(cat limits.txt)" ] \
		|| wrong "damaged directory: $count entries, not $(cat limits.txt)"
	echo "$result limits"
	[ $result = OK ] || fail=1
	unmount_image /tmp/er-limits $device
else
	echo "FAIL limits: could not mount"; fail=1
fi

# errors are fine, a crash or hang is not
if device=$(mount_image corrupt.erofs /tmp/er-corrupt); then
	find /tmp/er-corrupt -type f -exec cat {} + >/dev/null 2>&1
	unmount_image /tmp/er-corrupt $device
fi
echo "OK damaged image survived"

if device=$(mount_image truncated.erofs /tmp/er-truncated); then
	ls -lR /tmp/er-truncated >/dev/null 2>&1
	find /tmp/er-truncated -type f -exec cat {} + >/dev/null 2>&1
	unmount_image /tmp/er-truncated $device
	echo "OK truncated image survived"
else
	echo "FAIL truncated: could not mount"; fail=1
fi

[ $fail = 0 ] && echo "ALL TESTS PASSED" || echo "SOME TESTS FAILED"
exit $fail
