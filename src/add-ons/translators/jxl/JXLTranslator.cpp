/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT license.
 * SPDX-License-Identifier: MIT
 *
 * JPEG XL image translator for Haiku
 */

#include "JXLTranslator.h"
#include "ConfigView.h"

#include <Bitmap.h>
#include <Catalog.h>
#include <DataIO.h>
#include <string.h>

#include "jxl/codestream_header.h"
#include "jxl/color_encoding.h"
#include "jxl/decode.h"
#include "jxl/encode.h"
#include "jxl/types.h"

#include <new>


#undef B_TRANSLATION_CONTEXT
#define B_TRANSLATION_CONTEXT "JXLTranslator"


static const translation_format sInputFormats[] = {
	{ JXL_IMAGE_FORMAT, B_TRANSLATOR_BITMAP, 1, 1,
		"image/jxl", "JPEG XL" },
	{ B_TRANSLATOR_BITMAP, B_TRANSLATOR_BITMAP, 1, 1,
		"image/x-be-bitmap", "Be Bitmap Format (JXLTranslator)" }
};

static const translation_format sOutputFormats[] = {
	{ B_TRANSLATOR_BITMAP, B_TRANSLATOR_BITMAP, 1, 1,
		"image/x-be-bitmap", "Be Bitmap Format (JXLTranslator)" },
	{ JXL_IMAGE_FORMAT, B_TRANSLATOR_BITMAP, 1, 1,
		"image/jxl", "JPEG XL image" }
};

static const TranSetting sDefaultSettings[] = {
	{ B_TRANSLATOR_EXT_HEADER_ONLY, TRAN_SETTING_BOOL, false },
	{ B_TRANSLATOR_EXT_DATA_ONLY, TRAN_SETTING_BOOL, false }
};

static const uint32 kNumInputFormats
	= sizeof(sInputFormats) / sizeof(translation_format);
static const uint32 kNumOutputFormats
	= sizeof(sOutputFormats) / sizeof(translation_format);
static const uint32 kNumDefaultSettings
	= sizeof(sDefaultSettings) / sizeof(TranSetting);


JXLTranslator::JXLTranslator()
	: BaseTranslator(B_TRANSLATE("JPEG XL images"),
		B_TRANSLATE("JPEG XL image translator"), JXL_TRANSLATOR_VERSION,
		sInputFormats, kNumInputFormats, sOutputFormats, kNumOutputFormats,
		"JXLTranslator_Settings", sDefaultSettings, kNumDefaultSettings,
		B_TRANSLATOR_BITMAP, JXL_IMAGE_FORMAT)
{
}


JXLTranslator::~JXLTranslator()
{
}


status_t
JXLTranslator::DerivedIdentify(BPositionIO* source,
	const translation_format* inFormat, BMessage* /*ioExtension*/,
	translator_info* info, uint32 outType)
{
	if (outType != 0 && outType != B_TRANSLATOR_BITMAP
		&& outType != JXL_IMAGE_FORMAT) {
		return B_NO_TRANSLATOR;
	}

	uint8 header[16];
	if (source->ReadAt(0, header, sizeof(header))
			!= (ssize_t)sizeof(header)) {
		return B_NO_TRANSLATOR;
	}

	bool codestream = header[0] == 0xff && header[1] == 0x0a;
	bool container = memcmp(header + 4, "jxl ", 4) == 0
		|| memcmp(header, "\0\0\0\014JXL \r\n\207\n", 12) == 0;
	if (!codestream && !container)
		return B_NO_TRANSLATOR;

	inFormat = &sInputFormats[0];
	info->type = inFormat->type;
	info->group = inFormat->group;
	info->quality = inFormat->quality;
	info->capability = inFormat->capability;
	strlcpy(info->name, inFormat->name, sizeof(info->name));
	strlcpy(info->MIME, inFormat->MIME, sizeof(info->MIME));
	return B_OK;
}


