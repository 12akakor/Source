/*
 * Copyright 2026 R5OS Contributors
 * SPDX-License-Identifier: MIT
 *
 * From R5 (github.com/r5-operating-system/r5os, ccc42c6860,
 * distro/bluetooth/server/le_parse.h).
 */
#ifndef _LE_ADVERTISING_H_
#define _LE_ADVERTISING_H_


/*!	What an LE device tells of itself while it advertises (Core Supplement,
	Part A, 1). Free of Haiku's classes, so that the host test of the LE code
	runs it too.
*/


#include <string.h>

#include <SupportDefs.h>


static const size_t kLENameMaximum = 64;

struct LEAdvertisingData {
	char	name[kLENameMaximum + 1];
		// may be empty
	bool	completeName;
	uint16	appearance;
		// 0 if not told
	bool	hidService;
	uint8	flags;
};

static const uint8 kLEFlagDiscoverable = 0x03;
	// limited or general: what a device sets when it wants to be found
static const uint8 kLEFlagNoClassic = 0x04;
	// BR/EDR Not Supported


/*!	Adds what the AD structures (length, type, data) of an advertisement or
	a scan response tell to \a info. A structure that runs past the data
	ends the walk; what came before stays.
*/
static inline void
LEParseAdvertisingData(const uint8* data, size_t size, LEAdvertisingData* info)
{
	size_t offset = 0;
	while (offset < size) {
		const uint8 length = data[offset];
		if (length == 0 || (size_t)length > size - offset - 1)
			break;
		const uint8 type = data[offset + 1];
		const uint8* value = data + offset + 2;
		const size_t valueLength = length - 1;

		switch (type) {
			case 0x08:	// Shortened Local Name
			case 0x09:	// Complete Local Name
			{
				if (type == 0x08 && info->completeName)
					break;
				size_t i = 0;
				for (; i < valueLength && i < kLENameMaximum && value[i] != 0;
						i++)
					info->name[i] = (char)value[i];
				info->name[i] = '\0';
				info->completeName = type == 0x09;
				break;
			}
			case 0x01:	// Flags
				if (valueLength >= 1)
					info->flags = value[0];
				break;
			case 0x19:	// Appearance
				if (valueLength >= 2)
					info->appearance = value[0] | (value[1] << 8);
				break;
			case 0x02:	// Incomplete List of 16-bit Service UUIDs
			case 0x03:	// Complete List of 16-bit Service UUIDs
				for (size_t i = 0; i + 1 < valueLength; i += 2) {
					if ((value[i] | (value[i + 1] << 8)) == 0x1812)
						info->hidService = true;
				}
				break;
		}
		offset += 1 + length;
	}
}


/*!	The class of device of an input device, from its appearance (Assigned
	Numbers, 2.6) or its HID service: major class peripheral, the minor
	class says which. 0 for a device that is none.
*/
static inline uint32
LEInputDeviceClass(const LEAdvertisingData& info)
{
	switch (info.appearance) {
		case 0x03c1:	return 0x000540;	// keyboard
		case 0x03c2:	return 0x000580;	// mouse
		case 0x03c3:	return 0x000504;	// joystick
		case 0x03c4:	return 0x000508;	// gamepad
		case 0x03c5:	return 0x000514;	// digitizer tablet
	}
	if ((info.appearance >> 6) == 0x0f || info.hidService)
		return 0x000500;
	return 0;
}


#endif	// _LE_ADVERTISING_H_
