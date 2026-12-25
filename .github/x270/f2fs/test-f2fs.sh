#!/bin/bash
# Test images only: F2FS read, write and stress test. Runs at boot from the
# UserBootscript and by hand: bash /boot/home/tests/f2fs/test-f2fs.sh
# Every line that starts with OK or FAIL is one check.
cd "$(dirname "$0")"
here=$PWD
work=$here/work
fail=0
stressSeconds=${F2FS_STRESS_SECONDS:-90}

pass() { echo "OK $*"; }
bad() { echo "FAIL $*"; fail=1; }

mount_image() {	# image mountpoint -> prints the device
	local device
	device=$(diskimage register "$1" | sed -n 's/.*device "\(.*\)" with.*/\1/p')
	mkdir -p "$2"
	if [ -z "$device" ] || ! mount -t f2fs "$device" "$2"; then
		echo "$1: could not mount ($device)" >&2
		[ -n "$device" ] && diskimage unregister "$device" >/dev/null
		return 1
	fi
	echo "$device"
}

# Tracker can still be looking at a new volume
unmount_retry() {	# mountpoint
	local i
	for i in 1 2 3 4 5 6 7 8 9; do
		unmount "$1" 2>/dev/null && return
		sleep 1
	done
	unmount "$1"
}

unmount_image() {	# mountpoint device
	unmount_retry "$1" && rmdir "$1"
	diskimage unregister "$2" >/dev/null
}

free_bytes() {
	stat -f -c '%a %S' "$1" | awk '{ print $1 * $2 }'
}

checkpoint_version() {	# image; there are two checkpoints, the newest counts
	{ od -An -tu8 -j 2097152 -N 8 "$1"; od -An -tu8 -j 4194304 -N 8 "$1"; } \
		| sort -n | tail -n 1 | tr -d ' '
}

same() {	# reference file, file on F2FS
	cmp -s "$1" "$2"
}

# --- the write checks, on any mounted F2FS directory -------------------

