#!/bin/bash
# Test images only: fetch the RAW samples (CC0, raw.pixls.us), see samples.txt
set -euo pipefail
cd "$(dirname "$0")"
while read -r sum name url; do
	echo "$sum  $name" | sha256sum -c - 2> /dev/null && continue
	curl -sSfL --retry 5 --retry-delay 10 -o "$name" "$url"
	echo "$sum  $name" | sha256sum -c -
done < samples.txt
