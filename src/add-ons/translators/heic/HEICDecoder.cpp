/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 *
 * Decoding of HEIC images (reading only): the container is read by
 * HEIFReader, the HEVC pictures are decoded by libavcodec and converted to
 * B_RGBA32 by libswscale.
 */

#include "HEICDecoder.h"
#include "HEIFReader.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include <new>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/frame.h>
#include <libavutil/log.h>
#include <libavutil/mem.h>
#include <libavutil/pixdesc.h>
#include <libswscale/swscale.h>
}


// the image is held up to three times while it is decoded and transformed,
// so the size from a file's header must not be trusted without limit
const uint64 kHEICMaxPixels = 64 * 1024 * 1024;
static const size_t kMaxItemSize = 256 * 1024 * 1024;

static const uint32 kTypeHVC1 = HEIF_FOURCC('h', 'v', 'c', '1');
static const uint32 kTypeGrid = HEIF_FOURCC('g', 'r', 'i', 'd');


namespace {

typedef HEICImage Image;


// The colour description from a "colr" box of type nclx, if there is one;
// it takes precedence over the one in the HEVC stream.
struct ColorInfo {
	bool	present;
	int		matrix;
	bool	fullRange;
};


uint32
read_be(const uint8* data, uint32 bytes)
{
	uint32 value = 0;
	for (uint32 i = 0; i < bytes; i++)
		value = value << 8 | data[i];
	return value;
}


// The size in the item's "ispe" property, or false if it has none.
bool
item_size(const HEIFReader& reader, const HEIFItem* item, uint32* _width,
	uint32* _height)
{
	const HEIFProperty* ispe = reader.FindProperty(item,
		HEIF_FOURCC('i', 's', 'p', 'e'));
	if (ispe == NULL || ispe->size < 12)
		return false;
	*_width = read_be(ispe->data + 4, 4);
	*_height = read_be(ispe->data + 8, 4);
	return true;
}


ColorInfo
item_color(const HEIFReader& reader, const HEIFItem* item)
{
	ColorInfo info;
	info.present = false;
	info.matrix = 2;		// unspecified
	info.fullRange = false;
	const HEIFProperty* colr = reader.FindProperty(item,
		HEIF_FOURCC('c', 'o', 'l', 'r'));
	if (colr != NULL && colr->size >= 11
		&& read_be(colr->data, 4) == HEIF_FOURCC('n', 'c', 'l', 'x')) {
		info.present = true;
		info.matrix = read_be(colr->data + 8, 2);
		info.fullRange = (colr->data[10] & 0x80) != 0;
	}
	return info;
}


int
sws_colorspace(int matrix)
{
	// matrix_coefficients of ITU-T H.273
	switch (matrix) {
		case 1:
			return SWS_CS_ITU709;
		case 4:
			return SWS_CS_FCC;
		case 7:
			return SWS_CS_SMPTE240M;
		case 9:
		case 10:
			return SWS_CS_BT2020;
		default:
			return SWS_CS_ITU601;
	}
}


// Decodes one HEVC-coded item into a frame the caller frees.
status_t
decode_hevc(const HEIFReader& reader, const HEIFItem* item, AVFrame** _frame)
{
	const HEIFProperty* hvcC = reader.FindProperty(item,
		HEIF_FOURCC('h', 'v', 'c', 'C'));
	if (hvcC == NULL || hvcC->size < 23)
		return B_BAD_DATA;

	uint8* data;
	size_t size;
	status_t status = reader.ItemData(item, &data, &size, kMaxItemSize);
	if (status != B_OK)
		return status;

	const AVCodec* codec = avcodec_find_decoder(AV_CODEC_ID_HEVC);
	AVCodecContext* context = codec != NULL
		? avcodec_alloc_context3(codec) : NULL;
	AVPacket* packet = av_packet_alloc();
	AVFrame* frame = av_frame_alloc();
	status = B_NO_MEMORY;
	if (context != NULL && packet != NULL && frame != NULL) {
		// the hvcC record carries the parameter sets and the NAL length size
		context->extradata = (uint8*)av_mallocz(hvcC->size
			+ AV_INPUT_BUFFER_PADDING_SIZE);
		if (context->extradata != NULL) {
			memcpy(context->extradata, hvcC->data, hvcC->size);
			context->extradata_size = hvcC->size;
		}
		context->thread_count = 1;
		context->max_pixels = kHEICMaxPixels;
		if (context->extradata != NULL
			&& av_new_packet(packet, (int)size) == 0) {
			memcpy(packet->data, data, size);
			status = B_BAD_DATA;
			if (avcodec_open2(context, codec, NULL) == 0
				&& avcodec_send_packet(context, packet) == 0
				&& avcodec_send_packet(context, NULL) == 0
				&& avcodec_receive_frame(context, frame) == 0) {
				*_frame = frame;
				frame = NULL;
				status = B_OK;
			}
		}
	}
	delete[] data;
	av_frame_free(&frame);
	av_packet_free(&packet);
	avcodec_free_context(&context);
	return status;
}


// Converts a decoded frame and puts it into the image at (left, top),
// clipped to the image.
status_t
put_frame(const AVFrame* frame, const ColorInfo& color, Image& image,
	uint32 left, uint32 top)
{
	if (frame->width <= 0 || frame->height <= 0)
		return B_BAD_DATA;
	uint32 width = frame->width;
	uint32 height = frame->height;
	uint32 copyWidth = left < image.width ? image.width - left : 0;
	uint32 copyHeight = top < image.height ? image.height - top : 0;
	if (copyWidth > width)
		copyWidth = width;
	if (copyHeight > height)
		copyHeight = height;

	const AVPixFmtDescriptor* descriptor
		= av_pix_fmt_desc_get((AVPixelFormat)frame->format);
	if (descriptor == NULL)
		return B_BAD_DATA;

	if (image.channels == 1) {
		// an alpha plane: the luma samples, scaled to 8 bits
		int depth = descriptor->comp[0].depth;
		if (depth < 8 || depth > 16)
			return B_BAD_DATA;
		for (uint32 y = 0; y < copyHeight; y++) {
			const uint8* source = frame->data[0] + y * frame->linesize[0];
			uint8* target = image.bits + (size_t)(top + y) * image.width + left;
			for (uint32 x = 0; x < copyWidth; x++) {
				target[x] = depth == 8 ? source[x]
					: (uint8)(((const uint16*)source)[x] >> (depth - 8));
			}
		}
		return B_OK;
	}

	int matrix = color.present ? color.matrix : (int)frame->colorspace;
	bool fullRange = color.present ? color.fullRange
		: frame->color_range == AVCOL_RANGE_JPEG;

	// matrix_coefficients 0: the planes hold G, B and R, not Y, Cb and Cr
	AVPixelFormat format = (AVPixelFormat)frame->format;
	if (matrix == 0) {
		switch (format) {
			case AV_PIX_FMT_YUV444P:
			case AV_PIX_FMT_YUVJ444P:
				format = AV_PIX_FMT_GBRP;
				break;
			case AV_PIX_FMT_YUV444P10:
				format = AV_PIX_FMT_GBRP10;
				break;
			case AV_PIX_FMT_YUV444P12:
				format = AV_PIX_FMT_GBRP12;
				break;
			default:
				// libavcodec may already report it as GBR
				if ((descriptor->flags & AV_PIX_FMT_FLAG_RGB) == 0)
					return B_NOT_SUPPORTED;
				break;
		}
	}

	SwsContext* scaler = sws_getContext(width, height,
		format, width, height, AV_PIX_FMT_BGRA,
		SWS_BICUBIC | SWS_ACCURATE_RND | SWS_FULL_CHR_H_INT, NULL, NULL,
		NULL);
	uint8* converted = new (std::nothrow) uint8[(size_t)width * height * 4];
	if (scaler == NULL || converted == NULL) {
		sws_freeContext(scaler);
		delete[] converted;
		return B_NO_MEMORY;
	}
	sws_setColorspaceDetails(scaler, sws_getCoefficients(sws_colorspace(
		matrix)), fullRange ? 1 : 0, sws_getCoefficients(SWS_CS_DEFAULT), 1,
		0, 1 << 16, 1 << 16);
	uint8* targets[4] = { converted, NULL, NULL, NULL };
	int targetStrides[4] = { (int)width * 4, 0, 0, 0 };
	sws_scale(scaler, frame->data, frame->linesize, 0, height, targets,
		targetStrides);
	sws_freeContext(scaler);

	for (uint32 y = 0; y < copyHeight; y++) {
		uint8* target = image.bits + ((size_t)(top + y) * image.width + left) * 4;
		memcpy(target, converted + (size_t)y * width * 4, copyWidth * 4);
		for (uint32 x = 0; x < copyWidth; x++)
			target[x * 4 + 3] = 255;
	}
	delete[] converted;
	return B_OK;
}


// The size of an image item: an HEVC picture or a grid of them.
status_t
image_size(const HEIFReader& reader, const HEIFItem* item, uint32* _width,
	uint32* _height)
{
	if (item->type == kTypeHVC1) {
		if (!item_size(reader, item, _width, _height))
			return B_BAD_DATA;
	} else if (item->type == kTypeGrid) {
		uint8* data;
		size_t size;
		status_t status = reader.ItemData(item, &data, &size, 64);
		if (status != B_OK)
			return status;
		uint32 fieldSize = size >= 2 && (data[1] & 1) != 0 ? 4 : 2;
		if (size < 4 + 2 * fieldSize) {
			delete[] data;
			return B_BAD_DATA;
		}
		*_width = read_be(data + 4, fieldSize);
		*_height = read_be(data + 4 + fieldSize, fieldSize);
		delete[] data;
	} else
		return B_NO_TRANSLATOR;

	if (*_width == 0 || *_height == 0
		|| (uint64)*_width * *_height > kHEICMaxPixels) {
		return B_BAD_DATA;
	}
	return B_OK;
}


// Decodes an image item (an HEVC picture or a grid of them) into the image,
// which must have the item's size.
status_t
decode_image(const HEIFReader& reader, const HEIFItem* item, Image& image)
{
	ColorInfo color = item_color(reader, item);

	if (item->type == kTypeHVC1) {
		AVFrame* frame = NULL;
		status_t status = decode_hevc(reader, item, &frame);
		if (status != B_OK)
			return status;
		if ((uint32)frame->width < image.width
			|| (uint32)frame->height < image.height) {
			status = B_BAD_DATA;
		} else
			status = put_frame(frame, color, image, 0, 0);
		av_frame_free(&frame);
		return status;
	}

	// a grid: rows x columns tiles of the same size, in reading order,
	// cropped to the output size
	uint8* data;
	size_t size;
	status_t status = reader.ItemData(item, &data, &size, 64);
	if (status != B_OK)
		return status;
	uint32 rows = size >= 4 ? data[2] + 1 : 0;
	uint32 columns = size >= 4 ? data[3] + 1 : 0;
	delete[] data;

	uint32 tileCount = reader.CountReferences(item->id,
		HEIF_FOURCC('d', 'i', 'm', 'g'));
	if (rows == 0 || tileCount != rows * columns)
		return B_BAD_DATA;

	const HEIFItem* first = reader.FindItem(
		reader.ReferenceAt(item->id, HEIF_FOURCC('d', 'i', 'm', 'g'), 0));
	uint32 tileWidth;
	uint32 tileHeight;
	if (first == NULL || !item_size(reader, first, &tileWidth, &tileHeight)
		|| tileWidth == 0 || tileHeight == 0
		|| (uint64)tileWidth * columns < image.width
		|| (uint64)tileHeight * rows < image.height) {
		return B_BAD_DATA;
	}

	for (uint32 i = 0; i < tileCount; i++) {
		const HEIFItem* tile = reader.FindItem(
			reader.ReferenceAt(item->id, HEIF_FOURCC('d', 'i', 'm', 'g'), i));
		if (tile == NULL || tile->type != kTypeHVC1)
			return B_BAD_DATA;
		uint32 left = (i % columns) * tileWidth;
		uint32 top = (i / columns) * tileHeight;
		if (left >= image.width || top >= image.height)
			continue;

		AVFrame* frame = NULL;
		status = decode_hevc(reader, tile, &frame);
		if (status != B_OK)
			return status;
		ColorInfo tileColor = color.present ? color : item_color(reader, tile);
		if ((uint32)frame->width != tileWidth
			|| (uint32)frame->height != tileHeight) {
			status = B_BAD_DATA;
		} else
			status = put_frame(frame, tileColor, image, left, top);
		av_frame_free(&frame);
		if (status != B_OK)
			return status;
	}
	return B_OK;
}


// The auxiliary alpha item of an image item, if it has one.
const HEIFItem*
alpha_item(const HEIFReader& reader, const HEIFItem* item)
{
	for (uint32 i = 0; i < reader.CountItems(); i++) {
		const HEIFItem* candidate = reader.ItemAt(i);
		if (!reader.References(candidate->id, HEIF_FOURCC('a', 'u', 'x', 'l'),
				item->id)) {
			continue;
		}
		const HEIFProperty* auxC = reader.FindProperty(candidate,
			HEIF_FOURCC('a', 'u', 'x', 'C'));
		if (auxC == NULL || auxC->size < 5)
			continue;
		const char* type = (const char*)auxC->data + 4;
		size_t length = strnlen(type, auxC->size - 4);
		if ((length == strlen("urn:mpeg:hevc:2015:auxid:1")
				&& memcmp(type, "urn:mpeg:hevc:2015:auxid:1", length) == 0)
			|| (length == strlen("urn:mpeg:mpegB:cicp:systems:auxiliary:alpha")
				&& memcmp(type, "urn:mpeg:mpegB:cicp:systems:auxiliary:alpha",
					length) == 0)) {
			return candidate;
		}
	}
	return NULL;
}


// clap: crop to the clean aperture, given as fractions around the centre.
void
apply_clean_aperture(const HEIFProperty* clap, Image& image)
{
	if (clap->size < 32)
		return;
	const uint8* data = clap->data;
	double values[4];
	for (int i = 0; i < 4; i++) {
		int32 numerator = (int32)read_be(data + i * 8, 4);
		uint32 denominator = read_be(data + i * 8 + 4, 4);
		if (denominator == 0)
			return;
		// width and height are unsigned, the offsets signed
		values[i] = (i < 2 ? (double)(uint32)numerator : (double)numerator)
			/ denominator;
	}
	double left = values[2] + (image.width - 1) / 2.0 - (values[0] - 1) / 2.0;
	double top = values[3] + (image.height - 1) / 2.0 - (values[1] - 1) / 2.0;
	double cropLeft = floor(left + 0.5);
	double cropTop = floor(top + 0.5);
	double cropWidth = floor(values[0] + 0.5);
	double cropHeight = floor(values[1] + 0.5);
	if (cropLeft < 0 || cropTop < 0 || cropWidth < 1 || cropHeight < 1
		|| cropLeft + cropWidth > image.width
		|| cropTop + cropHeight > image.height) {
		return;
	}

	Image cropped;
	if (!cropped.Allocate((uint32)cropWidth, (uint32)cropHeight,
			image.channels)) {
		return;
	}
	for (uint32 y = 0; y < cropped.height; y++) {
		memcpy(cropped.bits + (size_t)y * cropped.width * image.channels,
			image.bits + (((size_t)(cropTop + y) * image.width)
				+ (size_t)cropLeft) * image.channels,
			cropped.width * image.channels);
	}
	image.Swap(cropped);
}


// irot: rotate anti-clockwise by 90 degrees times the angle.
status_t
apply_rotation(const HEIFProperty* irot, Image& image)
{
	if (irot->size < 1)
		return B_OK;
	uint32 angle = irot->data[0] & 3;
	if (angle == 0)
		return B_OK;

	Image rotated;
	bool swap = angle != 2;
	if (!rotated.Allocate(swap ? image.height : image.width,
			swap ? image.width : image.height, 4)) {
		return B_NO_MEMORY;
	}
	const uint32* source = (const uint32*)image.bits;
	uint32* target = (uint32*)rotated.bits;
	uint32 width = image.width;
	uint32 height = image.height;
	for (uint32 y = 0; y < height; y++) {
		for (uint32 x = 0; x < width; x++) {
			uint32 pixel = source[(size_t)y * width + x];
			size_t position;
			if (angle == 1)			// 90 degrees anti-clockwise
				position = (size_t)(width - 1 - x) * height + y;
			else if (angle == 2)	// 180 degrees
				position = (size_t)(height - 1 - y) * width + (width - 1 - x);
			else					// 270 degrees anti-clockwise
				position = (size_t)x * height + (height - 1 - y);
			target[position] = pixel;
		}
	}
	image.Swap(rotated);
	return B_OK;
}


// imir: axis 0 swaps top and bottom, axis 1 left and right, as libheif
// and the files it is checked against read it.
void
apply_mirror(const HEIFProperty* imir, Image& image)
{
	if (imir->size < 1)
		return;
	uint32* pixels = (uint32*)image.bits;
	if ((imir->data[0] & 1) != 0) {
		for (uint32 y = 0; y < image.height; y++) {
			uint32* row = pixels + (size_t)y * image.width;
			for (uint32 x = 0; x < image.width / 2; x++) {
				uint32 pixel = row[x];
				row[x] = row[image.width - 1 - x];
				row[image.width - 1 - x] = pixel;
			}
		}
	} else {
		for (uint32 y = 0; y < image.height / 2; y++) {
			uint32* top = pixels + (size_t)y * image.width;
			uint32* bottom = pixels + (size_t)(image.height - 1 - y)
				* image.width;
			for (uint32 x = 0; x < image.width; x++) {
				uint32 pixel = top[x];
				top[x] = bottom[x];
				bottom[x] = pixel;
			}
		}
	}
}


}	// namespace


