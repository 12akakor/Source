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
*/


#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <OS.h>

#include <lima/lima_haiku.h>


static const char* const kPipeNames[] = { "GP", "PP" };


static lima_haiku_get_times
get_times(int fd, bool setEvents = false, uint32 event = 0)
{
	lima_haiku_get_times request = {};
	request.set_events = setEvents;
	request.events[0] = request.events[1] = event;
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
		get_times(fd, true, event);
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
	get_times(fd, true, LIMA_HAIKU_NO_EVENT);
}


int
main(int argc, char** argv)
{
	bool scanEvents = argc == 2 && strcmp(argv[1], "scan") == 0;
	int seconds = argc == 2 ? atoi(argv[1]) : 0;
	if (!scanEvents && seconds <= 0) {
		printf("usage: mali_times <seconds> | scan\n");
		return 1;
	}

	int fd = open(LIMA_HAIKU_DEVICE_PATH, O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		printf("FAILED: %s: %s\n", LIMA_HAIKU_DEVICE_PATH, strerror(errno));
		return 1;
	}
	if (scanEvents)
		scan(fd);
	else
		show_times(fd, seconds);
	close(fd);
	return 0;
}
