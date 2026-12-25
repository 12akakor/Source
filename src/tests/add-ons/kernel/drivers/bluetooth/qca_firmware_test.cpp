/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


// Tests of what h4qca does to its firmware files, on files put together here:
// run on the build host, it needs no controller.


#include <stdio.h>
#include <string.h>

#include "qca_firmware.h"


static int sFailures = 0;

#define CHECK(condition) \
	do { \
		if (!(condition)) { \
			printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition); \
			sFailures++; \
		} \
	} while (0)


static void
test_patch()
{
	uint8 patch[4 + 24 + 8] = { 1, 24 + 8 };
	bool acknowledged;
	CHECK(qca_check_patch(patch, sizeof(patch), &acknowledged) == B_OK
		&& acknowledged);
	patch[14] = 3;
	CHECK(qca_check_patch(patch, sizeof(patch), &acknowledged) == B_OK
		&& !acknowledged);
	patch[14] = 1;
	CHECK(qca_check_patch(patch, sizeof(patch), &acknowledged)
		== B_NOT_SUPPORTED);

	patch[14] = 3;
	for (size_t size = 0; size < sizeof(patch); size++) {
		CHECK(qca_check_patch(patch, size, &acknowledged) == B_BAD_DATA);
		// also with a length that fits
		uint8 shorter[sizeof(patch)];
		memcpy(shorter, patch, sizeof(patch));
		shorter[1] = size >= 4 ? size - 4 : 0;
		CHECK((qca_check_patch(shorter, size, &acknowledged) == B_OK)
			== (size >= 4 + 24));
	}
}


static void
test_nvm()
{
	static const uint8 kNvm[] = {
		2, 45, 0, 0,
		6, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff,
		17, 0, 4, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x82, 0x01, 0x0e, 0x08,
		27, 0, 4, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x01, 0xff, 0xff, 0xff
	};
	uint8 expected[sizeof(kNvm)];
	memcpy(expected, kNvm, sizeof(kNvm));
	expected[33 - 4] = 0x02;
	expected[33 - 2] = 0x0d;
	expected[33 + 12] = 0x00;

	uint8 nvm[sizeof(kNvm)];
	memcpy(nvm, kNvm, sizeof(kNvm));
	CHECK(qca_prepare_nvm(nvm, sizeof(nvm), 0x0d) == B_OK);
	CHECK(memcmp(nvm, expected, sizeof(nvm)) == 0);

	// a tag that is cut off, with a length of the file that fits
	for (size_t size = 0; size < sizeof(kNvm); size++) {
		memcpy(nvm, kNvm, sizeof(kNvm));
		nvm[1] = size >= 4 ? size - 4 : 0;
		// what is left is whole after tag 17 only
		CHECK((qca_prepare_nvm(nvm, size, 0x0d) == B_OK) == (size == 33));
		CHECK(memcmp(nvm + size, kNvm + size, sizeof(kNvm) - size) == 0
			|| size < 4);
	}
}


int
main()
{
	test_patch();
	test_nvm();
	if (sFailures == 0)
		printf("all checks passed\n");
	return sFailures == 0 ? 0 : 1;
}
