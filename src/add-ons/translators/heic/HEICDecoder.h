/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 *
 * Decoding of HEIC images: the container by HEIFReader, the HEVC pictures
 * by libavcodec, the conversion to B_RGBA32 by libswscale.
 */
#ifndef HEIC_DECODER_H
#define HEIC_DECODER_H

#include <SupportDefs.h>

#include <string.h>

#include <new>


// An image held as rows of bytes: 4 per pixel (B, G, R, A, as B_RGBA32
// is in memory) or 1 per pixel (an alpha plane).
struct HEICImage {
	uint8*	bits;
	uint32	width;
	uint32	height;
	uint32	channels;

	HEICImage() : bits(NULL), width(0), height(0), channels(0) {}
	~HEICImage() { delete[] bits; }

	bool Allocate(uint32 newWidth, uint32 newHeight, uint32 newChannels)
	{
		delete[] bits;
		width = newWidth;
		height = newHeight;
		channels = newChannels;
		bits = new (std::nothrow) uint8[(size_t)width * height * channels];
		return bits != NULL;
	}

	void Swap(HEICImage& other)
	{
		uint8* otherBits = other.bits;
		uint32 otherWidth = other.width;
		uint32 otherHeight = other.height;
		uint32 otherChannels = other.channels;
		other.bits = bits;
		other.width = width;
		other.height = height;
		other.channels = channels;
		bits = otherBits;
		width = otherWidth;
		height = otherHeight;
		channels = otherChannels;
	}
};


// Decodes the primary image of a HEIC file, with its alpha plane and its
// transformations (clean aperture, rotation, mirroring), into 4 bytes per
// pixel in B_RGBA32 order. Images over kHEICMaxPixels are refused.
status_t decode_heic(const uint8* data, size_t size, HEICImage& image);

extern const uint64 kHEICMaxPixels;


#endif	// HEIC_DECODER_H
