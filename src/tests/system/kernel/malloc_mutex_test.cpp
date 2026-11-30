/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT license.
 * SPDX-License-Identifier: MIT
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <OS.h>

#include <libroot/r5_malloc_mutex.h>


struct worker_data {
	int32		id;
	int32		failures;
};


static status_t
Worker(void* argument)
{
	worker_data* data = (worker_data*)argument;
	for (int32 round = 0; round < 20000; round++) {
		unsigned char* buffer = (unsigned char*)malloc(64);
		if (buffer == NULL) {
			data->failures++;
			return B_ERROR;
		}
		memset(buffer, data->id + round, 64);
		for (int32 i = 0; i < 64; i++) {
			if (buffer[i] != (unsigned char)(data->id + round)) {
				data->failures++;
				break;
			}
		}
		free(buffer);
	}
	return B_OK;
}


int
main()
{
	bool aligned = __alignof__(struct r5_padded_mutex) == 64;
	bool padded = sizeof(struct r5_padded_mutex) >= 64
		&& sizeof(struct r5_padded_mutex) % 64 == 0;
	printf("  mutex alignment %d, size %d: %s\n",
		(int)__alignof__(struct r5_padded_mutex),
		(int)sizeof(struct r5_padded_mutex),
		aligned && padded ? "PASS" : "FAIL");

	bigtime_t start = system_time();
	worker_data data[4];
	thread_id threads[4];
	for (int32 i = 0; i < 4; i++) {
		data[i].id = i + 1;
		data[i].failures = 0;
		threads[i] = spawn_thread(Worker, "malloc worker", B_NORMAL_PRIORITY,
			&data[i]);
		resume_thread(threads[i]);
	}

	int32 failures = aligned && padded ? 0 : 1;
	bigtime_t elapsed = system_time() - start;
	for (int32 i = 0; i < 4; i++) {
		status_t status = B_ERROR;
		wait_for_thread(threads[i], &status);
		failures += data[i].failures;
		if (status != B_OK)
			failures++;
	}

	printf("  80000 allocations in %" B_PRId64 " us\n", elapsed);
	printf("malloc_mutex_test: %s (%d failure(s))\n",
		failures == 0 ? "PASS" : "FAIL", failures);
	return failures == 0 ? 0 : 1;
}