write_checks() {	# directory tag
	local t=$1/rw-$2 r=0 s
	rm -rf "$t"
	mkdir -p "$t" || { bad "$2: mkdir"; return; }

	# sizes around sector and cluster borders
	for s in 0 1 511 512 513 4095 4096 4097 32767 32768 32769 131071 \
			131072 131073 1000000 5000000; do
		head -c $s /dev/urandom > /tmp/f2fs-ref
		cp /tmp/f2fs-ref "$t/size-$s" && same /tmp/f2fs-ref "$t/size-$s" \
			|| { echo "  size $s differs"; r=1; }
	done
	[ $r = 0 ] && pass "$2: write sizes" || bad "$2: write sizes"

	# append, overwrite in the middle, shrink and grow
	r=0
	head -c 100000 /dev/urandom > /tmp/f2fs-ref
	cp /tmp/f2fs-ref "$t/edit"
	head -c 70000 /dev/urandom > /tmp/f2fs-chunk
	cat /tmp/f2fs-chunk >> /tmp/f2fs-ref
	cat /tmp/f2fs-chunk >> "$t/edit"
	same /tmp/f2fs-ref "$t/edit" || { echo "  append differs"; r=1; }
	dd if=/tmp/f2fs-chunk of=/tmp/f2fs-ref bs=1000 seek=7 count=20 \
		conv=notrunc 2>/dev/null
	dd if=/tmp/f2fs-chunk of="$t/edit" bs=1000 seek=7 count=20 \
		conv=notrunc 2>/dev/null
	same /tmp/f2fs-ref "$t/edit" || { echo "  overwrite differs"; r=1; }
	truncate -s 12345 /tmp/f2fs-ref "$t/edit"
	same /tmp/f2fs-ref "$t/edit" || { echo "  shrink differs"; r=1; }
	truncate -s 300000 /tmp/f2fs-ref "$t/edit"
	same /tmp/f2fs-ref "$t/edit" || { echo "  grow differs"; r=1; }
	[ $r = 0 ] && pass "$2: append, overwrite, truncate" \
		|| bad "$2: append, overwrite, truncate"

	# names
	r=0
	local long
	long=$(printf 'n%.0s' $(seq 1 255))
	echo long > "$t/$long" && [ "$(cat "$t/$long")" = long ] || r=1
	echo unicode > "$t/Überlange naam ñ 日本語 файл.txt" \
		&& [ "$(cat "$t/Überlange naam ñ 日本語 файл.txt")" = unicode ] || r=1
	echo upper > "$t/CASE" && echo lower > "$t/case" \
		&& [ "$(cat "$t/CASE")" = upper ] && [ "$(cat "$t/case")" = lower ] || r=1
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
	rm -f /tmp/f2fs-frag-a /tmp/f2fs-frag-b
	for s in $(seq 1 160); do
		head -c $cluster /dev/urandom > /tmp/f2fs-chunk
		cat /tmp/f2fs-chunk >> /tmp/f2fs-frag-a
		cat /tmp/f2fs-chunk >> "$t/frag-a"
		head -c $cluster /dev/urandom > /tmp/f2fs-chunk
		cat /tmp/f2fs-chunk >> /tmp/f2fs-frag-b
		cat /tmp/f2fs-chunk >> "$t/frag-b"
	done
	same /tmp/f2fs-frag-a "$t/frag-a" && same /tmp/f2fs-frag-b "$t/frag-b" \
		|| r=1
	[ $r = 0 ] && pass "$2: interleaved, fragmented files" \
		|| bad "$2: interleaved, fragmented files"

	# times 
	touch -d "2020-01-02 03:04:06" "$t/edit"
	[ "$(stat -c %Y "$t/edit")" = "$(date -d "2020-01-02 03:04:06" +%s)" ] \
		&& pass "$2: modification time" || bad "$2: modification time"

	# a write past the end zeroes the gap, also over clusters that a
	# deleted file left behind
	head -c 3000000 /dev/urandom > "$t/old" && rm "$t/old"
	printf x | dd of="$t/sparse" bs=1 seek=2999999 conv=notrunc 2>/dev/null
	{ head -c 2999999 /dev/zero; printf x; } > /tmp/f2fs-ref
	same /tmp/f2fs-ref "$t/sparse" && pass "$2: write past the end zeroes the gap" \
		|| bad "$2: write past the end zeroes the gap"

	# a file created read-only can be written through the descriptor that
	# created it (the shell with umask 0222, cp of a 0444 file)
	r=0
	(umask 0222 && echo created > "$t/ro-new") || r=1
	[ "$(cat "$t/ro-new")" = created ] || { echo "  ro-new: '$(cat "$t/ro-new")'"; r=1; }
	[ "$(stat -c %A "$t/ro-new")" = -r--r--r-- ] \
		|| { echo "  ro-new mode $(stat -c %A "$t/ro-new")"; r=1; }
	head -c 100000 /dev/urandom > /tmp/f2fs-ro && chmod 444 /tmp/f2fs-ro
	cp /tmp/f2fs-ro "$t/ro-copy" && same /tmp/f2fs-ro "$t/ro-copy" \
		|| { echo "  ro-copy differs"; r=1; }
	rm -f /tmp/f2fs-ro
	[ $r = 0 ] && pass "$2: write a file created read-only" \
		|| bad "$2: write a file created read-only"

	# times or mode changed while the data is only in the file cache:
	# "cp -a" of a tree, and touch or chmod on a file that is still open.
	# Checked separately after the remount (the data must not read as zeros).
	rm -rf /tmp/f2fs-tree
	mkdir -p /tmp/f2fs-tree/sub/deeper
	for i in $(seq 1 40); do
		head -c $((i * 997)) /dev/urandom > /tmp/f2fs-tree/f$i
	done
	for i in $(seq 1 10); do
		head -c $((i * 3001)) /dev/urandom > /tmp/f2fs-tree/sub/deeper/g$i
	done
	touch -d "2021-05-06 07:08:10" /tmp/f2fs-tree/f1
	cp -a /tmp/f2fs-tree "$t/cp-a" || r=1
	mkdir "$t/open"
	exec 3> "$t/open/touched"; echo "touched while open" >&3
	touch "$t/open/touched"; exec 3>&-
	exec 3> "$t/open/chmodded"; echo "chmodded while open" >&3
	chmod 600 "$t/open/chmodded"; exec 3>&-
	exec 3> "$t/open/closed-first"; echo "touched after close" >&3
	exec 3>&-; touch "$t/open/closed-first"
	(cd "$t" && find cp-a open -type f -print0 | xargs -0 sha256sum) \
		> "/tmp/f2fs-meta-$2"
	[ $(wc -l < "/tmp/f2fs-meta-$2") = 53 ] \
		&& pass "$2: cp -a, touch and chmod on open files" \
		|| bad "$2: cp -a, touch and chmod on open files"

	# links and modes
	r=0
	ln -s "d1b/d2/d3/file" "$t/symlink" && [ "$(cat "$t/symlink")" = deep ] || r=1
	ln "$t/edit" "$t/hardlink" && [ "$(stat -c %h "$t/edit")" = 2 ] || r=1
	echo more >> "$t/hardlink" && same "$t/edit" "$t/hardlink" || r=1
	chmod 4751 "$t/target" && [ "$(stat -c %a "$t/target")" = 4751 ] || r=1
	mkdir "$t/p1" "$t/p2" && mkdir "$t/p1/sub" && mv "$t/p1/sub" "$t/p2/sub" \
		&& [ "$(ls -id "$t/p2/sub/.." | cut -d ' ' -f 1 | tr -d ' ')" \
			= "$(ls -id "$t/p2" | cut -d ' ' -f 1 | tr -d ' ')" ] || r=1
	mv "$t/p2" "$t/p2/sub/" 2>/dev/null && r=1
	mv -T "$t/p1" "$t/p2/sub" && [ ! -e "$t/p1" ] || r=1
	[ $r = 0 ] && pass "$2: links, modes, moved directories" \
		|| bad "$2: links, modes, moved directories"

	# a file that is deleted while it is open
	r=0
	head -c 200000 /tmp/f2fs-frag-a > "$t/deleted"
	exec 4< "$t/deleted"; rm "$t/deleted"; sync
	[ "$(sha256sum <&4)" = "$(head -c 200000 /tmp/f2fs-frag-a | sha256sum)" ] \
		|| r=1
	exec 4<&-
	[ $r = 0 ] && pass "$2: open file can be read after rm" \
		|| bad "$2: open file can be read after rm"

	# holes
	r=0
	rm -f /tmp/f2fs-ref
	for s in 3 900 5000 70000; do
		dd if=/tmp/f2fs-frag-b of=/tmp/f2fs-ref bs=1000 seek=$s count=7 \
			conv=notrunc 2>/dev/null
		dd if=/tmp/f2fs-frag-b of="$t/holes" bs=1000 seek=$s count=7 \
			conv=notrunc 2>/dev/null
	done
	same /tmp/f2fs-ref "$t/holes" || { echo "  holes differ"; r=1; }
	[ $(($(stat -c %b "$t/holes") * 512)) -lt 1000000 ] \
		|| { echo "  holes use $(stat -c %b "$t/holes") sectors"; r=1; }
	[ $r = 0 ] && pass "$2: sparse file" || bad "$2: sparse file"

	# attributes
	r=0
	addattr -t string META:name "een naam" "$t/edit" || r=1
	addattr -t int32 META:year 2026 "$t/edit" || r=1
	addattr -t string BEOS:TYPE text/plain "$t/edit" || r=1
	addattr -t string META:name "een andere, langere naam" "$t/edit" || r=1
	addattr -t string weg weg "$t/edit" && rmattr weg "$t/edit" || r=1
	addattr -t string META:big "$(printf 'b%.0s' $(seq 1 2000))" "$t/edit" || r=1
	addattr -t string META:toobig "$(printf 'b%.0s' $(seq 1 5000))" "$t/edit" \
		2>/dev/null && r=1
	copyattr -d "$t/edit" "$t/attrcopy" || r=1
	attribute_check "$t" || r=1
	[ $r = 0 ] && pass "$2: attributes" || bad "$2: attributes"

	# what stays: checked again after the next mount
	(cd "$t" && find . -type f -print0 | xargs -0 sha256sum) \
		> "/tmp/f2fs-manifest-$2"
}

