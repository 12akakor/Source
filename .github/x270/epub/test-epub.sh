#!/bin/bash
# Test images only: EPUB translator test. Runs at boot from the UserBootscript
# and by hand: bash /boot/home/tests/epub/test-epub.sh
# Every line that starts with OK or FAIL is one check.
cd "$(dirname "$0")"
fail=0
pass() { echo "OK $*"; }
bad() { echo "FAIL $*"; fail=1; }
check() { local what="$1"; shift; "$@" && pass "$what" || bad "$what"; }
attr() { catattr -d "$1" "$2" 2>/dev/null; }
addons=/boot/system/add-ons/Translators
uname -a | sed 's/^/  /'

check "epub_core_test" ./epub_core_test
rm -f /tmp/book.epub; ./epub_core_test /tmp/book.epub
check "epub_translator_test" ./epub_translator_test $addons/EPUBTranslator \
	$addons/STXTTranslator /tmp/book.epub
check "translate --list shows EPUB" \
	eval 'translate --list 2>/dev/null | grep -q "EPUB books"'

# a real book, with only its name: Alice's Adventures in Wonderland, from
# Project Gutenberg; alice.txt was checked against another XML parser
book="/boot/home/Desktop/alice.epub"
rm -f $book /tmp/alice.txt /tmp/alice.stxt
cat alice.epub > $book
translate $book /tmp/alice.txt TEXT 2>&1 | sed 's/^/  /'
check "a real book as plain text" cmp /tmp/alice.txt alice.txt
translate $book /tmp/alice.stxt STXT 2>&1 | sed 's/^/  /'
check "a real book as styled text" grep -qa STYL /tmp/alice.stxt
check "its title: $(attr META:title $book)" \
	[ "$(attr META:title $book)" = "Alice's Adventures in Wonderland" ]
check "its author: $(attr META:author $book)" \
	[ "$(attr META:author $book)" = "Lewis Carroll" ]
check "the book itself does not change" cmp $book alice.epub

cat alice.epub > /tmp/noext; mimeset -F /tmp/noext
check "a book without extension is recognized" \
	[ "$(attr BEOS:TYPE /tmp/noext)" = "application/epub+zip" ]
head -c 5000 alice.epub > /tmp/cut.epub; rm -f /tmp/cut.txt
translate /tmp/cut.epub /tmp/cut.txt TEXT > /dev/null 2>&1
check "a cut off book is refused" [ ! -s /tmp/cut.txt ]
printf 'just text, with enough of it to be recognized\n' > /tmp/plain.txt
rm -f /tmp/plain.out
translate /tmp/plain.txt /tmp/plain.out TEXT > /dev/null 2>&1
check "text files still work" cmp /tmp/plain.txt /tmp/plain.out

# StyledEdit must not replace a file of another format with its text
rm -rf /tmp/se-test; mkdir /tmp/se-test
if ./StyledEditSymlinkSaveTest /tmp/se-test > /tmp/se.log 2>&1; then
	pass "StyledEdit save test"
else
	bad "StyledEdit save test"
fi
sed 's/^/  /' /tmp/se.log
printf '{\\rtf1\\ansi This is {\\b rich} text.\\par}' > /boot/home/Desktop/rich.rtf
# RTF: escaped characters and line breaks, read and there and back
rtf_text='One \{a\} 1\{2 b\\c\line Two\par Three'
printf '%s' "{\rtf1\ansi $rtf_text}" > /tmp/r-bare.rtf
printf '%s' "{\rtf1\ansi {\b Bold} $rtf_text}" > /tmp/r-bold.rtf
printf 'One {a} 1{2 b\\c\nTwo\nThree' > /tmp/r-bare.want
printf 'Bold One {a} 1{2 b\\c\nTwo\nThree' > /tmp/r-bold.want
for n in bare bold; do
	rm -f /tmp/r-$n.txt /tmp/r-$n.stxt /tmp/r-$n-2.rtf /tmp/r-$n-2.txt
	translate /tmp/r-$n.rtf /tmp/r-$n.txt TEXT > /dev/null 2>&1
	cmp /tmp/r-$n.txt /tmp/r-$n.want && pass "RTF $n: reads the right text" \
		|| { bad "RTF $n: reads the right text"; sed 's/^/  got: /' /tmp/r-$n.txt; echo; }
	translate /tmp/r-$n.rtf /tmp/r-$n.stxt STXT > /dev/null 2>&1
	translate /tmp/r-$n.stxt /tmp/r-$n-2.rtf RTF > /dev/null 2>&1
	translate /tmp/r-$n-2.rtf /tmp/r-$n-2.txt TEXT > /dev/null 2>&1
	cmp /tmp/r-$n-2.txt /tmp/r-$n.want && pass "RTF $n: the text survives STXT and RTF" \
		|| { bad "RTF $n: the text survives STXT and RTF"; sed 's/^/  got: /' /tmp/r-$n-2.txt; echo; }
done
# text before and after the first style, and non-breaking characters
printf '%s' '{\rtf1\ansi Hello {\b World} tail a\~b c\_d}' > /tmp/s.rtf
printf 'Hello World tail a\302\240b c\342\200\221d' > /tmp/s.want
rm -f /tmp/s.txt /tmp/s.stxt /tmp/s-2.rtf /tmp/s-2.txt
translate /tmp/s.rtf /tmp/s.txt TEXT > /dev/null 2>&1
check "RTF: non-breaking space and hyphen" cmp /tmp/s.txt /tmp/s.want
translate /tmp/s.rtf /tmp/s.stxt STXT > /dev/null 2>&1
translate /tmp/s.stxt /tmp/s-2.rtf RTF > /dev/null 2>&1
translate /tmp/s-2.rtf /tmp/s-2.txt TEXT > /dev/null 2>&1
check "RTF: text before the first style survives" cmp /tmp/s-2.txt /tmp/s.want
check "RTF: only the group is bold" \
	grep -Eq '\\b\\fs[0-9]+ World\\pard\\plain\\f[0-9]+\\cf[0-9]+\\fs[0-9]+  tail' /tmp/s-2.rtf
sed 's/^/  got: /' /tmp/s-2.rtf; echo
cp /tmp/s.rtf /boot/home/Desktop/around.rtf
cp /tmp/r-bold.rtf /boot/home/Desktop/escaped.rtf

printf '{\\rtf1\\ansi This text has no style.\\par}' > /boot/home/Desktop/plain.rtf

# what a double click does
open $book
sleep 8
open /boot/home/Desktop/plain.rtf
sleep 3
check "open shows a book in StyledEdit" \
	eval 'ps | grep -v grep | grep -q "StyledEdit.*"'

if [ $fail = 0 ]; then echo "ALL TESTS PASSED"; else echo "SOME TESTS FAILED"; fi

# to look at: the settings, next to the book
$addons/EPUBTranslator &
