#!/bin/bash
# Test images only: RAW translator test. Runs at boot from the UserBootscript
# and by hand: bash /boot/home/tests/raw/test-raw.sh
# Every line that starts with OK or FAIL is one check.
cd "$(dirname "$0")"
fail=0
pass() { echo "OK $*"; }
bad() { echo "FAIL $*"; fail=1; }
samples="canon.cr3 nikon.nef sony.arw iphone.dng leica-mono.dng canon-r6.cr3 sony-a7m4.arw"

./stream_buffer_test && pass "stream_buffer_test" || bad "stream_buffer_test"

translate --list 2>/dev/null | grep -qi "raw" \
	&& pass "translate --list shows the translator" \
	|| bad "translate --list shows the translator"

# made in memory: color and monochrome DNG; then the camera files
./raw_translator_test $samples && pass "raw_translator_test" \
	|| bad "raw_translator_test"

for f in $samples; do
	rm -f /tmp/$f.png
	translate $f /tmp/$f.png PNG 2>&1 | sed 's/^/  /'
	[ -s /tmp/$f.png ] && pass "translate $f to PNG" \
		|| bad "translate $f to PNG"
	rm -f /tmp/$f.png
	head -c 3000000 $f > /tmp/cut-$f
	rm -f /tmp/cut.png
	translate /tmp/cut-$f /tmp/cut.png PNG > /dev/null 2>&1
	[ ! -s /tmp/cut.png ] && pass "the first 3 MB of $f are refused" \
		|| bad "the first 3 MB of $f are refused"
	rm -f /tmp/cut-$f /tmp/cut.png
done

# types by content (no extension)
type_is() {
	mimeset -F "$1"
	t="$(catattr -d BEOS:TYPE "$1" 2>/dev/null | tr -d '\0')"
	[ "$t" = "$2" ] && pass "type of $1 is $2" || bad "type of $1 is $2, not $t"
}
cp canon.cr3 /tmp/raw-cr3; type_is /tmp/raw-cr3 image/x-canon-cr3
cp nikon.nef /tmp/raw-nef; type_is /tmp/raw-nef image/tiff
printf 'II\032\0\0\0HEAPCCDR\0\0\0\0' > /tmp/raw-crw; type_is /tmp/raw-crw image/x-canon-crw
printf 'FUJIFILMCCD-RAW 0201' > /tmp/raw-raf; type_is /tmp/raw-raf image/x-fuji-raf
printf '\0MRM\0\001\0\0\0PRD' > /tmp/raw-mrw; type_is /tmp/raw-mrw image/x-minolta-mrw
printf 'IIRO\010\0\0\0\0\0\0\0' > /tmp/raw-orf; type_is /tmp/raw-orf image/x-olympus-orf
printf 'IIU\0\030\0\0\0\0\0\0\0' > /tmp/raw-rw2; type_is /tmp/raw-rw2 image/x-panasonic-rw2
rm -f /tmp/raw-* /tmp/cut*

if [ $fail = 0 ]; then
	echo "ALL TESTS PASSED"
else
	echo "SOME TESTS FAILED"
fi

# what a double click does
mimeset -F canon-r6.cr3
open canon-r6.cr3
