#!/bin/bash
# Test images only: FAT volume identification test. Runs at boot from the
# UserBootscript and by hand: bash /boot/home/tests/fat/test-fat.sh
# In QEMU four FAT disks are attached (see make-disks.sh); on other machines
# only the volumes that are present are checked.
fail=0
pass() { echo "OK $*"; }
bad() { echo "FAIL $*"; fail=1; }

mount_by_name() {	# label -> prints the mount point
	# mountvolume finds a volume by the name its identification gave it
	mountvolume "$1" 2>&1 | sed -n "s/.*mounted successfully at '\(.*\)'.*/\1/p"
}

data="FAT test written by RenkuOS"
found=0
for label in RKF32A RKF32B RKF32C RKF16; do
	dir=$(mount_by_name "$label")
	if [ -z "$dir" ] || [ ! -d "$dir" ]; then
		[ "$1" = "--ci" ] && bad "$label: identified and mounted by name"
		continue
	fi
	found=$((found + 1))
	pass "$label: identified and mounted by name"
	step=write
	mkdir -p "$dir/renkutest" && echo "$data" > "$dir/renkutest/file.txt" \
		&& step=unmount && sync && unmount "$dir" \
		&& step=remount && dir=$(mount_by_name "$label") && [ -n "$dir" ] \
		&& step=read && [ "$(cat "$dir/renkutest/file.txt")" = "$data" ] \
		&& step=ok
	if [ $step = ok ]; then
		pass "$label: file written, read back after a remount"
	else
		bad "$label: file written, read back after a remount (failed at: $step)"
		ls -la "$dir" "$dir/renkutest" 2>&1 | head -12
	fi
	[ -n "$dir" ] && unmount "$dir" 2>/dev/null && echo "fat: $label unmounted"
done

if [ "$1" = "--ci" ] || [ $found -gt 0 ]; then
	[ $fail = 0 ] && echo "ALL TESTS PASSED" || echo "SOME TESTS FAILED"
else
	echo "no test FAT disks attached"
fi
exit $fail
