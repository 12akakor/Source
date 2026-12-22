#!/bin/bash
# Test images only: EPUB and SVG translator test. Runs at boot from the
# UserBootscript and by hand: bash /boot/home/tests/epub-svg/test-epub-svg.sh
# Every line that starts with OK or FAIL is one check.
cd "$(dirname "$0")"
fail=0
pass() { echo "OK $*"; }
bad() { echo "FAIL $*"; fail=1; }
check() { local what="$1"; shift; "$@" && pass "$what" || bad "$what"; }
run() { "$@" > /tmp/es.out 2>&1 || { sed 's/^/  /' /tmp/es.out | head -20; false; }; }
magic() { [ "$(head -c 4 "$1" 2>/dev/null | tr -d '\0')" = "$2" ]; }

# EPUB
check "epub_core_test" run ./epub_core_test
check "write a book" ./epub_core_test /tmp/es-book.epub
translate --list > /tmp/es-list 2>/dev/null
check "translate --list shows EPUB" grep -q "EPUB books" /tmp/es-list
rm -f /tmp/es-book.txt /tmp/es-book.stxt
translate /tmp/es-book.epub /tmp/es-book.txt TEXT 2>&1 | sed 's/^/  /'
printf 'Title\n\ncaf\303\251 bold\n\n\nEnd\n' > /tmp/es-want.txt
check "EPUB to plain text" cmp /tmp/es-book.txt /tmp/es-want.txt
translate /tmp/es-book.epub /tmp/es-book.stxt STXT 2>&1 | sed 's/^/  /'
check "EPUB to styled text" magic /tmp/es-book.stxt STXT
check "styled text has styles" grep -qa STYL /tmp/es-book.stxt
attr() { catattr -d "$1" "$2" 2>/dev/null; }
for pair in "META:title=The Café" "META:author=A. One, B. Two" \
		"META:keyw=Coffee" "EPUB:language=en" \
		"EPUB:identifier=9780000000002" "EPUB:publisher="; do
	want="$(printf '%b' "${pair#*=}")"
	name="${pair%%=*}"
	got="$(attr "$name" /tmp/es-book.epub)"
	check "attribute $name ($got)" [ "$got" = "$want" ]
done
./epub_core_test /tmp/es-own.epub
addattr META:title "My title" /tmp/es-own.epub
translate /tmp/es-own.epub /tmp/es-own.txt TEXT > /dev/null 2>&1
check "an edited title is kept" [ "$(attr META:title /tmp/es-own.epub)" = "My title" ]
check "a missing author is added" \
	[ "$(attr META:author /tmp/es-own.epub)" = "A. One, B. Two" ]
check "the book itself does not change" cmp /tmp/es-own.epub /tmp/es-book.epub
cp /tmp/es-book.epub /tmp/es-noext
mimeset -F /tmp/es-noext
type="$(catattr -d BEOS:TYPE /tmp/es-noext 2>/dev/null)"
check "an EPUB without extension is recognized ($type)" \
	[ "$type" = "application/epub+zip" ]
head -c 400 /tmp/es-book.epub > /tmp/es-cut.epub
rm -f /tmp/es-cut.txt
translate /tmp/es-cut.epub /tmp/es-cut.txt TEXT > /dev/null 2>&1
check "a cut off EPUB is refused" [ ! -s /tmp/es-cut.txt ]
cp "$(ls /boot/system/packages/*.hpkg | head -1)" /tmp/es-other.epub
cp /tmp/es-other.epub /tmp/es-other.bin
rm -f /tmp/es-epub.out /tmp/es-bin.out
translate /tmp/es-other.epub /tmp/es-epub.out TEXT 2>&1 | sed 's/^/  as .epub: /'
translate /tmp/es-other.bin /tmp/es-bin.out TEXT 2>&1 | sed 's/^/  as .bin: /'
ls -l /tmp/es-other.epub /tmp/es-epub.out /tmp/es-bin.out 2>&1 | sed 's/^/  /'
touch /tmp/es-epub.out /tmp/es-bin.out
check "the name .epub makes no difference for another file" \
	cmp /tmp/es-epub.out /tmp/es-bin.out

# SVG, which gcc 2 cannot build
if [ -e svg_core_test ]; then
	check "svg_core_test" run ./svg_core_test
	check "svg_translator_test" run ./svg_translator_test \
		/boot/system/add-ons/Translators/SVGTranslator
	check "translate --list shows SVG" grep -q "SVG images" /tmp/es-list
	rm -f /tmp/es-lion.png /tmp/es-bomb.png
	translate lion.svg /tmp/es-lion.png PNG 2>&1 | sed 's/^/  /'
	check "SVG to PNG" [ "$(head -c 4 /tmp/es-lion.png | tail -c 3)" = PNG ]
	check "the PNG has the size of a picture" \
		[ "$(stat -c %s /tmp/es-lion.png 2>/dev/null || echo 0)" -gt 5000 ]
	time translate bomb.svg /tmp/es-bomb.png PNG > /dev/null 2>&1
	check "an SVG that expands without end is refused" [ ! -s /tmp/es-bomb.png ]
fi

if [ $fail = 0 ]; then
	echo "ALL TESTS PASSED"
else
	echo "SOME TESTS FAILED"
fi
