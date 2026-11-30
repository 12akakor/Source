/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT license.
 * SPDX-License-Identifier: MIT
 */

#include <stdint.h>
#include <stdio.h>

#include <input/touchpad_speed.h>


static int
check(const char* what, int32_t width, int32_t height, int16_t expectedWidth,
	int8_t expectedSpeed)
{
	int16_t areaWidth = 0;
	int16_t areaHeight = 0;
	int8_t speed = 0;
	touchpad_area_and_speed(width, height, 4100, 3140, areaWidth, areaHeight,
		speed);

	bool ok = areaWidth == expectedWidth && areaHeight > 0
		&& speed == expectedSpeed && speed >= 1 && 3 / speed > 0;
	printf("  %-22s width %6d -> %6d, speed %3d (expected %3d): %s\n",
		what, width, areaWidth, speed, expectedSpeed, ok ? "PASS" : "FAIL");
	return ok ? 0 : 1;
}


int
main()
{
	int failures = 0;
	failures += check("zero width", 0, 1000, 4100, 1);
	failures += check("negative width", -5, 1000, 4100, 1);
	failures += check("reversed area", 100, 50, 4100, 1);
	failures += check("one column", 1, 1000, 4100, 127);
	failures += check("normal synaptics", 2050, 1570, 2050, 2);
	failures += check("oversized width", 100000, 1000, 4100, 1);

	printf("touchpad_speed_test: %s (%d failure(s))\n",
		failures == 0 ? "PASS" : "FAIL", failures);
	return failures == 0 ? 0 : 1;
}
