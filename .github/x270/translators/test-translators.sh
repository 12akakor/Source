#!/bin/bash
# Test images only: QOI and JPEG XL translator test. Runs at boot from the
# UserBootscript and by hand: bash /boot/home/tests/translators/test-translators.sh
# Every line that starts with OK or FAIL is one check. The samples and
# expected.txt come from make-samples.py.
cd "$(dirname "$0")"
here=$PWD
work=/tmp/translator-test
rm -rf "$work"
mkdir -p "$work"
fail=0

pass() { echo "OK $*"; }
bad() { echo "FAIL $*"; fail=1; }

expected() {	# sample -> sha256 of the Be bitmap it must decode to
	awk -v name="$1" '$1 == name { print $2 }' expected.txt
}

decodes_to() {	# file expected-sha256: translate to a Be bitmap and compare
	rm -f "$work/out.bits"
	translate "$1" "$work/out.bits" bits >"$work/translate.log" 2>&1 \
		&& [ "$(sha256sum < "$work/out.bits" | cut -d' ' -f1)" = "$2" ]
}

# --- the add-ons load (the JPEG XL one only if libjxl is found) ---------
translate --list > "$work/list.txt" 2>&1
for name in "QOI images" "JPEG XL images"; do
	grep -q "$name" "$work/list.txt" \
		&& pass "translator \"$name\" is loaded" \
		|| bad "translator \"$name\" is loaded"
done
for f in /boot/system/lib/libjxl.so.0.6 /boot/system/add-ons/Translators/QOITranslator \
		/boot/system/add-ons/Translators/JXLTranslator; do
	[ -e "$f" ] || echo "missing: $f"
done

# --- reading: every lossless sample decodes to exactly the right pixels --
for sample in rgba.qoi rgb.qoi dot.qoi wide.qoi rgba.jxl rgb.jxl grey.jxl box.jxl; do
	if decodes_to "$sample" "$(expected "$sample")"; then
		pass "read $sample"
	else
		bad "read $sample"
		cat "$work/translate.log"
	fi
done

# lossy: the right size, no exact pixels
if translate lossy.jxl "$work/lossy.bits" bits >/dev/null 2>&1 \
	&& [ "$(head -c 32 "$work/lossy.bits" | od -An -tx1 | tr -d ' \n' \
		| cut -c 1-40)" = "6269747300000000000000004220000041900000" ]; then
	pass "read lossy.jxl (41 x 19)"
else
	bad "read lossy.jxl (41 x 19)"
fi

# damaged files are refused, nothing crashes
for sample in cut.qoi cut.jxl; do
	if translate "$sample" "$work/cut.bits" bits >/dev/null 2>&1; then
		bad "refuse $sample"
	else
		pass "refuse $sample"
	fi
done

