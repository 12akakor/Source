#!/bin/bash
# Test images only: Markdown translator test. Runs at boot from the
# UserBootscript and by hand: bash /boot/home/tests/markdown/test-markdown.sh
# Every line that starts with OK or FAIL is one check.
cd "$(dirname "$0")"
fail=0
pass() { echo "OK $*"; }
bad() { echo "FAIL $*"; fail=1; }
addon=/boot/system/add-ons/Translators/MarkdownTranslator

# the tests in src/tests/add-ons/translators/markdown
./markdown_core_test > /tmp/md-core.out 2>&1 && pass "markdown_core_test" \
	|| { sed 's/^/  /' /tmp/md-core.out | head -20; bad "markdown_core_test"; }
./markdown_translator_test "$addon" documents > /tmp/md-tt.out 2>&1 \
	&& pass "markdown_translator_test" \
	|| { sed 's/^/  /' /tmp/md-tt.out | head -30; bad "markdown_translator_test"; }

# the installed add-on, through the system roster and the translate tool
translate --list 2>/dev/null | grep -q "Markdown documents" \
	&& pass "translate --list shows the translator" \
	|| bad "translate --list shows the translator"
# HTML only from Markdown: translate passes the type of the file name (.md)
# as a hint; a .txt file is not made into HTML
printf '# not Markdown\n' > /tmp/md-notes.txt
rm -f /tmp/md-notes.html
translate /tmp/md-notes.txt /tmp/md-notes.html HTML >/dev/null 2>&1
[ ! -s /tmp/md-notes.html ] \
	&& pass "translate of a text/plain file to HTML is refused" \
	|| bad "translate of a text/plain file to HTML is refused"
printf '<script>alert(1)</script>\n\n[x](javascript:alert(2))\n' \
	> /tmp/md-unsafe.md
rm -f /tmp/md-unsafe.html
translate /tmp/md-unsafe.md /tmp/md-unsafe.html HTML 2>/dev/null
grep -q '&lt;script&gt;' /tmp/md-unsafe.html \
	&& ! grep -qE '<script|javascript:alert' /tmp/md-unsafe.html \
	&& pass "no script or javascript: link in the HTML" \
	|| { sed 's/^/  /' /tmp/md-unsafe.html; bad "no script or javascript: link in the HTML"; }

# translate takes the hint from the file name, so the data is checked, too
cp /boot/system/lib/libbe.so /tmp/md-binary.md
rm -f /tmp/md-binary.html
translate /tmp/md-binary.md /tmp/md-binary.html HTML >/dev/null 2>&1
[ ! -s /tmp/md-binary.html ] && pass "a binary file named .md is refused" \
	|| bad "a binary file named .md is refused"
head -c 17000000 /dev/zero | tr '\0' 'x' > /tmp/md-large.md
rm -f /tmp/md-large.html
translate /tmp/md-large.md /tmp/md-large.html HTML >/dev/null 2>&1
[ ! -s /tmp/md-large.html ] && pass "a file over 16 MiB is refused" \
	|| bad "a file over 16 MiB is refused"

# table <columns> <rows>: a wide header and one letter per row
table() {
	awk -v c="$1" -v r="$2" 'BEGIN {
		for (i = 0; i < c; i++) printf "|a"; print "|"
		for (i = 0; i < c; i++) printf "|-"; print "|"
		for (i = 0; i < r; i++) print "b" }'
}
table 10000 100000 > /tmp/md-wide.md
rm -f /tmp/md-wide.html
translate /tmp/md-wide.md /tmp/md-wide.html HTML >/dev/null 2>&1
size=$(stat -c %s /tmp/md-wide.html 2>/dev/null || echo 0)
[ "$size" -gt 0 ] && [ "$size" -lt 1000000 ] \
	&& pass "10,000 columns and 100,000 rows give $size bytes of HTML" \
	|| bad "10,000 columns and 100,000 rows give $size bytes of HTML"
table 32 1500000 > /tmp/md-sparse.md
for t in HTML TEXT; do
	rm -f /tmp/md-sparse.out
	LC_ALL=C translate /tmp/md-sparse.md /tmp/md-sparse.out $t > /tmp/md-sparse.msg 2>&1
	sed 's/^/  /' /tmp/md-sparse.msg
	grep -qi 'too large' /tmp/md-sparse.msg && pass "$t: the message says too large" \
		|| bad "$t: the message says too large"
	[ ! -s /tmp/md-sparse.out ] && pass "over 128 MiB of $t is refused" \
		|| bad "over 128 MiB of $t is refused"
done
rm -f /tmp/md-wide.* /tmp/md-sparse.*

# the type the registrar gives a .md file: text/plain, so only the name
# tells it is Markdown
cp documents/features.md /tmp/md-typed.md
mimeset -F /tmp/md-typed.md
echo "  info: mimeset gives a .md file the type $(catattr -d BEOS:TYPE /tmp/md-typed.md 2>/dev/null)"

for d in features structure unicode; do
	rm -f /tmp/md-$d.html /tmp/md-$d.txt
	translate documents/$d.md /tmp/md-$d.html HTML 2>/dev/null
	cmp -s /tmp/md-$d.html documents/$d.html \
		&& pass "translate $d.md to HTML gives the expected file" \
		|| bad "translate $d.md to HTML gives the expected file"
	translate documents/$d.md /tmp/md-$d.txt TEXT 2>/dev/null
	cmp -s /tmp/md-$d.txt documents/$d.txt \
		&& pass "translate $d.md to TEXT gives the expected file" \
		|| bad "translate $d.md to TEXT gives the expected file"
done

# StyledEdit opens text through BTranslationUtils::GetStyledText() without
# a hint: every file must reach the editor unchanged, or saving it writes
# the rendered text over the original
mkdir -p /tmp/md-plain
cat > /tmp/md-plain/hello.c <<'C'
/*
 * A doc comment.
 * Copyright 2026 nobody.
 */
#include <stdio.h>

int
main()
{
	printf("**not bold**\n");
	return 0;
}
C
cat > /tmp/md-plain/Jamfile <<'J'
SubDir HAIKU_TOP src apps hello ;

# the sources
Application Hello : Hello.cpp : be ;
J
printf 'shopping:\n- milk\n- eggs\n' > /tmp/md-plain/todo.txt
printf -- '- a\n- b\n' > /tmp/md-plain/short.txt
printf 'Dear Ann,\n\nsee you at five.\n' > /tmp/md-plain/letter.txt
cp documents/features.md /tmp/md-plain/features.md
for f in hello.c Jamfile todo.txt short.txt letter.txt features.md; do
	out=$(./markdown_styled_open /tmp/md-plain/$f)
	[ $? = 0 ] && pass "StyledEdit path: $f opens unchanged" \
		|| { echo "  $out"; bad "StyledEdit path: $f opens unchanged"; }
done

if [ $fail = 0 ]; then
	echo "ALL TESTS PASSED"
else
	echo "SOME TESTS FAILED"
fi
