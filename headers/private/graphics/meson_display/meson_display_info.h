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

#define MESON_DISPLAY_MAX_CLOCK			297000
	// kHz, for a display that does not know the signal of HDMI 2.0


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

	uint32			max_pixel_clock;	// kHz, with the connected display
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


/*!	Whether the driver can send \a timing. The SoC goes up to 3840x2160, with
	a total width of 5500 at 24 Hz. The blanking has to fit the fields of the
	transmitter, and the encoder is 3 pixels late at most.
*/
static inline bool
meson_display_valid_timing(const display_timing& timing, uint32 maxClock)
{
	return (timing.flags & B_TIMING_INTERLACED) == 0
		&& timing.pixel_clock >= 25000 && timing.pixel_clock <= maxClock
		&& timing.h_display >= 640
		&& timing.h_display <= 3840
		&& timing.h_sync_start >= timing.h_display + 3
		&& timing.h_sync_end > timing.h_sync_start
		&& timing.h_sync_end - timing.h_sync_start < 1024
		&& timing.h_total > timing.h_sync_end && timing.h_total <= 5500
		&& timing.v_display >= 480
		&& timing.v_display <= 2160
		&& timing.v_sync_start > timing.v_display
		&& timing.v_sync_end > timing.v_sync_start
		&& timing.v_sync_end - timing.v_sync_start < 64
		&& timing.v_total > timing.v_sync_end
		&& timing.v_total - timing.v_display < 256;
}


/*!	The data block after \a block, or the first one with NULL, of the EDID's
	CTA-861 extension. NULL if there is none. The first byte has the tag in
	bits 7:5 and the number of bytes after it in bits 4:0.
*/
static inline const uint8*
meson_display_next_data_block(const uint8* edid, uint32 length,
	const uint8* block)
{
	const uint8* extension = edid + 128;
	if (length < 256 || extension[0] != 2 || extension[2] > 127)
		return NULL;
	const uint8* end = extension + extension[2];
	block = block == NULL ? extension + 4 : block + 1 + (*block & 0x1f);
	return block < end && block + (*block & 0x1f) < end ? block : NULL;
}


/*!	Whether \a block is a vendor's one (tag 3), with at least \a length bytes
	after the tag.
*/
static inline bool
meson_display_is_vendor_block(const uint8* block, uint32 vendor, uint32 length)
{
	return (*block >> 5) == 3 && (*block & 0x1f) >= length
		&& (uint32)(block[1] | (block[2] << 8) | (block[3] << 16)) == vendor;
}


#endif	// MESON_DISPLAY_INFO_H
