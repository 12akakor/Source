/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT license.
 * SPDX-License-Identifier: MIT
 */
#ifndef R5_MALLOC_MUTEX_H
#define R5_MALLOC_MUTEX_H

#include <OS.h>
#include <shared/locks.h>


/*!	One malloc lock per cache line. Two locks sharing a line make unrelated
	threads invalidate each other's cache line on every allocation.
*/
struct r5_padded_mutex {
	mutex	lock;
} __attribute__((aligned(64)));


#endif	// R5_MALLOC_MUTEX_H
