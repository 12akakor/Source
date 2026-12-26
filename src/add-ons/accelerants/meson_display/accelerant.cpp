/*
 * Copyright 2026, air/OS. All rights reserved.
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	Accelerant for the HDMI output of the Amlogic S905X (meson_display),
	after the bcm2711_display accelerant. The kernel driver owns the display
	and the frame buffer. No acceleration.
*/


#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <Accelerant.h>
#include <OS.h>

#include <create_display_modes.h>
#include <edid.h>
#include <meson_display_info.h>


struct accelerant_info {
	int							device;
	bool						is_clone;
	area_id						shared_info_area;
	meson_display_shared_info*	shared_info;
	area_id						mode_list_area;
	display_mode*				mode_list;
	uint32						mode_count;
	uint32						edid_generation;
	area_id						frame_buffer_area;
	void*						frame_buffer;
	uint32						frame_buffer_generation;
};

static accelerant_info* gInfo;


static bool
is_mode_supported(display_mode* mode)
{
	return meson_display_valid_timing(mode->timing,
		gInfo->shared_info->max_pixel_clock);
}


/*!	Adds the 3840x2160 modes of the EDID's CTA-861 extension that
	create_display_modes() does not know. It only has the detailed timings of
	the base block, where a display lists one of them at most.
*/
static uint32
get_4k_modes(const uint8* edid, uint32 length, display_mode* modes)
{
	static const struct {
		uint8	code;			// CTA-861
		uint8	hdmiCode;		// HDMI 1.4
		uint32	clock;
		uint16	hSyncStart, hSyncEnd, hTotal;
	} kModes[] = {
		{ 93, 3, 297000, 5116, 5204, 5500 },		// 24 Hz
		{ 94, 2, 297000, 4896, 4984, 5280 },		// 25 Hz
		{ 95, 1, 297000, 4016, 4104, 4400 },		// 30 Hz
		{ 96, 0, 594000, 4896, 4984, 5280 },		// 50 Hz
		{ 97, 0, 594000, 4016, 4104, 4400 }		// 60 Hz
	};

	uint32 found = 0;
	const uint8* block = NULL;
	while ((block = meson_display_next_data_block(edid, length, block))
			!= NULL) {
		uint32 size = *block & 0x1f;
		const uint8* codes = block + 1;
		uint32 count = 0;
		bool hdmi = meson_display_is_vendor_block(block, 0x000c03, 8);
		if ((*block >> 5) == 2) {
			count = size;
		} else if (hdmi && (block[8] & (1 << 5)) != 0) {
			// the codes come after the optional latencies
			uint32 offset = 9 + ((block[8] & (1 << 7)) != 0 ? 2 : 0)
				+ ((block[8] & (1 << 6)) != 0 ? 2 : 0) + 1;
			if (offset <= size) {
				codes = block + offset + 1;
				count = min_c((uint32)block[offset] >> 5, size - offset);
			}
		}
		for (uint32 i = 0; i < count; i++) {
			for (uint32 j = 0; j < B_COUNT_OF(kModes); j++) {
				if (codes[i] == (hdmi ? kModes[j].hdmiCode : kModes[j].code)
					&& codes[i] != 0) {
					found |= 1 << j;
				}
			}
		}
	}

	uint32 count = 0;
	for (uint32 i = 0; i < B_COUNT_OF(kModes); i++) {
		if ((found & (1 << i)) == 0)
			continue;
		display_mode& mode = modes[count++];
		mode = gInfo->shared_info->current_mode;
		mode.timing = (display_timing){ kModes[i].clock, 3840,
			kModes[i].hSyncStart, kModes[i].hSyncEnd, kModes[i].hTotal, 2160,
			2168, 2178, 2250, B_POSITIVE_HSYNC | B_POSITIVE_VSYNC };
		mode.virtual_width = 3840;
		mode.virtual_height = 2160;
	}
	return count;
}


/*!	Makes the mode list for the connected display, in place of an earlier one.
	It has the mode that is shown when the display comes.
*/
static status_t
create_mode_list()
{
	const meson_display_shared_info& sharedInfo = *gInfo->shared_info;
	uint32 generation = sharedInfo.edid_generation;
	edid1_info edid;
	bool hasEDID = sharedInfo.edid_length >= sizeof(edid1_raw);
	if (hasEDID) {
		edid_decode_blocks(&edid, (const edid1_raw*)sharedInfo.edid,
			sharedInfo.edid_length / sizeof(edid1_raw));
	}

	display_mode modes[6];
	modes[0] = generation == 0
		? sharedInfo.firmware_mode : sharedInfo.current_mode;
	uint32 count = 1 + get_4k_modes(sharedInfo.edid, sharedInfo.edid_length,
		modes + 1);

	const color_space space = B_RGB32;
	area_id area = create_display_modes("meson display modes",
		hasEDID ? &edid : NULL, modes, count, &space, 1, is_mode_supported,
		&gInfo->mode_list, &gInfo->mode_count);
	if (area < 0)
		return area;
	delete_area(gInfo->mode_list_area);
	gInfo->mode_list_area = area;
	gInfo->edid_generation = generation;
	return B_OK;
}


