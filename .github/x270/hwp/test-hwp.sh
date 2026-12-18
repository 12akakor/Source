#!/bin/bash
# Test images only: PR #1538, the processor _OSC/_PDC handshake before HWP.
# Runs at boot from the UserBootscript and by hand:
#   bash /boot/home/tests/hwp/test-hwp.sh [minutes of load]
# Every line that starts with OK or FAIL is one check; INFO lines are for
# reading. The load test writes a heartbeat to heartbeat.txt every 10 s, so
# after a freeze the last line there says when it stopped.
cd "$(dirname "$0")"
here=$PWD
fail=0
minutes=${1:-10}
syslog=/var/log/syslog

pass() { echo "OK $*"; }
bad() { echo "FAIL $*"; fail=1; }
info() { echo "INFO $*"; }

echo "== CPU"
sysinfo -cpu 2>/dev/null | head -6 | sed 's/^/  /'
cpus=$(getconf _NPROCESSORS_ONLN 2>/dev/null)
[ -n "$cpus" ] && [ "$cpus" -gt 0 ] 2>/dev/null || cpus=4
info "$cpus CPUs"

echo "== syslog: handshake, P-states and C-states"
grep -a -E "ACPI processor:|intel_pstates|Intel P-States|x86_acpi_cstates|failed to get _CST|evaluate _CST" \
	"$syslog" | sed 's/^/  /' | head -40

if grep -aq "ACPI processor:" "$syslog"; then
	pass "the kernel logged the processor _OSC/_PDC handshake"
else
	bad "the kernel logged the processor _OSC/_PDC handshake"
fi
if grep -aq "was not told" "$syslog"; then
	bad "every CPU was told ($(grep -a 'was not told' "$syslog" | tail -1))"
else
	pass "no CPU was left untold"
fi
if grep -aq "_OSC sent .*failed" "$syslog" && ! grep -aq "_PDC sent" "$syslog"; then
	bad "an _OSC failed and no _PDC followed"
fi
told=$(grep -a -c "ACPI processor: .*returned\|ACPI processor: .*_PDC sent .*, evaluated" "$syslog")
if grep -aq "nothing to tell" "$syslog"; then
	info "no processor has _OSC or _PDC (as in QEMU)"
else
	info "$told processor objects answered _OSC or _PDC"
	[ "$told" -ge "$cpus" ] && pass "at least one answer per CPU ($told >= $cpus)" \
		|| bad "at least one answer per CPU ($told < $cpus)"
fi
grep -aq "bit 12 accepted" "$syslog" && info "the firmware accepted bit 12 (HWP handover)"
grep -aq "bit 12 not accepted" "$syslog" && info "the firmware did not accept bit 12"

pstates=$(grep -a "using Intel P-States" "$syslog" | tail -1)
if [ -n "$pstates" ]; then
	info "${pstates#*: }"
	case "$pstates" in
		*"HWP active"*) info "HWP is on" ;;
		*) info "HWP is off (PERF_CTL path)" ;;
	esac
else
	info "intel_pstates is not in use"
fi
grep -aq "HWP not enabled, the firmware was not told" "$syslog" \
	&& info "intel_pstates kept HWP off because the firmware was not told"
if grep -aq "x86_acpi_cstates: not every CPU" "$syslog"; then
	bad "x86_acpi_cstates found CPUs without _OSC/_PDC"
fi

# --- load with on/off switching: the reported freezes come under load ----
echo "== load: $cpus busy loops, 20 s on and 10 s off, for $minutes minutes"
: > "$here/heartbeat.txt"
end=$(( $(date +%s) + minutes * 60 ))
round=0
while [ "$(date +%s)" -lt "$end" ]; do
	pids=
	for i in $(seq "$cpus"); do
		( while :; do :; done ) &
		pids="$pids $!"
	done
	sleep 10
	echo "$(date '+%H:%M:%S') round $round, under load" >> "$here/heartbeat.txt"
	sync
	sleep 10
	kill $pids 2>/dev/null
	wait $pids 2>/dev/null
	echo "$(date '+%H:%M:%S') round $round, idle" >> "$here/heartbeat.txt"
	sync
	sleep 10
	round=$(( round + 1 ))
done
pass "$minutes minutes of load ($round rounds) without a freeze"
grep -a -i "panic\|machine check\|mce" "$syslog" | head -5 | sed 's/^/  /'

[ $fail = 0 ] && echo "ALL TESTS PASSED" || echo "SOME TESTS FAILED"
