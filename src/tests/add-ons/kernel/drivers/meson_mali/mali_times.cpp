/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	Shows where the time of the jobs of the Mali-450 goes while something else
	draws, from the measurements of the meson_mali driver.

	mali_times <seconds>	the times over that period
	mali_times scan			counts the events 0 to 7 for a second each; an
							event that is the clock gives a steady number of
							counts per microsecond, the MHz
	mali_times clock <MHz> <program> [arguments]
							runs the program with the GPU at 500, 666 or 744
							MHz and prints the clock that was measured
							meanwhile; ends with the exit code of the program,
							or 125 if it was not started. Above 500 MHz it
							watches the temperature: at 80 C, or if that can't
							be read, the clock goes back to 500 MHz
*/


#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <sys/wait.h>

#include <OS.h>

#include <lima/lima_haiku.h>


static const char* const kPipeNames[] = { "GP", "PP" };
static const uint32 kClockEvents[] = { 1, 0 };
	// found with the scan on a Beelink MiniMXIII II

static const char* const kThermalPath = "/dev/power/meson_thermal/0";
static const int kHotTemperature = 80;
	// Beelink's Android slows the GPU down from here on


static lima_haiku_get_times
get_times(int fd, bool setEvents = false, uint32 gpEvent = 0,
	uint32 ppEvent = 0)
{
	lima_haiku_get_times request = {};
	request.set_events = setEvents;
	request.events[LIMA_PIPE_GP] = gpEvent;
	request.events[LIMA_PIPE_PP] = ppEvent;
	if (ioctl(fd, LIMA_HAIKU_GET_TIMES, &request, sizeof(request)) != 0) {
		printf("FAILED: GET_TIMES: %s\n", strerror(errno));
		exit(1);
	}
	return request;
}


static void
print_line(const char* what, uint64 time, uint64 jobs, uint64 total)
{
	printf("  %-22s %9.1f us per job  %9.1f us per s  %5.1f %%\n", what,
		jobs == 0 ? 0 : time / 1e3 / jobs, time * 1e6 / total,
		time * 1e2 / total);
}


static void
show_times(int fd, int seconds)
{
	lima_haiku_get_times before = get_times(fd);
	snooze(seconds * 1000000LL);
	lima_haiku_get_times after = get_times(fd);

	uint64 total = after.now_ns - before.now_ns;
	uint64 idle = after.idle_ns - before.idle_ns;
	uint64 running = 0;
	uint64 known = idle;
	for (uint32 i = 0; i < 2; i++) {
		const lima_haiku_pipe_times& a = after.pipes[i];
		const lima_haiku_pipe_times& b = before.pipes[i];
		uint64 jobs = a.jobs - b.jobs;
		printf("%s: %" B_PRIu64 " jobs, %.1f per s\n", kPipeNames[i], jobs,
			jobs * 1e9 / total);
		print_line("prepare", a.prepare_ns - b.prepare_ns, jobs, total);
		print_line("running", a.running_ns - b.running_ns, jobs, total);
		print_line("wake the job thread", a.wake_ns - b.wake_ns, jobs, total);
		print_line("reset after the job", a.finish_ns - b.finish_ns, jobs,
			total);
		running += a.running_ns - b.running_ns;
		known += a.prepare_ns - b.prepare_ns + a.running_ns - b.running_ns
			+ a.wake_ns - b.wake_ns + a.finish_ns - b.finish_ns;
	}
	printf("GPU busy %.1f %%, no job there %.1f %%, all the rest %.1f %%\n",
		running * 1e2 / total, idle * 1e2 / total,
		((double)total - running - idle) * 1e2 / total);
	printf("%.1f %% of the time is in none of the lines above\n",
		((double)total - known) * 1e2 / total);
}


static void
scan(int fd)
{
	printf("counts per us of running; the clock is the steady one\n");
	for (uint32 event = 0; event < 8; event++) {
		get_times(fd, true, event, event);
		snooze(50000);
			// a job that runs still counts the event before
		lima_haiku_get_times times[3];
		for (uint32 i = 0; i < 3; i++) {
			if (i != 0)
				snooze(500000);
			times[i] = get_times(fd);
		}
		printf("event %" B_PRIu32 ":", event);
		for (uint32 pipe = 0; pipe < 2; pipe++) {
			printf("  %s", kPipeNames[pipe]);
			for (uint32 i = 0; i < 2; i++) {
				const lima_haiku_pipe_times& a = times[i + 1].pipes[pipe];
				const lima_haiku_pipe_times& b = times[i].pipes[pipe];
				uint64 running = a.running_ns - b.running_ns;
				if (running == 0)
					printf(" no jobs");
				else {
					printf(" %7.2f",
						(a.counted - b.counted) * 1e3 / running);
				}
			}
		}
		printf("\n");
		fflush(stdout);
	}
	get_times(fd, true, LIMA_HAIKU_NO_EVENT, LIMA_HAIKU_NO_EVENT);
}