attribute_check() {	# directory
	local f r=0
	for f in "$1/edit" "$1/attrcopy"; do
		[ "$(catattr -d META:name "$f")" = "een andere, langere naam" ] \
			&& [ "$(catattr -d META:year "$f")" = 2026 ] \
			&& [ "$(catattr -d BEOS:TYPE "$f")" = text/plain ] \
			&& [ "$(catattr -d META:big "$f" | tr -d '\0' | wc -c | tr -d ' ')" -ge 2000 ] \
			&& ! catattr -d weg "$f" >/dev/null 2>&1 \
			|| { echo "  attributes of $f:"; listattr -l "$f"; r=1; }
	done
	return $r
}

persist_check() {	# directory tag
	attribute_check "$1/rw-$2" && pass "$2: attributes intact after remount" \
		|| bad "$2: attributes intact after remount"
	(cd "$1/rw-$2" && sha256sum --quiet -c "/tmp/f2fs-manifest-$2") \
		&& pass "$2: files intact after remount" \
		|| bad "$2: files intact after remount"
	(cd "$1/rw-$2" && sha256sum --quiet -c "/tmp/f2fs-meta-$2") \
		&& pass "$2: cp -a and open-file touch/chmod intact after remount" \
		|| bad "$2: cp -a and open-file touch/chmod intact after remount"
}

# --- stress: three writers at once, then a remount ----------------------

stress_worker() {	# directory id end-time
	local dir=$1/w$2 n=0 op f g size
	declare -A sums refs
	mkdir -p "$dir" /tmp/f2fs-stress-refs
	while [ $SECONDS -lt $3 ]; do
		n=$((n + 1))
		op=$((RANDOM % 8))
		local names=("${!sums[@]}")
		local count=${#names[@]}
		[ $count = 0 ] && op=0
		# keep some room: a full volume is tested on its own
		[ $count != 0 ] && { [ $(free_bytes "$1") -lt 4000000 ] \
			|| [ $(free_bytes /tmp) -lt 30000000 ]; } && op=5
		f=${names[$((RANDOM % (count > 0 ? count : 1)))]}
		case $op in
			0|1|2)	# new file
				f=$dir/f$n
				size=$(( (RANDOM * 32768 + RANDOM) % 300000 ))
				head -c $size /dev/urandom > /tmp/f2fs-s$2
				if ! cp /tmp/f2fs-s$2 "$f" || ! same /tmp/f2fs-s$2 "$f"; then
					echo "FAIL stress w$2: write $f"; return 1
				fi
				sums[$f]=$(sha256sum < /tmp/f2fs-s$2 | cut -d ' ' -f 1)
				# a reference copy on BFS, to show what went wrong if the
				# file reads back wrong after the remount
				refs[$f]=/tmp/f2fs-stress-refs/$2-$n
				cp /tmp/f2fs-s$2 "${refs[$f]}";;
			3)	# append
				cp "$f" /tmp/f2fs-s$2
				head -c $((RANDOM * 3)) /dev/urandom > /tmp/f2fs-c$2
				cat /tmp/f2fs-c$2 >> /tmp/f2fs-s$2
				cat /tmp/f2fs-c$2 >> "$f"
				same /tmp/f2fs-s$2 "$f" \
					|| { echo "FAIL stress w$2: append $f"; return 1; }
				sums[$f]=$(sha256sum < /tmp/f2fs-s$2 | cut -d ' ' -f 1)
				cp /tmp/f2fs-s$2 "${refs[$f]}";;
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
	done > "/tmp/f2fs-stress-$2"
	for f in "${!refs[@]}"; do
		echo "${refs[$f]} $f"
	done > "/tmp/f2fs-refs-$2"
	echo "stress w$2: $n operations, ${#sums[@]} files kept"
}

