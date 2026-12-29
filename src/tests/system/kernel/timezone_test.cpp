/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 *
 * Checks how the time zone moves the system time on a machine with a hardware
 * clock, and changes it many times while other threads read the time and wait
 * for it. Puts the settings back; the system time ends where it started. The
 * hardware clock is not written.
 */


#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <OS.h>

#include <syscalls.h>


static const int32 kZone = 3600;
static const bigtime_t kStressTime = 30000000;

static volatile bool sStop;
static bigtime_t sBase;
static int32 sWrongTimes;
static int32 sReads;
static int32 sWaits;


/*!	How far the system time is from GMT if it was right with zone 0. */
static bigtime_t
time_shift()
{
	bigtime_t shift = real_time_clock_usecs() - system_time() - sBase;
	// the two clocks are not read at the same moment
	return (shift + (shift < 0 ? -500000 : 500000)) / 1000000;
}


static void
set_zone(int32 offset)
{
	if (_kern_set_timezone(offset, NULL, 0) != B_OK) {
		fprintf(stderr, "Error: cannot set the time zone\n");
		exit(1);
	}
}


static bool
check(const char* what, bigtime_t expected)
{
	bigtime_t shift = time_shift();
	printf("%s: time moved %" B_PRId64 " s, expected %" B_PRId64 " s\n", what,
		shift, expected);
	return shift == expected;
}


static status_t
read_time(void*)
{
	while (!sStop) {
		bigtime_t shift = time_shift();
		if (shift != 0 && shift != -kZone)
			atomic_add(&sWrongTimes, 1);
		atomic_add(&sReads, 1);
	}
	return B_OK;
}


static status_t
wait_for_time(void* _sem)
{
	sem_id sem = (sem_id)(addr_t)_sem;
	while (acquire_sem_etc(sem, 1, B_ABSOLUTE_REAL_TIME_TIMEOUT,
			real_time_clock_usecs() + 1000) == B_TIMED_OUT) {
		atomic_add(&sWaits, 1);
	}
	return B_OK;
}


int
main()
{
	int32 oldZone;
	char oldName[B_FILE_NAME_LENGTH];
	bool oldIsGMT;
	if (_kern_get_timezone(&oldZone, oldName, sizeof(oldName)) != B_OK
		|| _kern_get_real_time_clock_is_gmt(&oldIsGMT) != B_OK)
		return 1;
	bigtime_t start = real_time_clock_usecs() - system_time();

	set_zone(0);
	_kern_set_real_time_clock_is_gmt(false);
	sBase = real_time_clock_usecs() - system_time();

	// hardware clock in local time, the default
	set_zone(kZone);
	bool ok = check("local, GMT -> GMT+1", -kZone);
	_kern_set_real_time_clock_is_gmt(true);
	ok &= check("GMT+1, local -> GMT", 0);
	set_zone(0);
	ok &= check("GMT, GMT+1 -> GMT", 0);
	_kern_set_real_time_clock_is_gmt(false);
	ok &= check("GMT, GMT -> local", 0);

	system_info info;
	get_system_info(&info);
	sem_id sem = create_sem(0, "timezone test");
	thread_id threads[64];
	uint32 count = min_c(info.cpu_count, 32) * 2;
	for (uint32 i = 0; i < count; i++) {
		threads[i] = spawn_thread(i % 2 == 0 ? read_time : wait_for_time,
			"timezone test", B_NORMAL_PRIORITY, (void*)(addr_t)sem);
		resume_thread(threads[i]);
	}

	int32 rounds = 0;
	bigtime_t stressStart = system_time();
	while (system_time() - stressStart < kStressTime) {
		set_zone(kZone);
		_kern_set_real_time_clock_is_gmt(true);
		set_zone(0);
		_kern_set_real_time_clock_is_gmt(false);
		rounds++;
	}
	bigtime_t duration = system_time() - stressStart;

	sStop = true;
	delete_sem(sem);
	for (uint32 i = 0; i < count; i++) {
		status_t result;
		wait_for_thread(threads[i], &result);
	}

	printf("%" B_PRId32 " rounds of 4 changes, %.2f us per change, %" B_PRId32
		" reads, %" B_PRId32 " waits, %" B_PRId32 " wrong times\n", rounds,
		duration / 4.0 / rounds, sReads, sWaits, sWrongTimes);
	ok &= check("after the stress run", 0);

	_kern_set_real_time_clock_is_gmt(oldIsGMT);
	_kern_set_timezone(oldZone, oldName, strlen(oldName));
	bigtime_t moved = real_time_clock_usecs() - system_time() - start;
	printf("settings are back, time is %" B_PRId64 " us off\n", moved);

	ok &= sWrongTimes == 0 && llabs(moved) < 10000;
	puts(ok ? "PASSED" : "FAILED");
	return ok ? 0 : 1;
}
