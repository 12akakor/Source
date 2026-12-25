/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef MESON_DISPLAY_INFO_H
#define MESON_DISPLAY_INFO_H


#include <Accelerant.h>
#include <Drivers.h>


#define MESON_DISPLAY_ACCELERANT_NAME	"meson_display.accelerant"
#define MESON_DISPLAY_DEVICE_NAME		"graphics/meson_display"

#define MESON_DISPLAY_MAX_WIDTH			1920
#define MESON_DISPLAY_MAX_HEIGHT		1200


/*!	Shared between the kernel driver and the accelerant, which clones it
	read only.
*/
struct meson_display_shared_info {
	display_mode	firmware_mode;		// what the boot firmware set
	display_mode	current_mode;
	uint32			bytes_per_row;
	uint32			frame_buffer_size;
	uint32			frame_buffer_generation;
		// changes when the driver replaces the frame buffer

	uint32			dpms_mode;

	uint32			edid_generation;
		// changes when another display is connected, 0 for the one at boot
	uint32			edid_length;		// base block and first extension
	uint8			edid[256];
};


enum {
	MESON_DISPLAY_GET_PRIVATE_DATA = B_DEVICE_OP_CODES_END + 1,
		// area_id of the shared info
	MESON_DISPLAY_CLONE_FRAME_BUFFER,
		// area_info of a clone of the frame buffer in the caller's team
	MESON_DISPLAY_SET_DISPLAY_MODE,
		// display_mode
	MESON_DISPLAY_SET_DPMS_MODE,
		// uint32
	MESON_DISPLAY_UPDATE_DISPLAYS
		// no argument, looks whether another display was connected
};


/*!	Whether the driver can send \a timing. The size is what U-Boot's driver
	for this SoC allows, the pixel clock what the PLL reaches with an output
	divider of 2 and HDMI without scrambling. The blanking has to fit the
	fields of the transmitter, and the encoder is 3 pixels late at most.
*/
static inline bool
meson_display_valid_timing(const display_timing& timing)
{
	return (timing.flags & B_TIMING_INTERLACED) == 0
		&& timing.pixel_clock >= 25000 && timing.pixel_clock <= 297000
		&& timing.h_display >= 640
		&& timing.h_display <= MESON_DISPLAY_MAX_WIDTH
		&& timing.h_sync_start >= timing.h_display + 3
		&& timing.h_sync_end > timing.h_sync_start
		&& timing.h_sync_end - timing.h_sync_start < 1024
		&& timing.h_total > timing.h_sync_end && timing.h_total <= 4096
		&& timing.v_display >= 480
		&& timing.v_display <= MESON_DISPLAY_MAX_HEIGHT
		&& timing.v_sync_start > timing.v_display
		&& timing.v_sync_end > timing.v_sync_start
		&& timing.v_sync_end - timing.v_sync_start < 64
		&& timing.v_total > timing.v_sync_end
		&& timing.v_total - timing.v_display < 256;
}


#endif	// MESON_DISPLAY_INFO_H