# --- stress (REVIEW.md 4): damaged files, none may crash or hang ------
fuzz_run() {	# tar-file count attacks: the first <attacks> files must be refused
	local dir="$work/fuzz-$1" total=0 refused=0 decoded=0 broken=0 rc f
	mkdir -p "$dir"
	tar -xf "$1" -C "$dir"
	local start=$(date +%s)
	for f in "$dir"/*; do
		total=$((total + 1))
		timeout -s KILL 20 translate "$f" "$work/fuzz.bits" bits >/dev/null 2>&1
		rc=$?
		# translate exits with 255 when it cannot translate the file; a
		# crash (128 + signal) or the kill after 20 s (137) is a failure
		case $rc in
			0) decoded=$((decoded + 1)) ;;
			1|255) refused=$((refused + 1)) ;;
			*) broken=$((broken + 1)); echo "fuzz: $(basename "$f") ended with $rc" ;;
		esac
	done
	for f in $(ls "$dir"/* | head -n "$3"); do	# the size attacks
		translate "$f" "$work/fuzz.bits" bits >/dev/null 2>&1 \
			&& echo "fuzz: $(basename "$f") was decoded" && broken=$((broken + 1))
	done
	echo "fuzz: $1: $total files in $(( $(date +%s) - start ))s: $refused refused, $decoded decoded"
	[ $total = $2 ] && [ $broken = 0 ] \
		&& pass "fuzz: $2 damaged files from $1, no crash, hang or oversized image" \
		|| bad "fuzz: $2 damaged files from $1, no crash, hang or oversized image"
}
fuzz_run fuzz-qoi.tar 2000 8
fuzz_run fuzz-jxl.tar 1000 3
for f in rgba.qoi rgba.jxl; do
	decodes_to $f "$(expected $f)" \
		&& pass "read $f after the fuzz runs" || bad "read $f after the fuzz runs"
done

# --- QOI review of #1482 -------------------------------------------------
# the widest image goes back to QOI and reads back the same
if translate wide.qoi "$work/wide.bits" bits >/dev/null 2>&1 \
	&& translate "$work/wide.bits" "$work/wide-again.qoi" image/qoi >/dev/null 2>&1 \
	&& decodes_to "$work/wide-again.qoi" "$(expected wide.qoi)"; then
	pass "write wide.qoi (65536 x 2) again and read it back"
else
	bad "write wide.qoi (65536 x 2) again and read it back"
fi
# a B_GRAY8 bitmap is refused as "no translator", not as a general error
if [ ! -e grey8.bits ]; then
	bad "refuse a B_GRAY8 bitmap for QOI (grey8.bits is missing)"
elif translate grey8.bits "$work/grey8.qoi" image/qoi >"$work/translate.log" 2>&1; then
	bad "refuse a B_GRAY8 bitmap for QOI"
elif grep -q "General system error" "$work/translate.log"; then
	bad "refuse a B_GRAY8 bitmap for QOI with B_NO_TRANSLATOR ($(cat "$work/translate.log"))"
else
	pass "refuse a B_GRAY8 bitmap for QOI with B_NO_TRANSLATOR ($(cat "$work/translate.log"))"
fi

# --- QOI review of #1482, second round ----------------------------------
# a bitmap with row padding, and one whose header claims rowBytes and
# dataSize of 4 GiB - 1 for a single pixel: written as QOI, read back
for f in padded.bits huge-rows.bits; do
	rm -f "$work/$f.qoi"
	if translate $f "$work/$f.qoi" image/qoi >"$work/translate.log" 2>&1 \
		&& decodes_to "$work/$f.qoi" "$(expected $f)"; then
		pass "write $f as QOI and read it back"
	else
		bad "write $f as QOI and read it back ($(cat "$work/translate.log"))"
	fi
done
# B_TRANSLATOR_EXT_HEADER_ONLY and _DATA_ONLY give the two parts of the
# full bitmap
for f in rgba.qoi rgba.jxl; do
	if ./translator-ext-test $f "$work/full.bits" "$work/header.bits" \
			"$work/data.bits" >"$work/ext.log" 2>&1 \
		&& [ "$(stat -c %s "$work/header.bits")" = 32 ] \
		&& head -c 32 "$work/full.bits" | cmp -s - "$work/header.bits" \
		&& tail -c +33 "$work/full.bits" | cmp -s - "$work/data.bits"; then
		pass "$f: header only and data only"
	else
		bad "$f: header only and data only ($(cat "$work/ext.log"), sizes $(stat -c %s "$work"/full.bits "$work"/header.bits "$work"/data.bits 2>/dev/null | tr '\n' ' '))"
	fi
done

# --- the MIME database recognises both types by content -----------------
for pair in rgba.qoi:image/qoi rgb.jxl:image/jxl box.jxl:image/jxl; do
	file=${pair%%:*}
	copy="$work/sniff-${file%.*}-${file#*.}"	# no extension to go by
	cp "$file" "$copy"
	mimeset -F "$copy"
	type=$(catattr -d BEOS:TYPE "$copy" 2>/dev/null)
	[ "$type" = "${pair#*:}" ] && pass "MIME type of $file is ${pair#*:}" \
		|| bad "MIME type of $file is ${pair#*:} (got \"$type\")"
done

# --- writing: PNG -> QOI / JPEG XL -> Be bitmap gives the PNG's pixels ----
for ref in rgba rgb; do
	sum=$(expected "$ref.qoi")
	for format in qoi jxl; do
		out="$work/$ref-written.$format"
		if translate "ref-$ref.png" "$out" "image/$format" \
				>"$work/translate.log" 2>&1 && decodes_to "$out" "$sum"; then
			pass "write $ref as $format and read it back"
		else
			bad "write $ref as $format and read it back"
			cat "$work/translate.log"
		fi
	done
done

# --- the type codes in capitals, as typed in a terminal ------------------
for format in QOI JXL; do
	out="$work/code.$format"
	rm -f "$out"
	if translate ref-rgba.png "$out" $format >"$work/translate.log" 2>&1 \
			&& decodes_to "$out" "$(expected rgba.qoi)"; then
		pass "translate to type code $format"
	else
		bad "translate to type code $format"
		cat "$work/translate.log"
	fi
done

# --- lossy files, compared on the runner: one with an ICC profile must come
# out as sRGB (not linear, which is far too dark)
for name in icc-lossy lossy premul straight; do
	translate $name.jxl "$work/decoded-$name.bits" bits >/dev/null 2>&1 \
		&& pass "read $name.jxl" || bad "read $name.jxl"
done

# --- leave the written files for the runner, which decodes them on Linux --
# (FAT labels may come back in another case)
for name in RKTRANSCI rktransci Rktransci; do
	mountvolume "$name" >/dev/null 2>&1 && [ -d "/$name" ] && ci=/$name && break
done
if [ -n "$ci" ]; then
	cp "$work"/*-written.* "$work"/decoded-*.bits "$ci"/ && sync \
		&& pass "written files copied to the CI disk" \
		|| bad "written files copied to the CI disk"
	unmount "$ci" && echo "translators: ci disk unmounted"
else
	echo "translators: no CI disk"
	mountvolume -l 2>&1 | head -20
fi

if [ $fail = 0 ]; then
	echo "ALL TESTS PASSED"
else
	echo "SOME TESTS FAILED"
fi
exit $fail
