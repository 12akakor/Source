/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT license.
 * SPDX-License-Identifier: MIT
 *
 * SVG image translator for Haiku
 */

#include "SVGTranslator.h"
#include "ConfigView.h"
#include "SVGCore.h"

#include <ByteOrder.h>
#include <Catalog.h>
#include <Errors.h>
#include <GraphicsDefs.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include <new>


#undef B_TRANSLATION_CONTEXT
#define B_TRANSLATION_CONTEXT "SVGTranslator"


static const translation_format sInputFormats[] = {
	{ SVG_IMAGE_FORMAT, B_TRANSLATOR_BITMAP, 0.8f, 0.8f,
		"image/svg+xml", "SVG image" }
};

static const translation_format sOutputFormats[] = {
	{ B_TRANSLATOR_BITMAP, B_TRANSLATOR_BITMAP, 1.0f, 1.0f,
		"image/x-be-bitmap", "Be Bitmap Format (SVGTranslator)" }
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

static const size_t kIdentifySize = 4096;


// Accepts an XML declaration, comments, and a DOCTYPE before the root, and
// requires the first element to be <svg>.
static bool
LooksLikeSVG(const uint8* data, size_t length)
{
	size_t i = 0;
	if (length >= 3 && data[0] == 0xef && data[1] == 0xbb && data[2] == 0xbf)
		i = 3;

	while (i < length) {
		while (i < length && (data[i] == ' ' || data[i] == '\t'
				|| data[i] == '\r' || data[i] == '\n')) {
			i++;
		}
		if (i >= length || data[i] != '<')
			return false;
		i++;
		if (i >= length)
			return false;

		if (data[i] == '?') {
			i++;
			while (i + 1 < length
				&& !(data[i] == '?' && data[i + 1] == '>')) {
				i++;
			}
			if (i + 1 >= length)
				return false;
			i += 2;
			continue;
		}

		if (data[i] == '!') {
			if (length - i >= 3 && data[i + 1] == '-'
				&& data[i + 2] == '-') {
				i += 3;
				while (i + 2 < length
					&& !(data[i] == '-' && data[i + 1] == '-'
						&& data[i + 2] == '>')) {
					i++;
				}
				if (i + 2 >= length)
					return false;
				i += 3;
				continue;
			}
			if (length - i >= 8
				&& strncasecmp(reinterpret_cast<const char*>(data + i + 1),
					"DOCTYPE", 7) == 0) {
				i += 8;
				int bracketDepth = 0;
				char quote = 0;
				bool closed = false;
				while (i < length) {
					char c = static_cast<char>(data[i++]);
					if (quote != 0) {
						if (c == quote)
							quote = 0;
					} else if (c == '"' || c == '\'') {
						quote = c;
					} else if (c == '[') {
						bracketDepth++;
					} else if (c == ']' && bracketDepth > 0) {
						bracketDepth--;
					} else if (c == '>' && bracketDepth == 0) {
						closed = true;
						break;
					}
				}
				if (!closed)
					return false;
				continue;
			}
			return false;
		}

		if (length - i >= 3 && data[i] == 's' && data[i + 1] == 'v'
			&& data[i + 2] == 'g') {
			size_t after = i + 3;
			if (after == length)
				return true;
			char c = static_cast<char>(data[after]);
			if (c == '>' || c == '/' || c == ' ' || c == '\t' || c == '\r'
				|| c == '\n') {
				return true;
			}
		}
		return false;
	}
	return false;
}


static status_t
WriteAll(BPositionIO* target, const void* data, size_t size)
{
	const uint8* bytes = static_cast<const uint8*>(data);
	while (size > 0) {
		ssize_t written = target->Write(bytes, size);
		if (written < 0)
			return static_cast<status_t>(written);
		if (written == 0)
			return B_IO_ERROR;
		bytes += written;
		size -= static_cast<size_t>(written);
	}
	return B_OK;
}


static status_t
WriteBitmap(const SVGCore::Image& image, bool headerOnly, bool dataOnly,
	BPositionIO* target)
{
	TranslatorBitmap header;
	header.magic = B_TRANSLATOR_BITMAP;
	header.bounds = BRect(0, 0, image.width - 1, image.height - 1);
	header.rowBytes = image.stride;
	header.colors = B_RGBA32;
	header.dataSize = image.stride * image.height;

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

	if (!dataOnly) {
		status_t status = WriteAll(target, &header, sizeof(header));
		if (status != B_OK)
			return status;
	}
	if (!headerOnly) {
		if (image.pixels == NULL)
			return B_ERROR;
		size_t size = static_cast<size_t>(image.stride) * image.height;
		return WriteAll(target, image.pixels, size);
	}
	return B_OK;
}


SVGTranslator::SVGTranslator()
	:
	BaseTranslator(B_TRANSLATE("SVG images"),
		B_TRANSLATE("SVG image translator"), SVG_TRANSLATOR_VERSION,
		sInputFormats, kNumInputFormats, sOutputFormats, kNumOutputFormats,
		"SVGTranslator_Settings", sDefaultSettings, kNumDefaultSettings,
		B_TRANSLATOR_BITMAP, SVG_IMAGE_FORMAT)
{
}


SVGTranslator::~SVGTranslator()
{
}


status_t
SVGTranslator::DerivedIdentify(BPositionIO* source,
	const translation_format* /*inFormat*/, BMessage* /*ioExtension*/,
	translator_info* info, uint32 outType)
{
	if (source == NULL || info == NULL)
		return B_BAD_VALUE;
	if (outType != 0 && outType != B_TRANSLATOR_BITMAP)
		return B_NO_TRANSLATOR;

	uint8 buffer[kIdentifySize];
	ssize_t length = source->ReadAt(source->Position(), buffer,
		sizeof(buffer));
	if (length <= 0 || !LooksLikeSVG(buffer, static_cast<size_t>(length)))
		return B_NO_TRANSLATOR;

	info->type = sInputFormats[0].type;
	info->group = sInputFormats[0].group;
	info->quality = sInputFormats[0].quality;
	info->capability = sInputFormats[0].capability;
	strlcpy(info->name, sInputFormats[0].name, sizeof(info->name));
	strlcpy(info->MIME, sInputFormats[0].MIME, sizeof(info->MIME));
	return B_OK;
}


status_t
SVGTranslator::DerivedTranslate(BPositionIO* source,
	const translator_info* /*info*/, BMessage* ioExtension, uint32 outType,
	BPositionIO* target, int32 baseType)
{
	if (source == NULL || target == NULL)
		return B_BAD_VALUE;
	if (outType == 0)
		outType = B_TRANSLATOR_BITMAP;
	if (outType != B_TRANSLATOR_BITMAP || baseType != 0)
		return B_NO_TRANSLATOR;

	off_t start = source->Position();
	if (start < 0)
		return static_cast<status_t>(start);
	off_t end = source->Seek(0, SEEK_END);
	if (end < start) {
		source->Seek(start, SEEK_SET);
		return B_ERROR;
	}
	uint64_t fileSize = static_cast<uint64_t>(end - start);
	if (fileSize == 0 || fileSize > SVGCore::kMaxInputSize) {
		source->Seek(start, SEEK_SET);
		return fileSize > SVGCore::kMaxInputSize ? B_FILE_TOO_LARGE : B_ERROR;
	}
	if (source->Seek(start, SEEK_SET) != start)
		return B_ERROR;

	size_t size = static_cast<size_t>(fileSize);
	uint8* input = static_cast<uint8*>(malloc(size));
	if (input == NULL)
		return B_NO_MEMORY;
	size_t total = 0;
	while (total < size) {
		ssize_t read = source->Read(input + total, size - total);
		if (read < 0) {
			free(input);
			return static_cast<status_t>(read);
		}
		if (read == 0)
			break;
		total += static_cast<size_t>(read);
	}
	if (total != size) {
		free(input);
		return B_ERROR;
	}

	bool headerOnly = false;
	bool dataOnly = false;
	if (ioExtension != NULL) {
		ioExtension->FindBool(B_TRANSLATOR_EXT_HEADER_ONLY, &headerOnly);
		ioExtension->FindBool(B_TRANSLATOR_EXT_DATA_ONLY, &dataOnly);
	}

	SVGCore::Image image;
	SVGCore::Status status = SVGCore::Render(input, size, &image, headerOnly);
	free(input);
	if (status != SVGCore::kOk)
		return status == SVGCore::kOutOfMemory ? B_NO_MEMORY : B_ERROR;

	return WriteBitmap(image, headerOnly, dataOnly, target);
}


BView*
SVGTranslator::NewConfigView(TranslatorSettings* settings)
{
	if (settings != NULL)
		settings->Release();
	return new (std::nothrow) ConfigView();
}


BTranslator*
make_nth_translator(int32 n, image_id /*you*/, uint32 /*flags*/, ...)
{
	if (n != 0)
		return NULL;
	return new (std::nothrow) SVGTranslator();
}