stress() {	# directory tag
	local end=$((SECONDS + stressSeconds)) r=0 i
	rm -rf "$1/stress" /tmp/f2fs-stress-refs
	mkdir -p "$1/stress/shared"
	for i in 1 2 3; do
		stress_worker "$1/stress" $i $end > "/tmp/f2fs-log-$i" 2>&1 &
	done
	wait
	for i in 1 2 3; do
		cat "/tmp/f2fs-log-$i"
		grep -q '^FAIL' "/tmp/f2fs-log-$i" && r=1
		[ -f "/tmp/f2fs-stress-$i" ] || r=1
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
		sha256sum --quiet -c "/tmp/f2fs-stress-$i" 2>/dev/null \
			| sed -n 's/: FAILED$//p' > /tmp/f2fs-failed
		[ -s /tmp/f2fs-failed ] && r=1
		while read -r path; do
			ref=$(grep -F " $path" "/tmp/f2fs-refs-$i" | head -n 1 \
				| cut -d ' ' -f 1)
			explain "$ref" "$path"
		done < /tmp/f2fs-failed
	done
	[ $r = 0 ] && pass "$1: stress files intact after remount" \
		|| bad "$1: stress files intact after remount"
	rm -rf /tmp/f2fs-stress-refs
}

# --- the runs ---------------------------------------------------------------

rm -rf "$work"; mkdir -p "$work"
echo "f2fs: boot volume has $(( $(free_bytes "$here") / 1048576 )) MB free"
for i in linux small extra damaged unclean quota; do
	gzip -dc $i.img.gz > "$work/$i.img" || bad "unpack $i.img"
done

# linux.img: what the Linux kernel wrote, then our writes next to it
if device=$(mount_image "$work/linux.img" /tmp/f2-linux); then
	d=/tmp/f2-linux
	(cd $d && sha256sum --quiet -c SHA256SUMS) \
		&& pass "linux: files written by Linux" \
		|| bad "linux: files written by Linux"
	[ "$(ls $d/wide | wc -l)" = 300 ] \
		&& pass "linux: directory with 300 entries" \
		|| bad "linux: directory with 300 entries"
	[ "$(readlink $d/symlink)" = deep/a/b/c/d/e/file ] \
		&& [ "$(cat $d/symlink)" = deep ] \
		&& [ "$(stat -c %h $d/hardlink)" = 2 ] \
		&& [ "$(stat -c %a $d/size-4096)" = 640 ] && [ -p $d/fifo ] \
		&& pass "linux: links, modes and a fifo" \
		|| bad "linux: links, modes and a fifo"
	[ "$(listattr $d/attributes | grep -c 'META:test\|linux.user.plain\|linux.user.big')" = 3 ] \
		&& pass "linux: attributes" \
		|| { listattr $d/attributes; bad "linux: attributes"; }
	df $d | grep -q F2LINUX && pass "linux: volume name" \
		|| bad "linux: volume name"
	write_checks $d linux
	stress $d linux
	unmount_image $d "$device"
	device=$(mount_image "$work/linux.img" $d) || bad "linux: remount"
	persist_check $d linux
	stress_persist linux
	(cd $d && sha256sum --quiet -c SHA256SUMS) \
		&& pass "linux: Linux files intact after our writes" \
		|| bad "linux: Linux files intact after our writes"
	unmount_image $d "$device"
else
	bad "linux: mount"
fi

# small.img: fill it up with data and with small files, then free it again
if device=$(mount_image "$work/small.img" /tmp/f2-small); then
	d=/tmp/f2-small
	before=$(free_bytes $d)
	for round in 1 2 3; do
		dd if=/dev/zero of=$d/fill bs=65536 2>/tmp/f2fs-dd
		grep -qi "no space\|space left\|device full" /tmp/f2fs-dd \
			&& pass "small $round: full volume gives 'no space left'" \
			|| { cat /tmp/f2fs-dd; df /tmp; bad "small $round: full volume gives 'no space left'"; }
		# the last free segment (2 MiB) is kept for checkpoints
		[ "$(free_bytes $d)" -lt 4500000 ] \
			&& pass "small $round: no free space reported" \
			|| bad "small $round: no free space reported ($(free_bytes $d))"
		rm $d/fill || bad "small $round: rm on a full volume"
		mkdir $d/files; n=0
		while echo "file $n" > "$d/files/a file with a long name $n" 2>/dev/null; do
			n=$((n + 1))
		done
		echo "  $n small files fit"
		rm -r $d/files || bad "small $round: rm -r on a full volume"
		# files are freed when the page writer is done with them
		for i in 1 2 3 4 5 6 7 8 9 10; do
			sync
			[ "$(free_bytes $d)" -ge $((before - 65536)) ] && break
			sleep 1
		done
		[ "$(free_bytes $d)" -ge $((before - 65536)) ] \
			&& pass "small $round: space returned after delete" \
			|| bad "small $round: space returned after delete ($before, $(free_bytes $d))"
	done
	echo after > $d/after && [ "$(cat $d/after)" = after ] \
		&& pass "small: write after a full volume" \
		|| bad "small: write after a full volume"
	unmount_image $d "$device"
