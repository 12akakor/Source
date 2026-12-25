#!/bin/bash
# Test images only: PDF translator test. Runs at boot from the UserBootscript
# and by hand: bash /boot/home/tests/pdf/test-pdf.sh
# Every line that starts with OK or FAIL is one check.
cd "$(dirname "$0")"
fail=0
pass() { echo "OK $*"; }
bad() { echo "FAIL $*"; fail=1; }

translate --list 2>/dev/null | grep -q "PDF document" \
	&& pass "translate --list shows the translator" \
	|| bad "translate --list shows the translator"

./pdf_translator_test && pass "pdf_translator_test" || bad "pdf_translator_test"

for f in form fonts; do
	rm -f /tmp/$f.png /tmp/$f.pdf /tmp/$f-2.png
	translate $f.pdf /tmp/$f.png PNG 2>&1 | sed 's/^/  /'
	[ -s /tmp/$f.png ] && pass "translate $f.pdf to PNG" \
		|| bad "translate $f.pdf to PNG"
	translate /tmp/$f.png /tmp/$f.pdf PDF 2>&1 | sed 's/^/  /'
	[ "$(head -c 5 /tmp/$f.pdf)" = "%PDF-" ] \
		&& pass "translate $f.png to PDF" || bad "translate $f.png to PDF"
	translate /tmp/$f.pdf /tmp/$f-2.png PNG 2>&1 | sed 's/^/  /'
	cmp /tmp/$f.png /tmp/$f-2.png && pass "$f: the same picture again" \
		|| bad "$f: the same picture again"
done

for f in laughs9 selfkid shade; do
	rm -f /tmp/$f.png
	start=$(date +%s)
	translate $f.pdf /tmp/$f.png PNG > /dev/null 2>&1
	took=$(( $(date +%s) - start ))
	[ ! -s /tmp/$f.png ] && [ $took -lt 90 ] \
		&& pass "$f.pdf refused in $took seconds" \
		|| bad "$f.pdf refused in $took seconds"
done
head -c 300 form.pdf > /tmp/cut.pdf
rm -f /tmp/cut.png
translate /tmp/cut.pdf /tmp/cut.png PNG > /dev/null 2>&1
[ ! -s /tmp/cut.png ] && pass "a file without pages is refused" \
	|| bad "a file without pages is refused"
ps | grep -v grep | grep -q -- "--pdf-" && bad "no helper left" \
	|| pass "no helper left"

# the "Save as PDF" printer, through the print_server
./save_as_pdf_test print.pdf && pass "save_as_pdf_test" \
	|| bad "save_as_pdf_test"
ls -d "/boot/home/config/settings/printers/Save as PDF" > /dev/null \
	&& pass "the image has the printer" || bad "the image has the printer"
# for the workflow, which reads the text with another PDF program
base64 -w 100 print.pdf | awk '{ printf "B64 %05d %s\n", NR, $0 }' \
	> /dev/dprintf

# what a double click does: a file with only its name, no type
rm -f /boot/home/Desktop/double-click.pdf
cat fonts.pdf > /boot/home/Desktop/double-click.pdf
open /boot/home/Desktop/double-click.pdf
sleep 8
ps | grep -v grep | grep -q ShowImage && pass "open shows a PDF in ShowImage" \
	|| bad "open shows a PDF in ShowImage"

if [ $fail = 0 ]; then
	echo "ALL TESTS PASSED"
else
	echo "SOME TESTS FAILED"
fi

# to look at: the settings, next to the page in ShowImage
/boot/system/add-ons/Translators/PDFTranslator &