status_t
decode_heic(const uint8* data, size_t size, HEICImage& image)
{
	HEIFReader reader;
	status_t status = reader.Parse(data, size);
	if (status != B_OK)
		return status;

	const HEIFItem* primary = reader.FindItem(reader.PrimaryItemID());
	uint32 width;
	uint32 height;
	status = image_size(reader, primary, &width, &height);
	if (status != B_OK)
		return status;
	if (!image.Allocate(width, height, 4))
		return B_NO_MEMORY;
	status = decode_image(reader, primary, image);
	if (status != B_OK)
		return status;

	// an alpha plane of the same size, if there is one
	const HEIFItem* alpha = alpha_item(reader, primary);
	uint32 alphaWidth;
	uint32 alphaHeight;
	if (alpha != NULL
		&& image_size(reader, alpha, &alphaWidth, &alphaHeight) == B_OK
		&& alphaWidth == width && alphaHeight == height) {
		Image plane;
		if (plane.Allocate(width, height, 1)
			&& decode_image(reader, alpha, plane) == B_OK) {
			for (size_t i = 0; i < (size_t)width * height; i++)
				image.bits[i * 4 + 3] = plane.bits[i];
		}
	}

	// the transformations, in the order of the item's properties
	const HEIFProperty* property;
	for (uint32 i = 0; (property = reader.PropertyAt(primary, i)) != NULL;
			i++) {
		if (property->type == HEIF_FOURCC('c', 'l', 'a', 'p'))
			apply_clean_aperture(property, image);
		else if (property->type == HEIF_FOURCC('i', 'r', 'o', 't'))
			status = apply_rotation(property, image);
		else if (property->type == HEIF_FOURCC('i', 'm', 'i', 'r'))
			apply_mirror(property, image);
		if (status != B_OK)
			return status;
	}
	return B_OK;
}


