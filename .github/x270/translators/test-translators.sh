#!/bin/bash
# Test images only: SVG and AVIF translator test. Runs at boot from the UserBootscript
# and by hand: bash /boot/home/tests/translators/test-translators.sh
# Every line that starts with OK or FAIL is one check.
cd "$(dirname "$0")"
work=/tmp/translators-test
rm -rf "$work"
mkdir -p "$work" pictures
fail=0
pass() { echo "OK $*"; }
bad() { echo "FAIL $*"; fail=1; }

# -s KILL because a crash waits for the debugger
for t in svg_core_test svg_translator_test avif_translator_test glyph_shapes_test \
		HEICTranslatorTest; do
	timeout -s KILL 180 ./$t /boot/system/add-ons/Translators/SVGTranslator \
		> "$work/$t.out" 2>&1
	rc=$?
	sed 's/^/  /' "$work/$t.out" | head -30
	[ $rc = 0 ] && pass "$t" || bad "$t (exit $rc)"
done

translate --list 2>/dev/null | grep -q "SVG images" && pass "translate knows SVG" \
	|| bad "translate knows SVG"
for f in lion.svg icons.svg text.svg; do
	timeout -s KILL 60 translate $f "$work/$f.png" PNG > "$work/log" 2>&1
	[ "$(stat -c %s "$work/$f.png" 2>/dev/null || echo 0)" -gt 5000 ] \
		&& pass "read $f" \
		|| { sed 's/^/  /' "$work/log" | head -5; bad "read $f"; }
done

# 5,000 groups in each other, and a small file that expands to millions of
# shapes, and a blur on a very wide canvas: all have to be refused, not crash
{ echo '<svg xmlns="http://www.w3.org/2000/svg" width="99" height="99">'
	for i in $(seq 5000); do echo '<g>'; done
	echo '<rect width="99" height="99"/>'
	for i in $(seq 5000); do echo '</g>'; done
	echo '</svg>'; } > deep.svg
# 6,000 different characters are drawn, 80,000 are refused, both in a short time
for f in chars.svg manychars.svg farlines.svg; do
	start=$(date +%s)
	timeout -s KILL 240 translate $f "$work/$f.png" PNG > "$work/log" 2>&1
	rc=$?
	took=$(($(date +%s) - start))
	echo "  $f: exit $rc after $took s"
	want=0; [ $f = manychars.svg ] && want=255
	[ $rc = $want -a $took -le 60 ] && pass "$f" || bad "$f"
done

for f in deep.svg bomb.svg blur.svg; do
	timeout -s KILL 60 translate $f "$work/$f.png" PNG > "$work/log" 2>&1
	rc=$?
	# translate ends with -1 (255) for a file that it cannot translate, a crash
	# or a time-out with 128 plus the signal
	[ $rc = 255 -a ! -s "$work/$f.png" ] && pass "refuse $f" \
		|| bad "refuse $f (exit $rc)"
done

# a photo as AVIF, with the default settings
time timeout -s KILL 120 translate photo.png pictures/photo.avif AVIF
size=$(stat -c %s pictures/photo.avif 2>/dev/null || echo 0)
[ $size -gt 100000 ] && pass "save photo.avif ($size bytes)" \
	|| bad "save photo.avif ($size bytes)"

# the same photo as HEIC, and back
timeout -s KILL 120 translate photo.png "$work/photo.heic" image/heic
timeout -s KILL 120 translate "$work/photo.heic" "$work/photo-heic.png" PNG
size=$(stat -c %s "$work/photo-heic.png" 2>/dev/null || echo 0)
[ $size -gt 100000 ] && pass "save and read photo.heic ($size bytes)" \
	|| bad "save and read photo.heic ($size bytes)"

# Tracker makes thumbnails in a thread with a small stack
cp photo.png lion.svg icons.svg text.svg deep.svg bomb.svg blur.svg pictures/
mimeset -F pictures/*
tracker=$(ps | grep "/boot/system/Tracker" | grep -v grep | awk '{print $2}' | head -1)
open /boot/home/tests/translators/pictures
for i in $(seq 1 30); do
	n=$(for f in pictures/*; do
		listattr "$f" 2>/dev/null | grep -q "Media:Thumbnail" && echo x
	done | wc -l)
	[ $n -ge 5 ] && break
	sleep 2
done
sleep 5
[ $n -eq 5 ] && pass "Tracker makes 5 thumbnails" \
	|| { for f in pictures/*; do echo "  $f $(catattr -d BEOS:TYPE $f) $(listattr $f | grep -c Media:Thumbnail)"; done
		bad "Tracker makes 5 thumbnails (got $n)"; }
now=$(ps | grep "/boot/system/Tracker" | grep -v grep | awk '{print $2}' | head -1)
[ -n "$now" -a "$now" = "$tracker" ] && pass "Tracker still runs" \
	|| bad "Tracker still runs (team \"$tracker\", now \"$now\")"

[ $fail = 0 ] && echo "ALL TESTS PASSED" || echo "SOME TESTS FAILED"
exit $fail
