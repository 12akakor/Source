#!/bin/bash
# Test images only: exFAT read, write and stress test. Runs at boot from the
# UserBootscript and by hand: bash /boot/home/tests/exfat/test-exfat.sh
# Every line that starts with OK or FAIL is one check.
cd "$(dirname "$0")"
here=$PWD
work=$here/work
fail=0
stressSeconds=${EXFAT_STRESS_SECONDS:-90}

pass() { echo "OK $*"; }
bad() { echo "FAIL $*"; fail=1; }

mount_image() {	# image mountpoint -> prints the device
	local device
	device=$(diskimage register "$1" | sed -n 's/.*device "\(.*\)" with.*/\1/p')
	mkdir -p "$2"
	if [ -z "$device" ] || ! mount -t exfat "$device" "$2"; then
		echo "$1: could not mount ($device)" >&2
		[ -n "$device" ] && diskimage unregister "$device" >/dev/null
		return 1
	fi
	echo "$device"
}

unmount_image() {	# mountpoint device
	unmount "$1" && rmdir "$1"
	diskimage unregister "$2" >/dev/null
}

free_bytes() {
	stat -f -c '%a %S' "$1" | awk '{ print $1 * $2 }'
}

same() {	# reference file, file on exFAT
	cmp -s "$1" "$2"
}

# --- the write checks, on any mounted exFAT directory -------------------