static status_t
map_frame_buffer()
{
	uint32 generation = gInfo->shared_info->frame_buffer_generation;
	area_info info;
	if (ioctl(gInfo->device, MESON_DISPLAY_CLONE_FRAME_BUFFER, &info,
			sizeof(info)) != 0) {
		return errno;
	}
	delete_area(gInfo->frame_buffer_area);
	gInfo->frame_buffer_area = info.area;
	gInfo->frame_buffer = info.address;
	gInfo->frame_buffer_generation = generation;
	return B_OK;
}


static void
uninit_common()
{
	delete_area(gInfo->frame_buffer_area);
	delete_area(gInfo->mode_list_area);
	delete_area(gInfo->shared_info_area);
	free(gInfo);
	gInfo = NULL;
}


/*!	Common part of the primary accelerant and of its clones. */
static status_t
init_common(int device, bool isClone)
{
	gInfo = (accelerant_info*)calloc(1, sizeof(accelerant_info));
	if (gInfo == NULL)
		return B_NO_MEMORY;
	gInfo->device = device;
	gInfo->is_clone = isClone;
	gInfo->shared_info_area = -1;
	gInfo->mode_list_area = -1;
	gInfo->frame_buffer_area = -1;

	area_id sharedArea;
	status_t status = B_OK;
	if (ioctl(device, MESON_DISPLAY_GET_PRIVATE_DATA, &sharedArea,
			sizeof(sharedArea)) != 0) {
		status = errno;
	}
	if (status == B_OK) {
		gInfo->shared_info_area = clone_area("meson display shared info",
			(void**)&gInfo->shared_info, B_ANY_ADDRESS, B_READ_AREA,
			sharedArea);
		if (gInfo->shared_info_area < 0)
			status = gInfo->shared_info_area;
	}
	if (status == B_OK)
		status = create_mode_list();
	if (status == B_OK)
		status = map_frame_buffer();
	if (status != B_OK)
		uninit_common();
	return status;
}


//	#pragma mark - general


static status_t
meson_init_accelerant(int device)
{
	return init_common(device, false);
}


static void
meson_uninit_accelerant()
{
	// only a clone opened the device itself
	if (gInfo->is_clone)
		close(gInfo->device);
	uninit_common();
}


static ssize_t
meson_accelerant_clone_info_size()
{
	return B_PATH_NAME_LENGTH;
}


static void
meson_get_accelerant_clone_info(void* info)
{
	strlcpy((char*)info, "/dev/" MESON_DISPLAY_DEVICE_NAME,
		B_PATH_NAME_LENGTH);
}


static status_t
meson_clone_accelerant(void* info)
{
	int device = open((const char*)info, B_READ_WRITE);
	if (device < 0)
		return errno;
	status_t status = init_common(device, true);
	if (status != B_OK)
		close(device);
	return status;
}


static status_t
meson_get_accelerant_device_info(accelerant_device_info* info)
{
	info->version = B_ACCELERANT_VERSION;
	strlcpy(info->name, "Amlogic S905X HDMI", sizeof(info->name));
	strlcpy(info->chipset, "Amlogic GXL", sizeof(info->chipset));
	strlcpy(info->serial_no, "None", sizeof(info->serial_no));
	info->memory = gInfo->shared_info->frame_buffer_size;
	info->dac_speed = 0;
	return B_OK;
}


//	#pragma mark - modes


static uint32
meson_accelerant_mode_count()
{
	return gInfo->mode_count;
}


static status_t
meson_get_mode_list(display_mode* modes)
{
	memcpy(modes, gInfo->mode_list, gInfo->mode_count * sizeof(display_mode));
	return B_OK;
}


static status_t
meson_set_display_mode(display_mode* mode)
{
	if (ioctl(gInfo->device, MESON_DISPLAY_SET_DISPLAY_MODE, mode,
			sizeof(display_mode)) != 0) {
		return errno;
	}
	return B_OK;
}


static status_t
meson_get_display_mode(display_mode* mode)
{
	*mode = gInfo->shared_info->current_mode;
	return B_OK;
}


/*!	The boot firmware chose its mode by the EDID, and the user has seen a
	picture with it. For a display connected later, app_server takes the mode
	from the EDID. The firmware does not go beyond 1920 pixels a line, and
	without acceleration that is also the better choice here: a larger mode is
	only set if the user asks for it.
*/
static status_t
meson_get_preferred_display_mode(display_mode* mode)
{
	if (gInfo->shared_info->edid_generation == 0) {
		*mode = gInfo->shared_info->firmware_mode;
		return B_OK;
	}

	const display_mode* fullHD = NULL;
	bool larger = false;
	for (uint32 i = 0; i < gInfo->mode_count; i++) {
		const display_timing& timing = gInfo->mode_list[i].timing;
		uint32 refresh = timing.pixel_clock * 1000
			/ ((uint32)timing.h_total * timing.v_total);
		larger |= timing.h_display > 1920;
		if (timing.h_display == 1920 && timing.v_display == 1080
			&& (refresh == 59 || refresh == 60)) {
			fullHD = &gInfo->mode_list[i];
		}
	}
	if (!larger || fullHD == NULL)
		return B_ERROR;
	*mode = *fullHD;
	return B_OK;
}