else
	bad "small: mount"
fi

# extra.img: made with all mkfs features the driver can write
if device=$(mount_image "$work/extra.img" /tmp/f2-extra); then
	write_checks /tmp/f2-extra extra
	unmount_image /tmp/f2-extra "$device"
	device=$(mount_image "$work/extra.img" /tmp/f2-extra) || bad "extra: remount"
	persist_check /tmp/f2-extra extra

	# a directory that another volume is mounted on is in use; the refused
	# rmdir and rename must not stop the writing to the volume
	d=/tmp/f2-extra; r=0
	mkdir $d/empty
	device2=$(mount_image "$work/small.img" $d/covered) || r=1
	rmdir $d/covered 2>/dev/null && { echo "  rmdir worked"; r=1; }
	echo one > $d/after-rmdir || r=1
	mv -T $d/empty $d/covered 2>/dev/null && { echo "  mv worked"; r=1; }
	echo two > $d/after-mv && [ -d $d/empty ] || r=1
	unmount_image $d/covered "$device2"
	[ ! -e $d/covered ] || r=1
	[ $r = 0 ] && pass "extra: directory with a volume on it is busy" \
		|| bad "extra: directory with a volume on it is busy"

	# fcntl(F_SETFL): dd turns O_APPEND on for a file that is already open
	echo one > $d/append
	echo two | dd oflag=append conv=notrunc 2>/dev/null 1<> $d/append
	[ "$(cat $d/append)" = "$(printf 'one\ntwo')" ] \
		&& pass "extra: append mode of an open file" \
		|| bad "extra: append mode of an open file"

	# fsync() of new, empty and of renamed files writes a checkpoint at once
	r=0
	for i in 1 2 3 4 5; do
		sync; before=$(checkpoint_version "$work/extra.img")
		: > $d/fsync-$i; sync $d/fsync-$i
		middle=$(checkpoint_version "$work/extra.img")
		mv $d/fsync-$i $d/fsynced-$i; sync $d/fsynced-$i
		after=$(checkpoint_version "$work/extra.img")
		[ "$before" -lt "$middle" ] && [ "$middle" -lt "$after" ] \
			|| { echo "  checkpoints $before $middle $after"; r=1; }
	done
	[ $r = 0 ] && pass "extra: fsync of new and renamed files" \
		|| bad "extra: fsync of new and renamed files"
	unmount_image /tmp/f2-extra "$device"
else
	bad "extra: mount"
fi

# prealloc.img: filled by Linux with fallocate(), "fa" is 20 MB of it
rm "$work/linux.img" "$work/small.img" "$work/extra.img"	# make room
gzip -dc prealloc.img.gz > "$work/prealloc.img" || bad "unpack prealloc.img"
if device=$(mount_image "$work/prealloc.img" /tmp/f2-prealloc); then
	d=/tmp/f2-prealloc; r=0
	rm $d/fb; sync
	dd if=/dev/zero of=$d/fill bs=65536 2>/dev/null
	rm $d/fill; dd if=/dev/zero of=$d/fill bs=65536 count=16 2>/dev/null
	head -c 20971520 /dev/urandom > /tmp/f2fs-ref
	dd if=/tmp/f2fs-ref of=$d/fa bs=65536 conv=notrunc 2>/dev/null || r=1
	sync
	unmount_image $d "$device"
	device=$(mount_image "$work/prealloc.img" $d) || r=1
	same /tmp/f2fs-ref $d/fa || { echo "  fa differs"; r=1; }
	rm $d/fa $d/fill && echo x > $d/after || r=1
	[ $r = 0 ] && pass "prealloc: write to preallocated blocks" \
		|| bad "prealloc: write to preallocated blocks"
	unmount_image $d "$device"
else
	bad "prealloc: mount"
fi

# flags.img: casefolded directories and compressed files, read-only for us;
# locked.img: immutable and append-only files. Both were written by Linux.
flags_checks() {
	local d=/tmp/f2-flags r=0 i n=0
	[ "$(ls $d/cs | wc -l)" = 701 ] || r=1
	[ "$(cat $d/cs/Photo.jpg)" = photo ] && [ "$(cat $d/small/MiXed)" = x ] \
		|| r=1
	for i in $(seq 1 700); do
		[ "$(cat $d/cs/File-Number-$i.TXT)" = $i ] && n=$((n + 1))
	done
	[ $n = 700 ] || { echo "  $n of 700 files"; r=1; }
	[ $r = 0 ] && pass "flags: directories that ignore case" \
		|| bad "flags: directories that ignore case"

	r=0
	[ "$(head -c 400000 < <(yes abc) | sha256sum)" = "$(sha256sum < $d/plain)" ] \
		|| r=1
	for i in 1 2 3; do
		cat $d/comp/text$i > /tmp/f2fs-ref 2>/dev/null && r=1
		[ -s /tmp/f2fs-ref ] && r=1
	done
	[ $r = 0 ] && pass "flags: compressed files are refused" \
		|| bad "flags: compressed files are refused"

	mkdir $d/new 2>/dev/null && bad "flags: is read-only" \
		|| pass "flags: is read-only"
}