write_checks() {	# directory tag
	local t=$1/rw-$2 r=0 s
	rm -rf "$t"
	mkdir -p "$t" || { bad "$2: mkdir"; return; }

	# sizes around sector and cluster borders
	for s in 0 1 511 512 513 4095 4096 4097 32767 32768 32769 131071 \
			131072 131073 1000000 5000000; do
		head -c $s /dev/urandom > /tmp/exfat-ref
		cp /tmp/exfat-ref "$t/size-$s" && same /tmp/exfat-ref "$t/size-$s" \
			|| { echo "  size $s differs"; r=1; }
	done
	[ $r = 0 ] && pass "$2: write sizes" || bad "$2: write sizes"

	# append, overwrite in the middle, shrink and grow
	r=0
	head -c 100000 /dev/urandom > /tmp/exfat-ref
	cp /tmp/exfat-ref "$t/edit"
	head -c 70000 /dev/urandom > /tmp/exfat-chunk
	cat /tmp/exfat-chunk >> /tmp/exfat-ref
	cat /tmp/exfat-chunk >> "$t/edit"
	same /tmp/exfat-ref "$t/edit" || { echo "  append differs"; r=1; }
	dd if=/tmp/exfat-chunk of=/tmp/exfat-ref bs=1000 seek=7 count=20 \
		conv=notrunc 2>/dev/null
	dd if=/tmp/exfat-chunk of="$t/edit" bs=1000 seek=7 count=20 \
		conv=notrunc 2>/dev/null
	same /tmp/exfat-ref "$t/edit" || { echo "  overwrite differs"; r=1; }
	truncate -s 12345 /tmp/exfat-ref "$t/edit"
	same /tmp/exfat-ref "$t/edit" || { echo "  shrink differs"; r=1; }
	truncate -s 300000 /tmp/exfat-ref "$t/edit"
	same /tmp/exfat-ref "$t/edit" || { echo "  grow differs"; r=1; }
	[ $r = 0 ] && pass "$2: append, overwrite, truncate" \
		|| bad "$2: append, overwrite, truncate"

	# names
	r=0
	local long
	long=$(printf 'n%.0s' $(seq 1 255))
	echo long > "$t/$long" && [ "$(cat "$t/$long")" = long ] || r=1
	echo unicode > "$t/Überlange naam ñ 日本語 файл.txt" \
		&& [ "$(cat "$t/Überlange naam ñ 日本語 файл.txt")" = unicode ] || r=1
	# exFAT names are case-insensitive: another case finds the same file.
	# mv refuses a case-only rename ("are the same file"), so it goes
	# through another name, as Tracker does.
	echo case > "$t/lower" && [ "$(cat "$t/LOWER")" = case ] || r=1
	mv "$t/lower" "$t/case-tmp" && mv "$t/case-tmp" "$t/LOWER" \
		&& [ "$(ls "$t" | grep -ci '^lower$')" = 1 ] \
		&& [ "$(ls "$t" | grep -c '^LOWER$')" = 1 ] || r=1
	[ $r = 0 ] && pass "$2: names" || bad "$2: names"

	# directories and renames
	r=0
	mkdir -p "$t/d1/d2/d3" && echo deep > "$t/d1/d2/d3/file" || r=1
	mv "$t/d1" "$t/d1b" && [ "$(cat "$t/d1b/d2/d3/file")" = deep ] || r=1
	mv "$t/size-4096" "$t/d1b/d2/" && [ -f "$t/d1b/d2/size-4096" ] \
		&& [ ! -e "$t/size-4096" ] || r=1
	rmdir "$t/d1b" 2>/dev/null && r=1
	echo replaced > "$t/target" && echo source > "$t/source" \
		&& mv "$t/source" "$t/target" && [ "$(cat "$t/target")" = source ] \
		&& [ ! -e "$t/source" ] || r=1
	[ $r = 0 ] && pass "$2: directories and renames" \
		|| bad "$2: directories and renames"

	# a directory that grows over several clusters and shrinks again
	r=0
	mkdir "$t/many"
	for s in $(seq 1 600); do
		echo $s > "$t/many/a-somewhat-longer-file-name-$s"
	done
	[ "$(ls "$t/many" | wc -l)" = 600 ] || r=1
	for s in $(seq 1 2 600); do
		rm "$t/many/a-somewhat-longer-file-name-$s"
	done
	[ "$(ls "$t/many" | wc -l)" = 300 ] || r=1
	[ "$(cat "$t/many/a-somewhat-longer-file-name-600")" = 600 ] || r=1
	rm -r "$t/many" && [ ! -e "$t/many" ] || r=1
	[ $r = 0 ] && pass "$2: large directory" || bad "$2: large directory"

	# two files that grow by one cluster in turn: both end up fragmented,
	# so after the remount their reads go through FAT chains with many runs
	r=0
	# 4 KiB steps: with larger clusters the files still alternate per cluster
	local cluster=4096
	rm -f /tmp/exfat-frag-a /tmp/exfat-frag-b
	for s in $(seq 1 160); do
		head -c $cluster /dev/urandom > /tmp/exfat-chunk
		cat /tmp/exfat-chunk >> /tmp/exfat-frag-a
		cat /tmp/exfat-chunk >> "$t/frag-a"
		head -c $cluster /dev/urandom > /tmp/exfat-chunk
		cat /tmp/exfat-chunk >> /tmp/exfat-frag-b
		cat /tmp/exfat-chunk >> "$t/frag-b"
	done
	same /tmp/exfat-frag-a "$t/frag-a" && same /tmp/exfat-frag-b "$t/frag-b" \
		|| r=1
	[ $r = 0 ] && pass "$2: interleaved, fragmented files" \
		|| bad "$2: interleaved, fragmented files"

	# times (exFAT stores even seconds)
	touch -d "2020-01-02 03:04:06" "$t/edit"
	[ "$(stat -c %Y "$t/edit")" = "$(date -d "2020-01-02 03:04:06" +%s)" ] \
		&& pass "$2: modification time" || bad "$2: modification time"

	# a write past the end zeroes the gap, also over clusters that a
	# deleted file left behind
	head -c 3000000 /dev/urandom > "$t/old" && rm "$t/old"
	printf x | dd of="$t/sparse" bs=1 seek=2999999 conv=notrunc 2>/dev/null
	{ head -c 2999999 /dev/zero; printf x; } > /tmp/exfat-ref
	same /tmp/exfat-ref "$t/sparse" && pass "$2: write past the end zeroes the gap" \
		|| bad "$2: write past the end zeroes the gap"

	# a file created read-only can be written through the descriptor that
	# created it (the shell with umask 0222, cp of a 0444 file)
	r=0
	(umask 0222 && echo created > "$t/ro-new") || r=1
	[ "$(cat "$t/ro-new")" = created ] || { echo "  ro-new: '$(cat "$t/ro-new")'"; r=1; }
	[ "$(stat -c %A "$t/ro-new")" = -r--r--r-- ] \
		|| { echo "  ro-new mode $(stat -c %A "$t/ro-new")"; r=1; }
	head -c 100000 /dev/urandom > /tmp/exfat-ro && chmod 444 /tmp/exfat-ro
	cp /tmp/exfat-ro "$t/ro-copy" && same /tmp/exfat-ro "$t/ro-copy" \
		|| { echo "  ro-copy differs"; r=1; }
	rm -f /tmp/exfat-ro
	[ $r = 0 ] && pass "$2: write a file created read-only" \
		|| bad "$2: write a file created read-only"

	# times or mode changed while the data is only in the file cache:
	# "cp -a" of a tree, and touch or chmod on a file that is still open.
	# Checked separately after the remount (the data must not read as zeros).
	rm -rf /tmp/exfat-tree
	mkdir -p /tmp/exfat-tree/sub/deeper
	for i in $(seq 1 40); do
		head -c $((i * 997)) /dev/urandom > /tmp/exfat-tree/f$i
	done
	for i in $(seq 1 10); do
		head -c $((i * 3001)) /dev/urandom > /tmp/exfat-tree/sub/deeper/g$i
	done
	touch -d "2021-05-06 07:08:10" /tmp/exfat-tree/f1
	cp -a /tmp/exfat-tree "$t/cp-a" || r=1
	mkdir "$t/open"
	exec 3> "$t/open/touched"; echo "touched while open" >&3
	touch "$t/open/touched"; exec 3>&-
	exec 3> "$t/open/chmodded"; echo "chmodded while open" >&3
	chmod 600 "$t/open/chmodded"; exec 3>&-
	exec 3> "$t/open/closed-first"; echo "touched after close" >&3
	exec 3>&-; touch "$t/open/closed-first"
	(cd "$t" && find cp-a open -type f -print0 | xargs -0 sha256sum) \
		> "/tmp/exfat-meta-$2"
	[ $(wc -l < "/tmp/exfat-meta-$2") = 53 ] \
		&& pass "$2: cp -a, touch and chmod on open files" \
		|| bad "$2: cp -a, touch and chmod on open files"

	# the dates of the copy: cp sets them before it closes the file
	(cd /tmp/exfat-tree && find . -type f -print0 | sort -z \
		| xargs -0 stat -c '%Y %n') > /tmp/exfat-times
	(cd "$t/cp-a" && find . -type f -print0 | sort -z \
		| xargs -0 stat -c '%Y %n') > /tmp/exfat-times-copy
	cmp /tmp/exfat-times /tmp/exfat-times-copy \
		&& pass "$2: cp -a keeps the dates" || bad "$2: cp -a keeps the dates"
	cp /tmp/exfat-times "/tmp/exfat-times-$2"

	echo "  $(($(free_bytes "$1") / 1000000)) MB free"
	# in the background: if two renames hang, it cannot be killed either
	./exfat_write_test "$1" > "/tmp/exfat-program-$2" 2>&1 &
	local program=$!
	for s in $(seq 1 300); do
		kill -0 $program 2>/dev/null || break
		sleep 1
	done
	# the CI waits for the last line of this script, so leave out that line
	sed '/TESTS/d; s/^/  /' "/tmp/exfat-program-$2"
	grep -q "^ALL TESTS PASSED" "/tmp/exfat-program-$2" \
		&& pass "$2: exfat_write_test ($s s)" \
		|| bad "$2: exfat_write_test ($s s)"
	mkdir -p "$t/program"
	mv "$1/exfat_write_test/up" "$1/exfat_write_test/mapped" "$t/program/"
	rm -rf "$1/exfat_write_test"
	# with large clusters, 600 files leave no room for the other checks
	ls "$t/program/up" | tail -n +51 | sed "s|^|$t/program/up/|" | xargs rm

	# move files up into the root folder, which has to grow as well
	r=0
	mkdir "$1/top"
	for s in $(seq 1 300); do
		long=$(printf 'top%0197d' $s)
		echo $s > "$1/top/$long" && mv "$1/top/$long" "$1/" \
			&& [ "$(cat "$1/$long")" = $s ] || r=1
	done
	[ "$(ls "$1" | grep -c '^top0')" = 300 ] || r=1
	rmdir "$1/top" && rm "$1"/top0* || r=1
	[ $r = 0 ] && pass "$2: move files up into the root folder" \
		|| bad "$2: move files up into the root folder"

	# what stays: checked again after the next mount
	(cd "$t" && find . -type f -print0 | xargs -0 sha256sum) \
		> "/tmp/exfat-manifest-$2"
}