static status_t
write_bitmap(BBitmap* bitmap, BPositionIO* target)
{
	TranslatorBitmap header;
	header.magic = B_TRANSLATOR_BITMAP;
	header.bounds = bitmap->Bounds();
	header.rowBytes = bitmap->BytesPerRow();
	header.colors = B_RGBA32;
	header.dataSize = bitmap->BitsLength();

	swap_data(B_UINT32_TYPE, &header.magic, sizeof(uint32),
		B_SWAP_HOST_TO_BENDIAN);
	swap_data(B_RECT_TYPE, &header.bounds, sizeof(BRect),
		B_SWAP_HOST_TO_BENDIAN);
	swap_data(B_UINT32_TYPE, &header.rowBytes, sizeof(uint32),
		B_SWAP_HOST_TO_BENDIAN);
	swap_data(B_UINT32_TYPE, &header.colors, sizeof(color_space),
		B_SWAP_HOST_TO_BENDIAN);
	swap_data(B_UINT32_TYPE, &header.dataSize, sizeof(uint32),
		B_SWAP_HOST_TO_BENDIAN);

	if (target->Write(&header, sizeof(header)) != (ssize_t)sizeof(header))
		return B_ERROR;
	if (target->Write(bitmap->Bits(), bitmap->BitsLength())
			!= (ssize_t)bitmap->BitsLength()) {
		return B_ERROR;
	}
	return B_OK;
}


static status_t
decode_jxl(const uint8* data, size_t size, BBitmap** _bitmap)
{
	JxlDecoder* decoder = JxlDecoderCreate(NULL);
	if (decoder == NULL)
		return B_NO_MEMORY;

	JxlDecoderSubscribeEvents(decoder, JXL_DEC_BASIC_INFO
		| JXL_DEC_COLOR_ENCODING | JXL_DEC_FULL_IMAGE);
	JxlDecoderSetInput(decoder, data, size);

	JxlBasicInfo basicInfo;
	memset(&basicInfo, 0, sizeof(basicInfo));

	JxlPixelFormat format;
	format.data_type = JXL_TYPE_UINT8;
	format.endianness = JXL_NATIVE_ENDIAN;
	format.align = 0;
	format.num_channels = 0;

	uint8* pixels = NULL;
	size_t pixelsSize = 0;
	status_t result = B_ERROR;

	for (;;) {
		JxlDecoderStatus status = JxlDecoderProcessInput(decoder);
		if (status == JXL_DEC_BASIC_INFO) {
			if (JxlDecoderGetBasicInfo(decoder, &basicInfo) != JXL_DEC_SUCCESS)
				break;
			if (basicInfo.xsize == 0 || basicInfo.ysize == 0
				|| basicInfo.xsize > 0x7fffffff
				|| basicInfo.ysize > 0x7fffffff
				|| basicInfo.have_animation
				|| (basicInfo.num_color_channels != 1
					&& basicInfo.num_color_channels != 3)) {
				break;
			}
			format.num_channels = basicInfo.num_color_channels
				+ (basicInfo.alpha_bits != 0 ? 1 : 0);
		} else if (status == JXL_DEC_NEED_IMAGE_OUT_BUFFER) {
			if (format.num_channels == 0
				|| JxlDecoderImageOutBufferSize(decoder, &format, &pixelsSize)
					!= JXL_DEC_SUCCESS) {
				break;
			}
			if (pixelsSize != (size_t)basicInfo.xsize * basicInfo.ysize
					* format.num_channels) {
				break;
			}
			pixels = (uint8*)malloc(pixelsSize);
			if (pixels == NULL) {
				result = B_NO_MEMORY;
				break;
			}
			if (JxlDecoderSetImageOutBuffer(decoder, &format, pixels,
					pixelsSize) != JXL_DEC_SUCCESS) {
				break;
			}
		} else if (status == JXL_DEC_FULL_IMAGE) {
			if (pixels == NULL)
				break;
			BBitmap* bitmap = new BBitmap(BRect(0, 0,
				(int32)basicInfo.xsize - 1, (int32)basicInfo.ysize - 1),
				B_RGBA32);
			if (!bitmap->IsValid()) {
				delete bitmap;
				break;
			}

			for (uint32_t y = 0; y < basicInfo.ysize; y++) {
				uint8* row = (uint8*)bitmap->Bits() + y * bitmap->BytesPerRow();
				const uint8* src = pixels
					+ y * (size_t)basicInfo.xsize * format.num_channels;
				for (uint32_t x = 0; x < basicInfo.xsize; x++) {
					uint8 r, g, b, a;
					if (basicInfo.num_color_channels == 1) {
						r = g = b = src[x * format.num_channels];
						a = format.num_channels == 2
							? src[x * 2 + 1] : 255;
					} else {
						r = src[x * format.num_channels];
						g = src[x * format.num_channels + 1];
						b = src[x * format.num_channels + 2];
						a = format.num_channels == 4
							? src[x * 4 + 3] : 255;
					}
					row[x * 4 + 0] = b;
					row[x * 4 + 1] = g;
					row[x * 4 + 2] = r;
					row[x * 4 + 3] = a;
				}
			}
			*_bitmap = bitmap;
			result = B_OK;
			break;
		} else if (status == JXL_DEC_ERROR
			|| status == JXL_DEC_NEED_MORE_INPUT) {
			break;
		}
	}

	free(pixels);
	JxlDecoderDestroy(decoder);
	return result;
}


