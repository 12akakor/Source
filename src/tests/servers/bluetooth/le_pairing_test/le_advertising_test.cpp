/*
 * Copyright 2026, The RenkuOS authors.
 * SPDX-License-Identifier: MIT
 */


/*!	What the server takes from the advertisements of LE devices. They come
	from anybody near: each case is a heap copy of the exact size, so that
	ASan sees a read past the end.
*/


#include <stdio.h>

#include <vector>

#include "LEAdvertising.h"


static int sFailures = 0;


static LEAdvertisingData
parse(const std::vector<uint8>& data)
{
	LEAdvertisingData info;
	memset(&info, 0, sizeof(info));
	LEParseAdvertisingData(data.data(), data.size(), &info);
	return info;
}


static void
check(const char* what, bool ok)
{
	if (!ok)
		sFailures++;
	printf("%s: %s\n", ok ? "pass" : "FAIL", what);
}


int
main()
{
	LEAdvertisingData info = parse({ 2, 0x01, 0x06, 3, 0x03, 0x12, 0x18,
		3, 0x19, 0xc1, 0x03, 4, 0x09, 'K', 'e', 'y' });
	check("a keyboard", strcmp(info.name, "Key") == 0 && info.completeName
		&& info.hidService && info.flags == 0x06
		&& LEInputDeviceClass(info) == 0x540);

	info = parse({ 3, 0x03, 0x12, 0x18 });
	check("an HID service only", LEInputDeviceClass(info) == 0x500);

	info = parse({ 3, 0x03, 0x0f, 0x18, 3, 0x19, 0x40, 0x00 });
	check("a phone", LEInputDeviceClass(info) == 0);

	info = parse({ 4, 0x09, 'A', 'b', 'c', 2, 0x08, 'A' });
	check("a short name after the complete one",
		strcmp(info.name, "Abc") == 0);

	std::vector<uint8> longName(256, 'x');
	longName[0] = 255;
	longName[1] = 0x09;
	check("a long name is cut", strlen(parse(longName).name) == kLENameMaximum);

	info = parse({ 2, 0x01, 0x06, 9, 0x09, 'A' });
	check("a structure past the end", info.flags == 0x06
		&& info.name[0] == '\0');

	// lengths too short for their type, and none at all
	info = parse({ 1, 0x01, 2, 0x19, 0xc1, 2, 0x03, 0x12, 1, 0x09, 0, 7 });
	check("empty structures", LEInputDeviceClass(info) == 0
		&& info.flags == 0);
	parse({});
	parse({ 5 });

	printf(sFailures == 0 ? "all passed\n" : "%d failed\n", sFailures);
	return sFailures == 0 ? 0 : 1;
}