persist_check() {	# directory tag
	(cd "$1/rw-$2/cp-a" && find . -type f -print0 | sort -z \
		| xargs -0 stat -c '%Y %n') > /tmp/exfat-times-copy
	cmp "/tmp/exfat-times-$2" /tmp/exfat-times-copy \
		&& pass "$2: dates of cp -a intact after remount" \
		|| bad "$2: dates of cp -a intact after remount"
	(cd "$1/rw-$2" && sha256sum --quiet -c "/tmp/exfat-manifest-$2") \
		&& pass "$2: files intact after remount" \
		|| bad "$2: files intact after remount"
	(cd "$1/rw-$2" && sha256sum --quiet -c "/tmp/exfat-meta-$2") \
		&& pass "$2: cp -a and open-file touch/chmod intact after remount" \
		|| bad "$2: cp -a and open-file touch/chmod intact after remount"
}

# --- stress: three writers at once, then a remount ----------------------

stress_worker() {	# directory id end-time
	local dir=$1/w$2 n=0 op f g size
	declare -A sums refs
	mkdir -p "$dir" /tmp/exfat-stress-refs
	while [ $SECONDS -lt $3 ]; do
		n=$((n + 1))
		op=$((RANDOM % 8))
		local names=("${!sums[@]}")
		local count=${#names[@]}
		[ $count = 0 ] && op=0
		# keep some room: a full volume is tested on its own
		[ $count != 0 ] && [ $(free_bytes "$1") -lt 4000000 ] && op=5
		f=${names[$((RANDOM % (count > 0 ? count : 1)))]}
		case $op in
			0|1|2)	# new file
				f=$dir/f$n
				size=$(( (RANDOM * 32768 + RANDOM) % 300000 ))
				head -c $size /dev/urandom > /tmp/exfat-s$2
				if ! cp /tmp/exfat-s$2 "$f" || ! same /tmp/exfat-s$2 "$f"; then
					echo "FAIL stress w$2: write $f"; return 1
				fi
				sums[$f]=$(sha256sum < /tmp/exfat-s$2 | cut -d ' ' -f 1)
				# a reference copy on BFS, to show what went wrong if the
				# file reads back wrong after the remount
				refs[$f]=/tmp/exfat-stress-refs/$2-$n
				cp /tmp/exfat-s$2 "${refs[$f]}";;
			3)	# append
				cp "$f" /tmp/exfat-s$2
				head -c $((RANDOM * 3)) /dev/urandom > /tmp/exfat-c$2
				cat /tmp/exfat-c$2 >> /tmp/exfat-s$2
				cat /tmp/exfat-c$2 >> "$f"
				same /tmp/exfat-s$2 "$f" \
					|| { echo "FAIL stress w$2: append $f"; return 1; }
				sums[$f]=$(sha256sum < /tmp/exfat-s$2 | cut -d ' ' -f 1)
				cp /tmp/exfat-s$2 "${refs[$f]}";;
			4)	# rename, sometimes into the shared directory
				g=$dir/r$n
				[ $((RANDOM % 2)) = 0 ] && g=$1/shared/w$2-r$n
				mv "$f" "$g" || { echo "FAIL stress w$2: rename $f"; return 1; }
				sums[$g]=${sums[$f]}
				refs[$g]=${refs[$f]}
				unset "sums[$f]" "refs[$f]";;
			5)	# delete
				rm "$f" || { echo "FAIL stress w$2: delete $f"; return 1; }
				rm -f "${refs[$f]}"
				unset "sums[$f]" "refs[$f]";;
			6)	# read back
				[ "$(sha256sum < "$f" | cut -d ' ' -f 1)" = "${sums[$f]}" ] \
					|| { echo "FAIL stress w$2: content of $f"; return 1; };;
			7)	# directory churn
				mkdir -p "$dir/sub$n/x" && rmdir "$dir/sub$n/x" \
					&& rmdir "$dir/sub$n" \
					|| { echo "FAIL stress w$2: mkdir/rmdir"; return 1; };;
		esac
	done
	for f in "${!sums[@]}"; do
		echo "${sums[$f]}  $f"
	done > "/tmp/exfat-stress-$2"
	for f in "${!refs[@]}"; do
		echo "${refs[$f]} $f"
	done > "/tmp/exfat-refs-$2"
	echo "stress w$2: $n operations, ${#sums[@]} files kept"
}

