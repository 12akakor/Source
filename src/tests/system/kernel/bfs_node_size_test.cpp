/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT license.
 * SPDX-License-Identifier: MIT
 */

#include <stdint.h>
#include <stdio.h>

#include "bfs_node_size.h"


static int
check(uint32_t size, bool expected, const char* what)
{
	bool actual = bfs_valid_node_size(size);
	printf("  %-12s %10u: %s (expected %s)\n", what, size,
		actual ? "valid" : "invalid", expected ? "valid" : "invalid");
	return actual == expected ? 0 : 1;
}


int
main()
{
	int failures = 0;

	const uint32_t invalid[] = { 0, 1, 511, 513, 1000, 65535, 131072,
		0x80000000u, 0xffffffffu };
	for (uint32_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); i++)
		failures += check(invalid[i], false, "reject");

	const uint32_t valid[] = { 512, 1024, 2048, 4096, 8192, 16384, 32768,
		65536 };
	for (uint32_t i = 0; i < sizeof(valid) / sizeof(valid[0]); i++)
		failures += check(valid[i], true, "accept");

	printf("bfs_node_size_test: %s (%d failure(s))\n",
		failures == 0 ? "PASS" : "FAIL", failures);
	return failures == 0 ? 0 : 1;
}