static status_t
encode_jxl(const BBitmap* bitmap, BPositionIO* target)
{
	JxlEncoder* encoder = JxlEncoderCreate(NULL);
	if (encoder == NULL)
		return B_NO_MEMORY;
	JxlEncoderOptions* options = JxlEncoderOptionsCreate(encoder, NULL);
	if (options == NULL) {
		JxlEncoderDestroy(encoder);
		return B_NO_MEMORY;
	}
	JxlEncoderOptionsSetLossless(options, JXL_TRUE);

	JxlBasicInfo info;
	JxlEncoderInitBasicInfo(&info);
	info.xsize = bitmap->Bounds().IntegerWidth() + 1;
	info.ysize = bitmap->Bounds().IntegerHeight() + 1;
	info.num_extra_channels = 1;
	info.alpha_bits = 8;
	info.alpha_exponent_bits = 0;

	JxlColorEncoding color;
	JxlColorEncodingSetToSRGB(&color, JXL_FALSE);
	if (JxlEncoderSetColorEncoding(encoder, &color) != JXL_ENC_SUCCESS
		|| JxlEncoderSetBasicInfo(encoder, &info) != JXL_ENC_SUCCESS) {
		JxlEncoderDestroy(encoder);
		return B_ERROR;
	}

	size_t pixelsSize = (size_t)info.xsize * info.ysize * 4;
	uint8* pixels = (uint8*)malloc(pixelsSize);
	if (pixels == NULL) {
		JxlEncoderDestroy(encoder);
		return B_NO_MEMORY;
	}
	for (uint32_t y = 0; y < info.ysize; y++) {
		const uint8* row = (const uint8*)bitmap->Bits()
			+ y * bitmap->BytesPerRow();
		uint8* dst = pixels + y * (size_t)info.xsize * 4;
		for (uint32_t x = 0; x < info.xsize; x++) {
			dst[x * 4 + 0] = row[x * 4 + 2];
			dst[x * 4 + 1] = row[x * 4 + 1];
			dst[x * 4 + 2] = row[x * 4 + 0];
			dst[x * 4 + 3] = row[x * 4 + 3];
		}
	}

	JxlPixelFormat format;
	format.num_channels = 4;
	format.data_type = JXL_TYPE_UINT8;
	format.endianness = JXL_NATIVE_ENDIAN;
	format.align = 0;

	status_t result = B_ERROR;
	if (JxlEncoderAddImageFrame(options, &format, pixels, pixelsSize)
			== JXL_ENC_SUCCESS) {
		JxlEncoderCloseInput(encoder);

		size_t capacity = 4096;
		size_t used = 0;
		uint8* output = (uint8*)malloc(capacity);
		if (output != NULL) {
			uint8* next = output;
			size_t available = capacity;
			for (;;) {
				JxlEncoderStatus status = JxlEncoderProcessOutput(encoder,
					&next, &available);
				if (status == JXL_ENC_SUCCESS) {
					used = next - output;
					result = target->Write(output, used) == (ssize_t)used
						? B_OK : B_ERROR;
					break;
				}
				if (status != JXL_ENC_NEED_MORE_OUTPUT)
					break;
				used = next - output;
				size_t grow = capacity;
				uint8* bigger = (uint8*)realloc(output, capacity + grow);
				if (bigger == NULL)
					break;
				output = bigger;
				capacity += grow;
				next = output + used;
				available = capacity - used;
			}
			free(output);
		} else {
			result = B_NO_MEMORY;
		}
	}

	free(pixels);
	JxlEncoderDestroy(encoder);
	return result;
}