stress() {	# directory tag
	local end=$((SECONDS + stressSeconds)) r=0 i
	rm -rf "$1/stress" /tmp/exfat-stress-refs
	mkdir -p "$1/stress/shared"
	for i in 1 2 3; do
		stress_worker "$1/stress" $i $end > "/tmp/exfat-log-$i" 2>&1 &
	done
	wait
	for i in 1 2 3; do
		cat "/tmp/exfat-log-$i"
		grep -q '^FAIL' "/tmp/exfat-log-$i" && r=1
		[ -f "/tmp/exfat-stress-$i" ] || r=1
	done
	[ $r = 0 ] && pass "$2: stress, 3 writers for ${stressSeconds}s" \
		|| bad "$2: stress, 3 writers for ${stressSeconds}s"
}

# what differs in a file that reads back wrong: sizes, where the
# difference starts and ends, and whether the file has zeros there
explain() {	# reference file
	local ref=$1 f=$2 diffs
	diffs=$(cmp -l "$ref" "$f" 2>/dev/null)
	echo "  $f: size $(stat -c %s "$f"), expected $(stat -c %s "$ref")," \
		"$(echo "$diffs" | grep -c .) bytes differ, offsets" \
		"$(echo "$diffs" | head -n 1 | awk '{ print $1 - 1 }') to" \
		"$(echo "$diffs" | tail -n 1 | awk '{ print $1 - 1 }')," \
		"$(echo "$diffs" | awk '$3 == 0' | grep -c .) of them zero on disk"
	cmp "$ref" "$f" 2>&1 | sed 's/^/  /'
}