/*!	Sets the clock, or with 0 only asks for it. */
static uint32
set_clock(int fd, uint32 mhz)
{
	lima_haiku_set_clock request = { mhz, 0 };
	if (ioctl(fd, LIMA_HAIKU_SET_CLOCK, &request, sizeof(request)) != 0) {
		printf("FAILED: clock of %" B_PRIu32 " MHz: %s\n", mhz,
			strerror(errno));
		exit(125);
	}
	return request.mhz;
}


/*!	In degrees Celsius, or -1. */
static int
read_temperature()
{
	int fd = open(kThermalPath, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -1;
	char text[256];
	ssize_t length = read(fd, text, sizeof(text) - 1);
	close(fd);
	if (length <= 0)
		return -1;
	text[length] = '\0';
	const char* current = strstr(text, "Current Temperature:");
	int celsius;
	if (current == NULL
		|| sscanf(current, "Current Temperature: %d", &celsius) != 1) {
		return -1;
	}
	return celsius;
}


/*!	The driver goes back to 500 MHz when this program ends, however it ends. */
static int
run_with_clock(int fd, uint32 mhz, char** program)
{
	int first = read_temperature();
	if (mhz > 500 && (first < 0 || first >= kHotTemperature)) {
		printf("FAILED: no %" B_PRIu32 " MHz at %d C (-1 is unknown)\n", mhz,
			first);
		return 125;
	}
	set_clock(fd, mhz);
	lima_haiku_get_times before = get_times(fd, true,
		kClockEvents[LIMA_PIPE_GP], kClockEvents[LIMA_PIPE_PP]);

	pid_t child = fork();
	if (child == 0) {
		execvp(program[0], program);
		printf("FAILED: %s: %s\n", program[0], strerror(errno));
		fflush(stdout);
		_exit(125);
	}
	int status;
	int highest = first;
	bool stopped = false;
	pid_t ended = child;
	for (uint32 i = 1; child > 0
			&& (ended = waitpid(child, &status, WNOHANG)) == 0; i++) {
		snooze(50000);
		if (i % 20 != 0)
			continue;
		int celsius = read_temperature();
		highest = max_c(highest, celsius);
		if (mhz > 500 && !stopped
			&& (celsius < 0 || celsius >= kHotTemperature)) {
			printf("%d C (-1 is unknown): back to 500 MHz\n", celsius);
			fflush(stdout);
			lima_haiku_set_clock request = { 500, 0 };
			ioctl(fd, LIMA_HAIKU_SET_CLOCK, &request, sizeof(request));
				// fails only if the GPU is off for good
			stopped = true;
		}
	}
	if (ended < 0) {
		printf("FAILED: %s: %s\n", program[0], strerror(errno));
		return 125;
	}

	lima_haiku_get_times after = get_times(fd, true, LIMA_HAIKU_NO_EVENT,
		LIMA_HAIKU_NO_EVENT);
	printf("GPU clock: asked for %" B_PRIu32 " MHz, measured", mhz);
	for (uint32 i = 0; i < 2; i++) {
		uint64 running = after.pipes[i].running_ns - before.pipes[i].running_ns;
		if (running == 0)
			printf(" %s no jobs", kPipeNames[i]);
		else {
			printf(" %s %.1f", kPipeNames[i],
				(after.pipes[i].counted - before.pipes[i].counted) * 1e3
					/ running);
		}
	}
	printf("\ntemperature: %d C before, %d C at most\n", first, highest);
	uint32 now = set_clock(fd, 0);
	if (now != mhz && !stopped) {
		printf("a job failed meanwhile, so the clock went back to %" B_PRIu32
			" MHz\n", now);
	}
	return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}


int
main(int argc, char** argv)
{
	bool scanEvents = argc == 2 && strcmp(argv[1], "scan") == 0;
	int mhz = argc >= 4 && strcmp(argv[1], "clock") == 0 ? atoi(argv[2]) : 0;
	int seconds = argc == 2 ? atoi(argv[1]) : 0;
	if (!scanEvents && mhz <= 0 && seconds <= 0) {
		printf("usage: mali_times <seconds> | scan"
			" | clock <MHz> <program> [arguments]\n");
		return 1;
	}

	int fd = open(LIMA_HAIKU_DEVICE_PATH, O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		printf("FAILED: %s: %s\n", LIMA_HAIKU_DEVICE_PATH, strerror(errno));
		return mhz > 0 ? 125 : 1;
	}
	if (mhz > 0)
		return run_with_clock(fd, mhz, argv + 3);
	if (scanEvents)
		scan(fd);
	else
		show_times(fd, seconds);
	close(fd);
	return 0;
}