locked_checks() {
	local d=/tmp/f2-locked i r

	r=0
	for i in "rm -f $d/immutable" "mv $d/immutable $d/x" \
			"ln $d/immutable $d/x" "rm -f $d/appendonly" \
			"mv $d/appendonly $d/x" "rm -f $d/idir/file" \
			"mv $d/idir/file $d/x" "mv $d/free $d/idir/" \
			"mv -f $d/free $d/immutable" "mkdir $d/idir/new"; do
		$i 2>/dev/null && { echo "  worked: $i"; r=1; }
	done
	[ "$(cat $d/immutable)" = fixed ] && [ "$(cat $d/appendonly)" = log ] \
		&& [ "$(cat $d/idir/file)" = in ] && [ ! -e $d/x ] \
		&& mv $d/free $d/moved && rm $d/moved || r=1
	[ $r = 0 ] && pass "locked: immutable and append-only files" \
		|| bad "locked: immutable and append-only files"
}

rm -f "$work/prealloc.img"
gzip -dc flags.img.gz > "$work/flags.img" || bad "unpack flags.img"
if device=$(mount_image "$work/flags.img" /tmp/f2-flags); then
	flags_checks
	unmount_image /tmp/f2-flags "$device"
else
	bad "flags: mount"
fi
rm -f "$work/flags.img"

gzip -dc locked.img.gz > "$work/locked.img" || bad "unpack locked.img"
if device=$(mount_image "$work/locked.img" /tmp/f2-locked); then
	locked_checks

	r=0; f=/tmp/f2-locked/labelled
	for i in linux.security.selinux linux.trusted.note; do
		rmattr "$i" $f 2>/dev/null
		listattr $f | grep -q "$i" || { echo "  $i is gone"; r=1; }
	done
	rmattr linux.user.note $f
	listattr $f | grep -q linux.user.note && { echo "  user.note is there"; r=1; }
	[ $r = 0 ] && pass "locked: attributes that only Linux may change" \
		|| bad "locked: attributes that only Linux may change"

	r=0
	echo attributes > /tmp/f2-locked/many
	for i in $(seq 1 60); do
		addattr -t string "META:attribute-$i" "value $i" /tmp/f2-locked/many \
			|| r=1
	done
	"$here/f2fs_test_helper" attributes /tmp/f2-locked/many || r=1
	[ $r = 0 ] && pass "locked: remove attributes while listing them" \
		|| bad "locked: remove attributes while listing them"

	d=/tmp/f2-locked
	for i in a b; do head -c 16777216 /dev/urandom > $d/mapped-$i; done
	unmount_image $d "$device"
	device=$(mount_image "$work/locked.img" $d) || bad "locked: remount"
	"$here/f2fs_test_helper" mapped $d
	r=$?
	unmount_image $d "$device"
	device=$(mount_image "$work/locked.img" $d) || bad "locked: remount"
	[ $r = 0 ] && cmp $d/mapped-a $d/mapped-out \
		&& pass "locked: mapped files as buffers" \
		|| bad "locked: mapped files as buffers"
	unmount_image $d "$device"
else
	bad "locked: mount"
fi
rm -f "$work/locked.img"

# Odd sizes while other threads fsync() the same files. This needs a remount, as
# the file cache has the right contents.
truncate_checks() {	# directory tag command-to-remount...
	local d=$1 tag=$2 r=0 i
	shift 2
	"$here/f2fs_test_helper" truncate time $d || r=1
	for i in 1 2 3 4 5 6; do
		"$here/f2fs_test_helper" truncate make $d || r=1
		"$@" || { bad "$tag: remount"; return; }
		"$here/f2fs_test_helper" truncate check $d || r=1
	done
	rm -f $d/truncate-*
	[ $r = 0 ] && pass "$tag: ftruncate() during fsync()" \
		|| bad "$tag: ftruncate() during fsync()"
}

echo "  bfs itself, to compare:"
mkdir -p "$work/truncate" && "$here/f2fs_test_helper" truncate time "$work/truncate"
rm -rf "$work/truncate"
gzip -dc small.img.gz > "$work/truncate.img"
mkdir -p /tmp/f2-truncate
remount_truncate() {
	unmount_retry /tmp/f2-truncate \
		&& mount -t f2fs "$work/truncate.img" /tmp/f2-truncate
}
if mount -t f2fs "$work/truncate.img" /tmp/f2-truncate; then
	truncate_checks /tmp/f2-truncate image remount_truncate
	unmount_retry /tmp/f2-truncate
else
	bad "truncate: mount"
fi
rmdir /tmp/f2-truncate
rm -f "$work/truncate.img"

