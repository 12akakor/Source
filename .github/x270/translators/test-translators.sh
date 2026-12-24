#!/bin/bash
# Test images only: GIF, WebP, JPEG 2000 and AVIF translator test. Runs at boot from
# the UserBootscript and by hand: bash /boot/home/tests/translators/test-translators.sh
# Every line that starts with OK or FAIL is one check.
cd "$(dirname "$0")"
work=/tmp/translators-test
rm -rf "$work"
mkdir -p "$work"
fail=0
pass() { echo "OK $*"; }
bad() { echo "FAIL $*"; fail=1; }

# the tests in src/tests/add-ons/translators; -s KILL because a crash waits
# for the debugger
for t in gif_save_test webp_translator_test jpeg2000_translator_test avif_translator_test; do
	timeout -s KILL 120 ./$t > "$work/$t.out" 2>&1
	rc=$?
	sed 's/^/  /' "$work/$t.out" | head -30
	[ $rc = 0 ] && pass "$t" || bad "$t (exit $rc)"
done

# files made by other programs, and each format written and read again
for f in photo.jp2 grey.jp2 photo.webp tiny.webp photo.avif grey.avif photo.png; do
	timeout -s KILL 60 translate $f "$work/$f.png" PNG > "$work/log" 2>&1
	[ $? = 0 -a -s "$work/$f.png" ] && pass "read $f" \
		|| { sed 's/^/  /' "$work/log" | head -5; bad "read $f"; }
done
for t in "GIF gif" "WebP webp" "JP2 jp2" "AVIF avif"; do
	set -- $t
	timeout -s KILL 60 translate photo.png "$work/w.$2" "$1" > "$work/log" 2>&1 \
		&& timeout -s KILL 60 translate "$work/w.$2" "$work/w.$2.png" PNG \
			>> "$work/log" 2>&1 && [ -s "$work/w.$2.png" ] \
		&& pass "write $2 and read it back" \
		|| { sed 's/^/  /' "$work/log" | head -5; bad "write $2 and read it back"; }
done

# Tracker makes thumbnails in a thread with a small stack
mkdir -p /boot/home/tests/translators/pictures
cp photo.jp2 grey.jp2 photo.webp tiny.webp photo.avif grey.avif "$work/w.gif" \
	/boot/home/tests/translators/pictures/
mimeset -F /boot/home/tests/translators/pictures/*
tracker=$(ps | grep "/boot/system/Tracker" | grep -v grep | awk '{print $2}' | head -1)
open /boot/home/tests/translators/pictures
for i in $(seq 1 30); do
	n=$(for f in /boot/home/tests/translators/pictures/*; do
		listattr "$f" 2>/dev/null | grep -q "Media:Thumbnail" && echo x
	done | wc -l)
	[ $n -ge 7 ] && break
	sleep 2
done
[ $n -ge 7 ] && pass "Tracker makes 7 thumbnails" \
	|| { for f in pictures/*; do echo "  $f $(catattr -d BEOS:TYPE $f) $(listattr $f | grep -c Media:Thumbnail)"; done
		bad "Tracker makes 7 thumbnails (got $n)"; }
now=$(ps | grep "/boot/system/Tracker" | grep -v grep | awk '{print $2}' | head -1)
[ -n "$now" -a "$now" = "$tracker" ] && pass "Tracker still runs" \
	|| bad "Tracker still runs (team \"$tracker\", now \"$now\")"

[ $fail = 0 ] && echo "ALL TESTS PASSED" || echo "SOME TESTS FAILED"
exit $fail