stress_persist() {	# tag
	local r=0 i path ref
	for i in 1 2 3; do
		sha256sum --quiet -c "/tmp/exfat-stress-$i" 2>/dev/null \
			| sed -n 's/: FAILED$//p' > /tmp/exfat-failed
		[ -s /tmp/exfat-failed ] && r=1
		while read -r path; do
			ref=$(grep -F " $path" "/tmp/exfat-refs-$i" | head -n 1 \
				| cut -d ' ' -f 1)
			explain "$ref" "$path"
		done < /tmp/exfat-failed
	done
	[ $r = 0 ] && pass "$1: stress files intact after remount" \
		|| bad "$1: stress files intact after remount"
}

# --- the runs ------------------------------------------------------------

rm -rf "$work"; mkdir -p "$work"
echo "exfat: boot volume has $(( $(free_bytes "$here") / 1048576 )) MB free"
for i in read small big damaged loop rodir huge upcase; do
	gzip -dc $i.img.gz > "$work/$i.img" || bad "unpack $i.img"
done

# read.img: what Linux wrote, then our writes next to it
if device=$(mount_image "$work/read.img" /tmp/ex-read); then
	(cd /tmp/ex-read && sha256sum --quiet -c SHA256SUMS) \
		&& pass "read: files written by Linux" \
		|| bad "read: files written by Linux"
	[ "$(ls /tmp/ex-read/wide | wc -l)" = 300 ] \
		&& pass "read: directory with 300 entries" \
		|| bad "read: directory with 300 entries"
	write_checks /tmp/ex-read read
	rm /tmp/ex-read/fragmented && [ ! -e /tmp/ex-read/fragmented ] \
		&& pass "read: delete a fragmented file" \
		|| bad "read: delete a fragmented file"
	# 4 KiB clusters and two or three writers: the files fragment
	stress /tmp/ex-read read
	unmount_image /tmp/ex-read "$device"
	device=$(mount_image "$work/read.img" /tmp/ex-read) || bad "read: remount"
	persist_check /tmp/ex-read read
	stress_persist read
	(cd /tmp/ex-read && grep -v ' \./fragmented$' SHA256SUMS \
		| sha256sum --quiet -c -) \
		&& pass "read: Linux files intact after our writes" \
		|| bad "read: Linux files intact after our writes"
	unmount_image /tmp/ex-read "$device"