status_t
JXLTranslator::DerivedTranslate(BPositionIO* source,
	const translator_info* info, BMessage* /*ioExtension*/, uint32 outType,
	BPositionIO* target, int32 /*baseType*/)
{
	if (outType == 0)
		outType = B_TRANSLATOR_BITMAP;

	if (info->type == JXL_IMAGE_FORMAT && outType == B_TRANSLATOR_BITMAP) {
		off_t fileSize = source->Seek(0, SEEK_END);
		if (fileSize < 2 || fileSize > 0x10000000LL)
			return B_ERROR;
		source->Seek(0, SEEK_SET);
		uint8* buffer = new (std::nothrow) uint8[fileSize];
		if (buffer == NULL)
			return B_NO_MEMORY;
		if (source->Read(buffer, fileSize) != fileSize) {
			delete[] buffer;
			return B_ERROR;
		}

		BBitmap* bitmap = NULL;
		status_t result = decode_jxl(buffer, (size_t)fileSize, &bitmap);
		delete[] buffer;
		if (result != B_OK)
			return result;
		result = write_bitmap(bitmap, target);
		delete bitmap;
		return result;
	}

	if (info->type == B_TRANSLATOR_BITMAP && outType == JXL_IMAGE_FORMAT) {
		TranslatorBitmap header;
		if (source->Read(&header, sizeof(header)) != (ssize_t)sizeof(header))
			return B_ERROR;
		swap_data(B_UINT32_TYPE, &header.magic, sizeof(uint32),
			B_SWAP_BENDIAN_TO_HOST);
		swap_data(B_RECT_TYPE, &header.bounds, sizeof(BRect),
			B_SWAP_BENDIAN_TO_HOST);
		swap_data(B_UINT32_TYPE, &header.rowBytes, sizeof(uint32),
			B_SWAP_BENDIAN_TO_HOST);
		swap_data(B_UINT32_TYPE, &header.colors, sizeof(color_space),
			B_SWAP_BENDIAN_TO_HOST);
		swap_data(B_UINT32_TYPE, &header.dataSize, sizeof(uint32),
			B_SWAP_BENDIAN_TO_HOST);

		if (header.magic != B_TRANSLATOR_BITMAP)
			return B_NO_TRANSLATOR;
		if (header.colors != B_RGBA32 || header.rowBytes == 0)
			return B_ERROR;
		int32 width = header.bounds.IntegerWidth() + 1;
		int32 height = header.bounds.IntegerHeight() + 1;
		if (width <= 0 || height <= 0
			|| header.rowBytes < (uint32)width * 4
			|| header.dataSize < header.rowBytes * (uint32)height) {
			return B_ERROR;
		}

		BBitmap bitmap(BRect(0, 0, width - 1, height - 1), B_RGBA32);
		if (!bitmap.IsValid())
			return B_ERROR;
		if (source->Read(bitmap.Bits(), bitmap.BitsLength())
				!= (ssize_t)bitmap.BitsLength()) {
			return B_ERROR;
		}
		return encode_jxl(&bitmap, target);
	}

	return B_NO_TRANSLATOR;
}


BView*
JXLTranslator::NewConfigView(TranslatorSettings* /*settings*/)
{
	return new ConfigView();
}


BTranslator*
make_nth_translator(int32 n, image_id /*you*/, uint32 /*flags*/, ...)
{
	if (n != 0)
		return NULL;
	return new JXLTranslator();
}