# An image file that is mounted without a block device, on a file system that has
# no io() hook. Every block of the file is in another place.
fragment_checks() {	# image tag
	local d=/tmp/f2-fragment r=0
	mkdir -p $d
	mount -t f2fs "$1" $d || { bad "$2: mount"; return; }
	"$here/f2fs_test_helper" fragment make $d || r=1
	unmount_retry $d; mount -t f2fs "$1" $d || r=1
	"$here/f2fs_test_helper" fragment check1 $d || r=1
	[ $r = 0 ] && pass "$2: write a file in many pieces" \
		|| bad "$2: write a file in many pieces"
	r=0
	"$here/f2fs_test_helper" fragment full $d || r=1
	unmount_retry $d; mount -t f2fs "$1" $d || r=1
	"$here/f2fs_test_helper" fragment check2 $d || r=1
	rm $d/filler && echo x > $d/small-0 || r=1
	[ $r = 0 ] && pass "$2: overwrite a file on a full volume" \
		|| bad "$2: overwrite a file on a full volume"
	if [ "$2" = ramfs ]; then
		# needs the fix of pr/vfs-pages-fallback, or the kernel panics
		unmount_retry $d || bad "$2: unmount"
		rmdir $d
		return
	fi
	r=0
	"$here/f2fs_test_helper" fragment split $d || r=1
	unmount_retry $d; mount -t f2fs "$1" $d || r=1
	"$here/f2fs_test_helper" fragment check1 $d || r=1
	echo x > $d/small-0 || r=1
	[ $r = 0 ] && pass "$2: requests that fit in part on a full volume" \
		|| bad "$2: requests that fit in part on a full volume"
	unmount_retry $d || bad "$2: unmount"
	rmdir $d
}

mkdir -p /tmp/f2-ram
if mount -t ramfs /tmp/f2-ram; then
	gzip -dc small.img.gz > /tmp/f2-ram/image
	fragment_checks /tmp/f2-ram/image "ramfs"
	unmount_retry /tmp/f2-ram
else
	bad "ramfs: mount"
fi
rmdir /tmp/f2-ram
gzip -dc small.img.gz > "$work/small-volume.img"
fragment_checks "$work/small-volume.img" "bfs"
rm -f "$work/small-volume.img"

# each of these images is damaged in one place. Errors are fine; the commands
# must come to an end, and the expected result must be there.
for i in own_node other_node volume_name missing_inode parent_is_file \
		parent_is_child root_is_file synced_circle missing_orphan \
		block_count; do
	d=/tmp/f2-bad; r=0
	gzip -dc bad-$i.img.gz > "$work/bad.img" || r=1
	device=$(mount_image "$work/bad.img" $d 2>/dev/null)
	case $i in
		root_is_file|block_count)
			[ -z "$device" ] || { echo "  mounted"; r=1; };;
		*)
			[ -n "$device" ] || { echo "  not mounted"; r=1; };;
	esac
	if [ -n "$device" ]; then
		df $d > /dev/null
		ls -lR $d > /dev/null 2>&1
		case $i in
			own_node|other_node)
				cat $d/dir/big > /dev/null 2>&1 \
					&& { echo "  big could be read"; r=1; };;
			synced_circle|missing_orphan)
				cat $d/dir/big > /dev/null || { echo "  big"; r=1; }
				mkdir $d/new 2>/dev/null && { echo "  not read-only"; r=1; };;
		esac
		(
			head -c 3700000 /dev/zero > $d/dir/big
			mv $d/dir/other $d/dir/sub/other
			mv -f $d/dir/file $d/dir/victim
			mv $d/dir/sub $d/sub2
			rm -f $d/dir/big
			rm -rf $d/dir
			sync
		) > /dev/null 2>&1
		unmount_image $d "$device" || { echo "  not unmounted"; r=1; }
	fi
	rm -f "$work/bad.img"; rmdir $d 2>/dev/null
	[ $r = 0 ] && pass "damaged: $i" || bad "damaged: $i"
done

# volumes that may only be read
for i in unclean quota; do
	if device=$(mount_image "$work/$i.img" /tmp/f2-$i); then
		mkdir /tmp/f2-$i/new 2>/dev/null && bad "$i: is read-only" \
			|| pass "$i: is read-only"
		unmount_image /tmp/f2-$i "$device"
	else
		bad "$i: mount"
	fi
done

