/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT license.
 * SPDX-License-Identifier: MIT
 */

#include <Bitmap.h>
#include <BitmapStream.h>
#include <DataIO.h>
#include <Message.h>
#include <TranslatorFormats.h>
#include <TranslatorRoster.h>

#include "jxl/color_encoding.h"
#include "jxl/encode.h"
#include "jxl/types.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>


#define QOI_FORMAT 'qoif'
#define JXL_FORMAT 'jxl '


static int sFailures = 0;


static void
check(bool condition, const char* description)
{
	printf("  %-54s %s\n", description, condition ? "PASS" : "FAIL");
	if (!condition)
		sFailures++;
}


static bool
write_file(const char* path, const uint8* data, size_t size)
{
	FILE* file = fopen(path, "wb");
	if (file == NULL)
		return false;
	bool ok = fwrite(data, 1, size, file) == size;
	fclose(file);
	return ok;
}


static void
make_qoi_samples()
{
	static const uint8 kGood[] = {
		'q','o','i','f', 0,0,0,1, 0,0,0,1, 4, 0,
		0xfe, 0xff, 0, 0, 0xff,
		0,0,0,0,0,0,1
	};
	static const uint8 kTruncated[] = { 'q','o','i','f', 0,0,0,1 };

	write_file("/boot/home/tests/translator-samples/good.qoi",
		kGood, sizeof(kGood));
	write_file("/boot/home/tests/translator-samples/bad.qoi",
		kTruncated, sizeof(kTruncated));
}


static bool
make_jxl_sample()
{
	JxlEncoder* encoder = JxlEncoderCreate(NULL);
	if (encoder == NULL)
		return false;
	JxlEncoderOptions* options = JxlEncoderOptionsCreate(encoder, NULL);
	if (options == NULL) {
		JxlEncoderDestroy(encoder);
		return false;
	}
	JxlEncoderOptionsSetLossless(options, JXL_TRUE);

	JxlBasicInfo info;
	JxlEncoderInitBasicInfo(&info);
	info.xsize = 1;
	info.ysize = 1;
	info.num_extra_channels = 1;
	info.alpha_bits = 8;
	JxlColorEncoding color;
	JxlColorEncodingSetToSRGB(&color, JXL_FALSE);
	if (JxlEncoderSetColorEncoding(encoder, &color) != JXL_ENC_SUCCESS
		|| JxlEncoderSetBasicInfo(encoder, &info) != JXL_ENC_SUCCESS) {
		JxlEncoderDestroy(encoder);
		return false;
	}

	const uint8 pixel[4] = { 255, 0, 0, 255 };
	JxlPixelFormat format;
	format.num_channels = 4;
	format.data_type = JXL_TYPE_UINT8;
	format.endianness = JXL_NATIVE_ENDIAN;
	format.align = 0;
	if (JxlEncoderAddImageFrame(options, &format, pixel, sizeof(pixel))
			!= JXL_ENC_SUCCESS) {
		JxlEncoderDestroy(encoder);
		return false;
	}
	JxlEncoderCloseInput(encoder);

	size_t capacity = 1024;
	uint8* output = (uint8*)malloc(capacity);
	if (output == NULL) {
		JxlEncoderDestroy(encoder);
		return false;
	}
	uint8* next = output;
	size_t available = capacity;
	bool ok = false;
	for (;;) {
		JxlEncoderStatus status = JxlEncoderProcessOutput(encoder, &next,
			&available);
		if (status == JXL_ENC_SUCCESS) {
			ok = write_file("/boot/home/tests/translator-samples/good.jxl",
				output, next - output);
			break;
		}
		if (status != JXL_ENC_NEED_MORE_OUTPUT)
			break;
		size_t used = next - output;
		uint8* bigger = (uint8*)realloc(output, capacity * 2);
		if (bigger == NULL)
			break;
		output = bigger;
		next = output + used;
		available = capacity - used;
		capacity *= 2;
	}
	free(output);
	JxlEncoderDestroy(encoder);
	return ok;
}


static status_t
translate_to_bitmap(BPositionIO* source, const translator_info* info,
	BBitmap** _bitmap)
{
	BBitmapStream stream;
	status_t status = BTranslatorRoster::Default()->Translate(source, info,
		NULL, &stream, B_TRANSLATOR_BITMAP);
	if (status != B_OK)
		return status;
	return stream.DetachBitmap(_bitmap);
}


