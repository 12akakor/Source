#!/bin/bash
# Test images only: RAW translator test. Runs at boot from the UserBootscript
# and by hand: bash /boot/home/tests/raw/test-raw.sh
# Every line that starts with OK or FAIL is one check.
cd "$(dirname "$0")"
fail=0
pass() { echo "OK $*"; }
bad() { echo "FAIL $*"; fail=1; }
samples="canon.cr3 nikon.nef sony.arw iphone.dng leica-mono.dng canon-r6.cr3 sony-a7m4.arw"

# refused: no image, and the exit status translate has for an error (-1),
# not that of a crash
refused() {
	rm -f /tmp/cut.png
	translate "$1" /tmp/cut.png PNG > /dev/null 2>&1
	rc=$?
	[ ! -s /tmp/cut.png ] && [ $rc = 255 ] && pass "$2" \
		|| bad "$2 (exit status $rc)"
}

[ -x buffer_io_test ] && { ./buffer_io_test && pass "buffer_io_test" \
	|| bad "buffer_io_test"; }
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
	refused /tmp/cut-$f "the first 3 MB of $f are refused"
	rm -f /tmp/cut-$f /tmp/cut.png
done

# one wrong byte in the header: Identify reads behind the end of the file
cp sony-a7m4.arw /tmp/cut-byte
printf '\200' | dd of=/tmp/cut-byte bs=1 seek=206 conv=notrunc 2> /dev/null
translate /tmp/cut-byte /tmp/cut.png PNG > /dev/null 2>&1
rc=$?	# LibRaw 0.22.3 opens it, 0.20.2 refuses it
[ $rc = 0 ] || [ $rc = 255 ] && pass "sony-a7m4.arw with a wrong byte: no crash" \
	|| bad "sony-a7m4.arw with a wrong byte: exit status $rc"
rm -f /tmp/cut-byte /tmp/cut.png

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