else
	bad "read: mount"
fi

# small.img: fill it up, then free the space again
if device=$(mount_image "$work/small.img" /tmp/ex-small); then
	before=$(free_bytes /tmp/ex-small)
	dd if=/dev/zero of=/tmp/ex-small/fill bs=65536 2>/tmp/exfat-dd
	grep -qi "no space\|space left\|device full" /tmp/exfat-dd \
		&& pass "small: full volume gives 'no space left'" \
		|| { cat /tmp/exfat-dd; bad "small: full volume gives 'no space left'"; }
	[ "$(free_bytes /tmp/ex-small)" -lt 65536 ] \
		&& pass "small: no free space reported" \
		|| bad "small: no free space reported ($(free_bytes /tmp/ex-small))"
	rm /tmp/ex-small/fill
	# the root directory may have kept a cluster for the entry
	[ "$(free_bytes /tmp/ex-small)" -ge $((before - 131072)) ] \
		&& pass "small: space returned after delete" \
		|| bad "small: space returned after delete ($before, $(free_bytes /tmp/ex-small))"
	echo after > /tmp/ex-small/after && [ "$(cat /tmp/ex-small/after)" = after ] \
		&& pass "small: write after a full volume" \
		|| bad "small: write after a full volume"
	unmount_image /tmp/ex-small "$device"
else
	bad "small: mount"
fi

# big.img: 128 KiB clusters, a 40 MB file and the stress test
if device=$(mount_image "$work/big.img" /tmp/ex-big); then
	write_checks /tmp/ex-big big
	head -c 40000000 /dev/urandom > /tmp/exfat-large
	cp /tmp/exfat-large /tmp/ex-big/large && same /tmp/exfat-large /tmp/ex-big/large \
		&& pass "big: 40 MB file" || bad "big: 40 MB file"
	rm /tmp/exfat-large
	rm /tmp/ex-big/large
	stress /tmp/ex-big big
	unmount_image /tmp/ex-big "$device"
	device=$(mount_image "$work/big.img" /tmp/ex-big) || bad "big: remount"
	persist_check /tmp/ex-big big
	stress_persist big
	unmount_image /tmp/ex-big "$device"
