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

# writing: a file as StyledEdit saves it, made by epub_translator_test
text="/boot/home/Desktop/story.txt"
rm -f /tmp/new.epub /tmp/new.txt /tmp/latin.epub /tmp/latin.out
copyattr -d /tmp/book.epub.txt $text
translate $text /tmp/new.epub EPUB 2>&1 | sed 's/^/  /'
check "a StyledEdit file as book, title: $(attr META:title /tmp/new.epub)" \
	[ "$(attr META:title /tmp/new.epub)" = "One" ]
check "its author: $(attr META:author /tmp/new.epub)" \
	[ "$(attr META:author /tmp/new.epub)" = "A & B" ]
check "its type" \
	[ "$(attr BEOS:TYPE /tmp/new.epub)" = "application/epub+zip" ]
translate /tmp/new.epub /tmp/new.txt TEXT 2>&1 | sed 's/^/  /'
printf 'Intro\n\n\nOne\n\ncaf\303\251 bold\n\n\nTwo\n\nend\n' > /tmp/new.expected
check "the text of the new book" cmp /tmp/new.txt /tmp/new.expected
printf 'Un caf\351 tr\350s fort, d\351j\340 pr\352t pour la soir\351e.\n' \
	> /tmp/latin.txt
translate /tmp/latin.txt /tmp/latin.epub EPUB 2>&1 | sed 's/^/  /'
translate /tmp/latin.epub /tmp/latin.out TEXT 2>&1 | sed 's/^/  /'
printf 'Un caf\303\251 tr\303\250s fort, d\303\251j\303\240 pr\303\252t pour la soir\303\251e.\n' \
	> /tmp/latin.expected
check "a Latin 1 text file as book" cmp /tmp/latin.out /tmp/latin.expected
rm -f /tmp/binary.epub
translate $addons/EPUBTranslator /tmp/binary.epub EPUB > /dev/null 2>&1
check "no book of a binary file" [ ! -s /tmp/binary.epub ]
# the runner checks this book with EPUBCheck
base64 -w 100 /tmp/new.epub | sed 's/^/EPUB64 /'

# what a double click does
open $book
sleep 8
check "open shows a book in StyledEdit" \
	eval 'ps | grep -v grep | grep -q "StyledEdit.*"'

# with #2058: the runner presses a key and Alt+S in that window now
echo "READY FOR KEYS"
sleep 60
check "a key and Save leave the book as it is" cmp $book alice.epub

if [ $fail = 0 ]; then echo "ALL TESTS PASSED"; else echo "SOME TESTS FAILED"; fi

# to look at: the settings, next to the book
$addons/EPUBTranslator &