# the CI disks (only in the QEMU run): the runner checks them afterwards with
# fsck.f2fs, with Linux and with the MANIFEST written here
if mountvolume RKF2CI 2>/dev/null && [ -d /RKF2CI ]; then
	remount_ci() { mountvolume -u RKF2CI || { sleep 5; mountvolume -u RKF2CI; }; mountvolume RKF2CI && [ -d /RKF2CI ]; }
	truncate_checks /RKF2CI ci remount_ci
	write_checks /RKF2CI ci
	for round in 1 2; do
		stress /RKF2CI "ci round $round"
		mountvolume -u RKF2CI && mountvolume RKF2CI && [ -d /RKF2CI ] \
			|| bad "ci: remount"
		persist_check /RKF2CI ci
		stress_persist "ci round $round"
	done

	# more deleted files that are still open than there is room for on the
	# list: rm has to fail then, without stopping the writing
	mkdir /RKF2CI/orphans; rm -f /tmp/f2fs-orphans-*
	for i in $(seq 1 36); do
		(
			cd /RKF2CI/orphans || exit
			names=()
			for j in $(seq 1 240); do
				exec {fd}> $i-$j && names+=($i-$j)
			done
			rm -f "${names[@]}" 2> /tmp/f2fs-orphans-err-$i
			echo ${#names[@]} > /tmp/f2fs-orphans-done-$i
			while [ ! -e /tmp/f2fs-orphans-stop ]; do sleep 1; done
		) &
	done
	for i in $(seq 1 300); do
		[ "$(ls /tmp | grep -c f2fs-orphans-done)" = 36 ] && break
		sleep 1
	done
	opened=$(cat /tmp/f2fs-orphans-done-* | awk '{ n += $1 } END { print n }')
	left=$(ls /RKF2CI/orphans | wc -l)
	echo "  $opened files opened, $left could not be deleted"
	r=0
	[ "$opened" = 8640 ] && [ "$left" -gt 0 ] && [ "$left" -lt 1000 ] || r=1
	echo x > /RKF2CI/after-orphans || r=1
	touch /tmp/f2fs-orphans-stop; wait
	rm -rf /RKF2CI/orphans && [ ! -e /RKF2CI/orphans ] && echo y > /RKF2CI/after-orphans || r=1
	[ $r = 0 ] && pass "ci: too many deleted files that are open" \
		|| bad "ci: too many deleted files that are open"

	# more than there is memory
	start=$(date +%s)
	dd if=/dev/urandom of=/RKF2CI/large bs=1M count=16 2>/dev/null
	for round in 1 2 3 4 5 6; do cat /RKF2CI/large /RKF2CI/large; done \
		> /RKF2CI/huge && cat /RKF2CI/huge /RKF2CI/huge /RKF2CI/huge \
		/RKF2CI/huge /RKF2CI/huge /RKF2CI/huge > /RKF2CI/huger
	sync
	echo "  wrote 1.4 GB in $(($(date +%s) - start)) seconds"
	sum=$(head -c 16777216 /RKF2CI/large | sha256sum)
	[ "$(stat -c %s /RKF2CI/huger)" = 1207959552 ] \
		&& [ "$(tail -c 16777216 /RKF2CI/huger | sha256sum)" = "$sum" ] \
		&& [ "$(for i in $(seq 1 72); do cat /RKF2CI/large; done | sha256sum)" \
			= "$(sha256sum < /RKF2CI/huger)" ] \
		&& pass "ci: file larger than the memory" \
		|| bad "ci: file larger than the memory"
	rm /RKF2CI/huge /RKF2CI/huger
	# the runner lets Linux grow this file again
	head -c 4096 /dev/zero | tr '\0' Q > /RKF2CI/shrunk
	# again without the file in the cache
	mountvolume -u RKF2CI && mountvolume RKF2CI
	truncate -s 100 /RKF2CI/shrunk
	(cd /RKF2CI && find . -type f ! -name MANIFEST -print0 \
		| xargs -0 sha256sum > MANIFEST)
	sync
	mountvolume -u RKF2CI && echo "f2fs: ci disk unmounted"

	# the runner plugs in a USB stick when it reads this, makes a screenshot
	# when the prompt is open, and then presses Enter: "Mount read-only"
	echo "f2fs: plug the stick in now"
	prompt=0
	for i in $(seq 1 60); do
		# [w]: ps shows the arguments of this grep as well
		ps -a 2>/dev/null | grep -q "[w]>Mount warning" && { prompt=1; break; }
		[ -d /RKF2STICK ] && break
		sleep 1
	done
	sleep 3
	[ $prompt = 1 ] && [ ! -d /RKF2STICK ] \
		&& pass "ci: the user is asked how to mount a stick" \
		|| bad "ci: the user is asked how to mount a stick"
	echo "f2fs: the prompt was looked for"
	for i in $(seq 1 60); do [ -d /RKF2STICK ] && break; sleep 1; done
	[ -d /RKF2STICK ] && ! touch /RKF2STICK/new 2>/dev/null \
		&& pass "ci: the default answer mounts it read-only" \
		|| bad "ci: the default answer mounts it read-only"
	mountvolume -u RKF2STICK
fi

# a damaged image: errors are fine, a crash or hang is not
if device=$(mount_image "$work/damaged.img" /tmp/f2-damaged 2>/dev/null); then
	find /tmp/f2-damaged -type f -exec cat {} + >/dev/null 2>&1
	echo test > /tmp/f2-damaged/new 2>/dev/null
	rm -rf /tmp/f2-damaged/* 2>/dev/null
	unmount_image /tmp/f2-damaged "$device"
fi
pass "damaged image survived"

rm -rf "$work"

# This disk is being written when the runner switches the machine off. What was
# synced before must be there afterwards.
if [ $fail = 0 ] && mountvolume RKF2CRASH 2>/dev/null && [ -d /RKF2CRASH ]; then
	for s in $(seq 1 200); do
		head -c $((s * 777)) /dev/urandom > /RKF2CRASH/kept-$s
	done
	(cd /RKF2CRASH && sha256sum kept-* > MANIFEST)
	exec 5> /RKF2CRASH/orphan; head -c 3000000 /dev/zero >&5
	rm /RKF2CRASH/orphan
	sync
	(while true; do
		cp -r /boot/system/documentation /RKF2CRASH/churn 2>/dev/null
		rm -rf /RKF2CRASH/churn2; mv /RKF2CRASH/churn /RKF2CRASH/churn2
	done) &
	sleep 20
	echo "f2fs: ready for the power loss"
fi
rm -rf /tmp/f2fs-*
[ $fail = 0 ] && echo "ALL TESTS PASSED" || echo "SOME TESTS FAILED"
[ -d /RKF2CRASH ] && sleep 60
exit $fail