else
	bad "big: mount"
fi

# the CI disk (only in the QEMU run): the runner checks it afterwards with
# fsck.exfat and the MANIFEST written here
if mountvolume RKEXFATCI 2>/dev/null && [ -d /RKEXFATCI ]; then
	write_checks /RKEXFATCI ci
	# two rounds: a stress failure here was seen once and not again
	for round in 1 2; do
		stress /RKEXFATCI "ci round $round"
		# "mountvolume -u" also removes the mount point mountvolume made
		mountvolume -u RKEXFATCI && mountvolume RKEXFATCI \
			&& [ -d /RKEXFATCI ] || bad "ci: remount"
		persist_check /RKEXFATCI ci
		stress_persist "ci round $round"
	done
	(cd /RKEXFATCI && find . -type f ! -name MANIFEST -print0 \
		| xargs -0 sha256sum > MANIFEST)
	sync
	mountvolume -u RKEXFATCI && echo "exfat: ci disk unmounted"

	# the runner plugs in a USB stick when it reads this, makes a screenshot
	# when the prompt is open, and then presses Enter: "Mount read-only"
	echo "exfat: plug the stick in now"
	prompt=0
	for i in $(seq 1 60); do
		# [w]: ps shows the arguments of this grep as well
		ps -a 2>/dev/null | grep -q "[w]>Mount warning" && { prompt=1; break; }
		[ -d /RKSTICK ] && break
		sleep 1
	done
	sleep 3
	if [ $prompt = 1 ]; then
		pass "stick: the user is asked how to mount it"
		[ ! -d /RKSTICK ] && pass "stick: it is not mounted before the answer" \
			|| bad "stick: it is not mounted before the answer"
	else
		[ -d /RKSTICK ] && bad "stick: it was mounted without a question" \
			|| bad "stick: no question and no volume"
	fi
	echo "exfat: the prompt was looked for"
	for i in $(seq 1 60); do [ -d /RKSTICK ] && break; sleep 1; done
	[ "$(cat /RKSTICK/hello 2>/dev/null)" = "hello" ] \
		&& pass "stick: it is mounted" || bad "stick: it is mounted"
	if touch /RKSTICK/new 2>/dev/null; then
		bad "stick: \"Mount read-only\" does not allow writing"
	else
		pass "stick: \"Mount read-only\" does not allow writing"
	fi
	mountvolume -u RKSTICK

	# mountvolume mounts it read/write; the runner pulls it out while files
	# are copied to it
	mountvolume RKSTICK >/dev/null
	head -c 5000000 /dev/urandom > /tmp/exfat-pull
	touch /RKSTICK/new && pass "stick: it is mounted read/write" \
		|| bad "stick: it is mounted read/write"
	(
		n=0
		while cp /tmp/exfat-pull /RKSTICK/copy$((n % 6)); do n=$((n + 1)); done
		echo "  copied $n files"
	) > /tmp/exfat-copies 2>&1 &
	copies=$!
	sleep 3
	echo "exfat: pull the stick now"
	for i in $(seq 1 60); do
		kill -0 $copies 2>/dev/null || break
		sleep 1
	done
	kill -0 $copies 2>/dev/null && bad "stick: copying ends when it is pulled" \
		|| pass "stick: copying ends when it is pulled"
	tail -n 2 /tmp/exfat-copies
	if df | grep -q RKSTICK; then
		if unmount -f /RKSTICK; then
			pass "stick: unmounted at the first try after it was pulled"
		else
			bad "stick: unmounted at the first try after it was pulled"
			unmount -f /RKSTICK
		fi
	else
		pass "stick: it was unmounted by itself after it was pulled"
	fi
fi

