#!/bin/sh
# Run every fix test once and keep the output in RESULTS.txt.
cd /boot/home/tests || exit 1
: > RESULTS.txt
for test in bfs_node_size_test touchpad_speed_test tracker_update_lock_test \
	malloc_mutex_test ; do
	echo "=== $test ===" >> RESULTS.txt
	./$test > r5os-one-test.txt 2>&1
	status=$?
	cat r5os-one-test.txt >> RESULTS.txt
	echo "exit=$status" >> RESULTS.txt
done
echo "=== bfsBtreeTest -c ===" >> RESULTS.txt
./bfsBtreeTest -c > r5os-one-test.txt 2>&1
status=$?
cat r5os-one-test.txt >> RESULTS.txt
echo "exit=$status" >> RESULTS.txt
rm -f r5os-one-test.txt
cat RESULTS.txt