static void
test_case(BMemoryIO* source, uint32 expectedType, const char* description,
	bool expectDecode = true)
{
	BTranslatorRoster* roster = BTranslatorRoster::Default();
	translator_info info;
	memset(&info, 0, sizeof(info));
	status_t identified = roster->Identify(source, NULL, &info);

	bool identifyOk = identified == B_OK
		&& (expectedType == 0 || info.type == expectedType);
	check(identifyOk, description);
	if (!identifyOk)
		return;

	source->Seek(0, SEEK_SET);
	BBitmap* bitmap = NULL;
	status_t result = translate_to_bitmap(source, &info, &bitmap);
	bool decodeOk = result == B_OK && bitmap != NULL && bitmap->IsValid();
	check(decodeOk == expectDecode, expectDecode
		? "  decode to BBitmap" : "  bad file rejected without crash");
	delete bitmap;
}


static void
test_roundtrip(uint32 format, const char* description)
{
	BTranslatorRoster* roster = BTranslatorRoster::Default();
	BBitmap sourceBitmap(BRect(0, 0, 3, 3), B_RGBA32);
	if (!sourceBitmap.IsValid()) {
		check(false, description);
		return;
	}
	memset(sourceBitmap.Bits(), 0x80, sourceBitmap.BitsLength());

	BBitmapStream sourceStream(&sourceBitmap);
	BMallocIO encoded;
	status_t status = roster->Translate(&sourceStream, NULL, NULL, &encoded,
		format);
	check(status == B_OK && encoded.BufferLength() > 0, description);
	if (status != B_OK || encoded.BufferLength() == 0)
		return;

	encoded.Seek(0, SEEK_SET);
	translator_info info;
	memset(&info, 0, sizeof(info));
	check(roster->Identify(&encoded, NULL, &info) == B_OK
		&& info.type == format, "  identify the encoded file");

	encoded.Seek(0, SEEK_SET);
	BBitmap* decoded = NULL;
	status = translate_to_bitmap(&encoded, &info, &decoded);
	check(status == B_OK && decoded != NULL
		&& decoded->Bounds() == sourceBitmap.Bounds(),
		"  decode the encoded file");
	delete decoded;
}


int
main()
{
	puts("translator_format_test: QOI and JPEG XL");

	BTranslatorRoster* roster = BTranslatorRoster::Default();
	check(roster != NULL, "translator roster");
	if (roster == NULL)
		return 1;

	if (mkdir("/boot/home/tests/translator-samples", 0755) != 0
		&& errno != EEXIST) {
		printf("  cannot create sample directory: %s\n", strerror(errno));
	}

	make_qoi_samples();
	check(make_jxl_sample(), "generate sample files");

	static const uint8 kGoodQoi[] = {
		'q','o','i','f', 0,0,0,1, 0,0,0,1, 4, 0,
		0xfe, 0xff, 0, 0, 0xff, 0,0,0,0,0,0,1
	};
	static const uint8 kBadQoi[] = { 'q','o','i','f', 0,0,0,1 };
	static const uint8 kGarbage[] = "this is not an image at all";

	puts("QOI:");
	BMemoryIO goodQoi(kGoodQoi, sizeof(kGoodQoi));
	test_case(&goodQoi, QOI_FORMAT, "identify and decode a good QOI");
	BMemoryIO badQoi(kBadQoi, sizeof(kBadQoi));
	test_case(&badQoi, QOI_FORMAT, "truncated QOI does not crash", false);
	BMemoryIO garbage(kGarbage, strlen((const char*)kGarbage));
	test_case(&garbage, 0, "garbage is not identified as QOI");

	puts("JPEG XL:");
	FILE* sample = fopen("/boot/home/tests/translator-samples/good.jxl", "rb");
	if (sample != NULL) {
		fseek(sample, 0, SEEK_END);
		long size = ftell(sample);
		fseek(sample, 0, SEEK_SET);
		uint8* data = (uint8*)malloc(size);
		if (data != NULL && fread(data, 1, size, sample) == (size_t)size) {
			BMemoryIO goodJxl(data, size);
			test_case(&goodJxl, JXL_FORMAT,
				"identify and decode a good JPEG XL");
			BMemoryIO shortJxl(data, 8);
			test_case(&shortJxl, JXL_FORMAT,
				"truncated JPEG XL does not crash", false);
			free(data);
		} else {
			check(false, "read the generated JPEG XL sample");
			free(data);
		}
		fclose(sample);
	} else {
		check(false, "open the generated JPEG XL sample");
	}

	puts("Roundtrips:");
	test_roundtrip(QOI_FORMAT, "bitmap -> QOI -> bitmap");
	test_roundtrip(JXL_FORMAT, "bitmap -> JPEG XL -> bitmap");

	printf("translator_format_test: %s (%d failure(s))\n",
		sFailures == 0 ? "PASS" : "FAIL", sFailures);
	return sFailures == 0 ? 0 : 1;
}
