/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	The two files a Qualcomm Atheros "Rome" controller is loaded with: the
	patch of its ROM code, and its settings (NVM), a list of tags. Both start
	with a type and a 24 bit length.

	The formats are documented by the structures in Qualcomm's hw_rome.h, in
	Android's hardware/qcom/bt (libbt-vendor, Apache-2.0). What the bytes of
	tags 17 and 27 mean is known from Linux' btqca.c. No code is from there.
*/


#include "qca_firmware.h"


#define TLV_TYPE_PATCH			1
#define TLV_TYPE_NVM			2
#define TLV_HEADER_SIZE			4

#define PATCH_HEADER_SIZE		24
#define PATCH_DOWNLOAD_CONFIG	(TLV_HEADER_SIZE + 10)
#define  ACKNOWLEDGE_ALL		0
#define  ACKNOWLEDGE_LAST		3

#define NVM_TAG_HEADER_SIZE		12
#define NVM_TAG_HCI				17
#define  HCI_IN_BAND_SLEEP		0x80	// byte 0
#define  HCI_RATE				2		// byte with the rate of the UART
#define NVM_TAG_DEEP_SLEEP		27
#define  DEEP_SLEEP_ENABLE		0x01	// byte 0


static bool
is_tlv(const uint8* data, size_t size, uint8 type)
{
	return size > TLV_HEADER_SIZE && data[0] == type
		&& (size_t)(data[1] | data[2] << 8 | data[3] << 16)
			== size - TLV_HEADER_SIZE;
}


/*!	Checks the patch file. \a _acknowledged is set to whether the controller
	acknowledges every piece of it, or only the last one.
*/
status_t
qca_check_patch(const uint8* data, size_t size, bool* _acknowledged)
{
	if (!is_tlv(data, size, TLV_TYPE_PATCH)
		|| size < TLV_HEADER_SIZE + PATCH_HEADER_SIZE) {
		return B_BAD_DATA;
	}

	uint8 config = data[PATCH_DOWNLOAD_CONFIG];
	if (config != ACKNOWLEDGE_ALL && config != ACKNOWLEDGE_LAST)
		return B_NOT_SUPPORTED;
	*_acknowledged = config == ACKNOWLEDGE_ALL;
	return B_OK;
}


/*!	Checks the settings file, and changes it to what the driver does: the
	UART's speed, and no sleep modes. Asleep, the controller would want to be
	woken with bytes outside of the H4 protocol before it takes a packet.
*/
status_t
qca_prepare_nvm(uint8* data, size_t size, uint8 rateCode)
{
	if (!is_tlv(data, size, TLV_TYPE_NVM))
		return B_BAD_DATA;

	bool rateSet = false;
	size_t offset = TLV_HEADER_SIZE;
	while (offset < size) {
		if (size - offset < NVM_TAG_HEADER_SIZE)
			return B_BAD_DATA;
		uint16 tag = data[offset] | data[offset + 1] << 8;
		size_t length = data[offset + 2] | data[offset + 3] << 8;
		offset += NVM_TAG_HEADER_SIZE;
		if (size - offset < length)
			return B_BAD_DATA;

		if (tag == NVM_TAG_HCI && length > HCI_RATE) {
			data[offset] &= ~HCI_IN_BAND_SLEEP;
			data[offset + HCI_RATE] = rateCode;
			rateSet = true;
		} else if (tag == NVM_TAG_DEEP_SLEEP && length > 0)
			data[offset] &= ~DEEP_SLEEP_ENABLE;
		offset += length;
	}
	return rateSet ? B_OK : B_BAD_DATA;
}