# a folder with the read-only attribute, as Windows sets it on customised
# folders: it stays writable; a file with the attribute stays read-only
if device=$(mount_image "$work/rodir.img" /tmp/ex-rodir); then
	r=0
	d=/tmp/ex-rodir/deep
	case "$(stat -c %A $d)" in
		drwx*) ;;
		*) echo "  deep mode $(stat -c %A $d)"; r=1 ;;
	esac
	[ "$(stat -c %A "/tmp/ex-rodir/name with spaces")" = -r--r--r-- ] \
		|| { echo "  file mode $(stat -c %A "/tmp/ex-rodir/name with spaces")"; r=1; }
	{ echo new > $d/new && mv $d/new $d/renamed \
		&& [ "$(cat $d/renamed)" = new ] && rm $d/renamed; } || r=1
	[ "$(cat $d/a/b/c/d/e/file)" = deep ] || r=1
	[ $r = 0 ] && pass "rodir: a read-only folder stays writable" \
		|| bad "rodir: a read-only folder stays writable"
	unmount_image /tmp/ex-rodir "$device"
else
	bad "rodir: mount"
fi

# a FAT chain that loops back: reading the file fails, the others read fine
if device=$(mount_image "$work/loop.img" /tmp/ex-loop); then
	if timeout -s KILL 60 cat /tmp/ex-loop/fragmented > "$work/loop.out" 2>/dev/null; then
		bad "loop: reading a file whose FAT chain loops fails (read $(stat -c %s "$work/loop.out") bytes)"
	else
		pass "loop: reading a file whose FAT chain loops fails"
	fi
	(cd /tmp/ex-loop && grep -v ' \./fragmented$' SHA256SUMS \
		| sha256sum --quiet -c -) \
		&& pass "loop: the other files read correctly" \
		|| bad "loop: the other files read correctly"
	unmount_image /tmp/ex-loop "$device"
else
	bad "loop: mount loop.img"
fi

# a file that says it is much larger than the volume: deleting it must not
# free the clusters of the others
if device=$(mount_image "$work/huge.img" /tmp/ex-huge); then
	before=$(free_bytes /tmp/ex-huge)
	rm -f /tmp/ex-huge/gap-a 2>/dev/null
	head -c 3000000 /dev/urandom > /tmp/exfat-ref
	cp /tmp/exfat-ref /tmp/ex-huge/new 2>/dev/null
	sync
	after=$(free_bytes /tmp/ex-huge)
	[ "$after" -le "$before" ] && pass "huge: no clusters are freed" \
		|| bad "huge: no clusters are freed ($before, $after)"
	unmount_image /tmp/ex-huge "$device"
	device=$(mount_image "$work/huge.img" /tmp/ex-huge) || bad "huge: remount"
	(cd /tmp/ex-huge && grep -v ' \./gap-a$' SHA256SUMS \
		| sha256sum --quiet -c -) \
		&& pass "huge: the other files are intact" \
		|| bad "huge: the other files are intact"
	unmount_image /tmp/ex-huge "$device"
else
	bad "huge: mount"
fi

# without a valid up-case table the volume is read-only, but all files open
if device=$(mount_image "$work/upcase.img" /tmp/ex-upcase); then
	(cd /tmp/ex-upcase && sha256sum --quiet -c SHA256SUMS) \
		&& pass "upcase: all files can be read" \
		|| bad "upcase: all files can be read"
	unmount_image /tmp/ex-upcase "$device"
else
	bad "upcase: mount"
fi

# a damaged image: errors are fine, a crash or hang is not
if device=$(mount_image "$work/damaged.img" /tmp/ex-damaged 2>/dev/null); then
	find /tmp/ex-damaged -type f -exec cat {} + >/dev/null 2>&1
	echo test > /tmp/ex-damaged/new 2>/dev/null
	unmount_image /tmp/ex-damaged "$device"
fi
pass "damaged image survived"

rm -rf "$work" /tmp/exfat-*
[ $fail = 0 ] && echo "ALL TESTS PASSED" || echo "SOME TESTS FAILED"
exit $fail
