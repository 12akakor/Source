#!/bin/bash
# Test images only: builds the exFAT writer's host test tool (the same
# exfat_update.cpp the add-on uses, with exfat_host.cpp from R5OS) and runs
# it on empty images of several cluster sizes, each checked by fsck.exfat.
set -euo pipefail
src=$(cd "$(dirname "$0")/../../.." && pwd)/src/add-ons/kernel/file_systems/exfat
g++ -std=c++17 -Wall -Wextra -Werror -DEXFAT_HOST_TEST -I"$src" \
	-o /tmp/exfat_host "$src/exfat_update.cpp" "$src/exfat_host.cpp"
# (1 MiB clusters: its directory growth check needs more than 8000
# files per cluster to grow, so it cannot run there)
for cluster in 4K 32K 128K; do
	echo "== cluster size $cluster"
	rm -f /tmp/exfat-host.img
	truncate -s 96M /tmp/exfat-host.img
	mkfs.exfat -q -c $cluster /tmp/exfat-host.img
	/tmp/exfat_host /tmp/exfat-host.img
	fsck.exfat -n /tmp/exfat-host.img
done
