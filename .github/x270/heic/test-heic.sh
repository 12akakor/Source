#!/bin/bash
# Test images only: HEIC translator test. Runs at boot from the UserBootscript
# and by hand: bash /boot/home/tests/heic/test-heic.sh
# Every line that starts with OK or FAIL is one check. The samples come from
# make-samples.py; the runner compares the decoded pixels with libheif's.
cd "$(dirname "$0")"
work=/tmp/heic-test
rm -rf "$work"
mkdir -p "$work/out"
fail=0
pass() { echo "OK $*"; }
bad() { echo "FAIL $*"; fail=1; }

translate --list > "$work/list.txt" 2>&1
grep -q "HEIC images" "$work/list.txt" \
	&& pass "translator \"HEIC images\" is loaded" \
	|| bad "translator \"HEIC images\" is loaded"

for name in $(cat samples.txt); do
	if translate "$name.heic" "$work/out/$name.bits" bits \
			>"$work/translate.log" 2>&1 && [ -s "$work/out/$name.bits" ]; then
		pass "read $name.heic"
	else
		bad "read $name.heic"
		cat "$work/translate.log"
	fi
done

translate cut.heic "$work/cut.bits" bits >/dev/null 2>&1 \
	&& bad "refuse cut.heic" || pass "refuse cut.heic"

start=$(date +%s)
timeout -s KILL 20 translate grid-bomb.heic "$work/bomb.bits" bits \
	>/dev/null 2>&1
rc=$?
elapsed=$(( $(date +%s) - start ))
[ $rc = 255 -o $rc = 1 ] && [ $elapsed -le 5 ] \
	&& pass "refuse grid-bomb.heic at once (${elapsed}s)" \
	|| bad "refuse grid-bomb.heic at once (exit $rc after ${elapsed}s)"

# the test in the tree (src/tests/add-ons/translators/heic)
./HEICTranslatorTest > "$work/unit.log" 2>&1 && pass "HEICTranslatorTest" \
	|| { bad "HEICTranslatorTest"; cat "$work/unit.log"; }
cat "$work/unit.log"

cp rgb.heic "$work/sniff-rgb"
mimeset -F "$work/sniff-rgb"
type=$(catattr -d BEOS:TYPE "$work/sniff-rgb" 2>/dev/null)
[ "$type" = image/heic ] && pass "MIME type of rgb.heic is image/heic" \
	|| bad "MIME type of rgb.heic is image/heic (got \"$type\")"

# stress (REVIEW.md 4): damaged files, none may crash or hang, and the
# first 3 (a huge size in the header) must be refused
mkdir -p "$work/fuzz"
tar -xf fuzz-heic.tar -C "$work/fuzz"
total=0; refused=0; decoded=0; broken=0
start=$(date +%s)
for f in "$work"/fuzz/*; do
	total=$((total + 1))
	timeout -s KILL 20 translate "$f" "$work/fuzz.bits" bits >/dev/null 2>&1
	rc=$?
	# translate exits with 255 when it cannot translate the file; a crash
	# (128 + signal) or the kill after 20 s (137) is a failure
	case $rc in
		0) decoded=$((decoded + 1)) ;;
		1|255) refused=$((refused + 1)) ;;
		*) broken=$((broken + 1)); echo "fuzz: $(basename "$f") ended with $rc" ;;
	esac
done
for f in $(ls "$work"/fuzz/* | head -n 3); do
	translate "$f" "$work/fuzz.bits" bits >/dev/null 2>&1 \
		&& echo "fuzz: $(basename "$f") was decoded" && broken=$((broken + 1))
done
echo "fuzz: $total files in $(( $(date +%s) - start ))s: $refused refused, $decoded decoded"
[ $total = 1000 ] && [ $broken = 0 ] \
	&& pass "fuzz: 1000 damaged HEIC files, no crash, hang or oversized image" \
	|| bad "fuzz: 1000 damaged HEIC files, no crash, hang or oversized image"
translate rgb.heic "$work/after.bits" bits >/dev/null 2>&1 \
	&& cmp -s "$work/after.bits" "$work/out/rgb.bits" \
	&& pass "read rgb.heic after the fuzz run" \
	|| bad "read rgb.heic after the fuzz run"

# writing: Be bitmaps written as HEIC, then read back; the runner decodes
# the written files with libheif
mkdir -p "$work/written"
for name in $(cat written.txt); do
	if translate "$name.bits" "$work/written/$name.heic" image/heic \
			>"$work/translate.log" 2>&1 && [ -s "$work/written/$name.heic" ]; then
		pass "write $name.heic"
	else
		bad "write $name.heic"
		cat "$work/translate.log"
	fi
	translate "$work/written/$name.heic" "$work/written/$name.bits" bits \
			>/dev/null 2>&1 && pass "read back $name.heic" \
		|| bad "read back $name.heic"
done
# HEIC to HEIC: not taken as a direct translation, so it goes through a bitmap
translate -v rgb.heic "$work/again.heic" image/heic > "$work/translate.log" 2>&1
rc=$?
sed 's/^/  /' "$work/translate.log"
grep -q "Direct translation" "$work/translate.log" \
	&& bad "HEIC to HEIC is not a direct translation" \
	|| pass "HEIC to HEIC is not a direct translation"
[ $rc = 0 ] && translate "$work/again.heic" "$work/again.bits" bits >/dev/null 2>&1 \
	&& pass "HEIC to HEIC through a bitmap" \
	|| bad "HEIC to HEIC through a bitmap"
mimeset -F "$work/written/w-rgb.heic"
type=$(catattr -d BEOS:TYPE "$work/written/w-rgb.heic" 2>/dev/null)
[ "$type" = image/heic ] && pass "MIME type of a written file is image/heic" \
	|| bad "MIME type of a written file is image/heic (got \"$type\")"

# the decoded images go to the CI disk; the runner compares them
for name in RKHEICCI rkheicci; do
	ci=$(mountvolume "$name" 2>&1 \
		| sed -n "s/.*mounted successfully at '\(.*\)'.*/\1/p")
	[ -n "$ci" ] && break
done
if [ -n "$ci" ]; then
	cp "$work"/out/*.bits "$work"/written/*.heic "$work"/written/*.bits \
		"$ci"/ && sync \
		&& pass "decoded images copied to the CI disk" \
		|| bad "decoded images copied to the CI disk"
	unmount "$ci" && echo "heic: ci disk unmounted"
fi

[ $fail = 0 ] && echo "ALL TESTS PASSED" || echo "SOME TESTS FAILED"
exit $fail
