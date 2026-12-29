/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 *
 * Time to read 64 KB from the random device, idle and with 8 busy threads.
 * /dev/misc/urandom_old is the driver from before 93313bd20.
 */


#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <OS.h>


static status_t
busy_thread(void*)
{
	while (true)
		;
	return B_OK;
}


static bool
measure(const char* device, const char* load, int count)
{
	static char buffer[65536];
	int fd = open(device, O_RDONLY);
	if (fd < 0) {
		printf("%s: %s\n", device, strerror(errno));
		return false;
	}

	bool ok = true;
	for (int i = 0; i < count; i++) {
		bigtime_t start = system_time();
		ssize_t bytesRead = read(fd, buffer, sizeof(buffer));
		bigtime_t duration = system_time() - start;
		if (bytesRead != (ssize_t)sizeof(buffer))
			ok = false;
		printf("%s, %s: %zd bytes in %" B_PRId64 ".%03d ms\n", device, load,
			bytesRead, duration / 1000, (int)(duration % 1000));
		fflush(stdout);
	}
	close(fd);
	return ok;
}


int
main()
{
	const char* kNew = "/dev/urandom";
	const char* kOld = "/dev/misc/urandom_old";

	bool ok = measure(kNew, "idle", 5);
	ok &= measure(kOld, "idle", 5);

	for (int i = 0; i < 8; i++) {
		resume_thread(spawn_thread(busy_thread, "busy", B_NORMAL_PRIORITY,
			NULL));
	}

	ok &= measure(kNew, "8 busy threads", 5);
	// takes a minute or so
	ok &= measure(kOld, "8 busy threads", 1);
	return ok ? 0 : 1;
}
