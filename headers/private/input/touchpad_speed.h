/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT license.
 * SPDX-License-Identifier: MIT
 */
#ifndef TOUCHPAD_SPEED_H
#define TOUCHPAD_SPEED_H

#include <stdint.h>


/*!	Derive the touchpad area and speed from the reported spec. A driver may
	report an empty or reversed area, which must not become a divisor, and
	the speed has to fit in the int8 the movement maker stores it in.
*/
static inline void
touchpad_area_and_speed(int32_t rawWidth, int32_t rawHeight,
	int32_t defaultWidth, int32_t defaultHeight, int16_t& areaWidth,
	int16_t& areaHeight, int8_t& speed)
{
	areaWidth = rawWidth > 0 && rawWidth <= 32767
		? (int16_t)rawWidth : (int16_t)defaultWidth;
	areaHeight = rawHeight > 0 && rawHeight <= 32767
		? (int16_t)rawHeight : (int16_t)defaultHeight;

	int32_t scaled = defaultWidth / areaWidth;
	if (scaled < 1)
		scaled = 1;
	else if (scaled > 127)
		scaled = 127;
	speed = (int8_t)scaled;
}


#endif	// TOUCHPAD_SPEED_H