static status_t
meson_get_edid_info(void* info, size_t size, uint32* _version)
{
	const meson_display_shared_info& sharedInfo = *gInfo->shared_info;
	if (sharedInfo.edid_length < sizeof(edid1_raw))
		return B_ERROR;
	if (size < sizeof(edid1_info))
		return B_BUFFER_OVERFLOW;

	edid_decode_blocks((edid1_info*)info, (const edid1_raw*)sharedInfo.edid,
		sharedInfo.edid_length / sizeof(edid1_raw));
	*_version = EDID_VERSION_1;
	return B_OK;
}


static status_t
meson_get_frame_buffer_config(frame_buffer_config* config)
{
	// a mode change may have given the driver a new buffer
	if (gInfo->frame_buffer_generation
			!= gInfo->shared_info->frame_buffer_generation) {
		status_t status = map_frame_buffer();
		if (status != B_OK)
			return status;
	}
	config->frame_buffer = gInfo->frame_buffer;
	config->frame_buffer_dma = NULL;
	config->bytes_per_row = gInfo->shared_info->bytes_per_row;
	return B_OK;
}


/*!	app_server asks once a second. True when another display was connected.
	There is no built-in panel.
*/
static bool
meson_update_connected_displays(bool* internalPanelOn)
{
	*internalPanelOn = true;
	return ioctl(gInfo->device, MESON_DISPLAY_UPDATE_DISPLAYS, NULL, 0) == 0
		&& gInfo->edid_generation != gInfo->shared_info->edid_generation
		&& create_mode_list() == B_OK;
}


/*!	Each mode has the one pixel clock of its timing. */
static status_t
meson_get_pixel_clock_limits(display_mode* mode, uint32* _low, uint32* _high)
{
	*_low = *_high = mode->timing.pixel_clock;
	return B_OK;
}


//	#pragma mark - DPMS


static uint32
meson_dpms_capabilities()
{
	return B_DPMS_ON | B_DPMS_OFF;
}


static uint32
meson_dpms_mode()
{
	return gInfo->shared_info->dpms_mode;
}


static status_t
meson_set_dpms_mode(uint32 mode)
{
	if (ioctl(gInfo->device, MESON_DISPLAY_SET_DPMS_MODE, &mode,
			sizeof(mode)) != 0) {
		return errno;
	}
	return B_OK;
}


//	#pragma mark -


extern "C" void*
get_accelerant_hook(uint32 feature, void* data)
{
	switch (feature) {
		// general
		case B_INIT_ACCELERANT:
			return (void*)meson_init_accelerant;
		case B_UNINIT_ACCELERANT:
			return (void*)meson_uninit_accelerant;
		case B_CLONE_ACCELERANT:
			return (void*)meson_clone_accelerant;
		case B_ACCELERANT_CLONE_INFO_SIZE:
			return (void*)meson_accelerant_clone_info_size;
		case B_GET_ACCELERANT_CLONE_INFO:
			return (void*)meson_get_accelerant_clone_info;
		case B_GET_ACCELERANT_DEVICE_INFO:
			return (void*)meson_get_accelerant_device_info;

		// modes
		case B_ACCELERANT_MODE_COUNT:
			return (void*)meson_accelerant_mode_count;
		case B_GET_MODE_LIST:
			return (void*)meson_get_mode_list;
		case B_SET_DISPLAY_MODE:
			return (void*)meson_set_display_mode;
		case B_GET_DISPLAY_MODE:
			return (void*)meson_get_display_mode;
		case B_GET_PREFERRED_DISPLAY_MODE:
			return (void*)meson_get_preferred_display_mode;
		case B_GET_EDID_INFO:
			return (void*)meson_get_edid_info;
		case B_GET_FRAME_BUFFER_CONFIG:
			return (void*)meson_get_frame_buffer_config;
		case B_GET_PIXEL_CLOCK_LIMITS:
			return (void*)meson_get_pixel_clock_limits;
		case B_UPDATE_CONNECTED_DISPLAYS:
			return (void*)meson_update_connected_displays;

		// DPMS
		case B_DPMS_CAPABILITIES:
			return (void*)meson_dpms_capabilities;
		case B_DPMS_MODE:
			return (void*)meson_dpms_mode;
		case B_SET_DPMS_MODE:
			return (void*)meson_set_dpms_mode;
	}

	return NULL;
}
