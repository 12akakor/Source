/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


#include "ExtentCache.h"

#include <new>

#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <zlib.h>
#ifdef ZSTD_ENABLED
#	include <zstd.h>
#endif

#include <AutoDeleter.h>
#include <KernelExport.h>
#include <util/AutoLock.h>

#include "Lz4.h"
#include "xz/xz.h"


#define ERROR(x...) dprintf("erofs: " x)

// for each volume; extents that are in use can exceed these limits
static const size_t kMaxCacheSize = 16 * 1024 * 1024;
static const uint32 kMaxCacheCount = 64;


DecodedExtent::DecodedExtent(const CompressedExtent& source)
	:
	source(source),
	data((uint8*)malloc(source.length)),
	references(1)
{
}


DecodedExtent::~DecodedExtent()
{
	free(data);
}


ExtentCache::ExtentCache(int device)
	:
	fDevice(device),
	fAlgorithms(0),
	fSize(0),
	fCount(0),
	fLZMA(NULL),
	fZstd(NULL)
{
	mutex_init(&fLock, "erofs extents");
}


ExtentCache::~ExtentCache()
{
	while (DecodedExtent* extent = fExtents.RemoveHead())
		delete extent;
	if (fLZMA != NULL)
		xz_dec_microlzma_end(fLZMA);
#ifdef ZSTD_ENABLED
	ZSTD_freeDCtx(fZstd);
#endif
	mutex_destroy(&fLock);
}


status_t
ExtentCache::Init(uint16 algorithms)
{
	fAlgorithms = algorithms;
	if ((algorithms & (1 << EROFS_ALGORITHM_LZMA)) != 0) {
		// The output is the dictionary as well, so this does not allocate one;
		// the size only limits the distances.
		fLZMA = xz_dec_microlzma_alloc(XZ_SINGLE,
			EROFS_LZMA_MAX_DICTIONARY_SIZE);
		if (fLZMA == NULL)
			return B_NO_MEMORY;
	}
#ifdef ZSTD_ENABLED
	if ((algorithms & (1 << EROFS_ALGORITHM_ZSTD)) != 0) {
		fZstd = ZSTD_createDCtx();
		if (fZstd == NULL)
			return B_NO_MEMORY;
		// a damaged frame could ask for a much larger window
		ZSTD_DCtx_setParameter(fZstd, ZSTD_d_windowLogMax,
			EROFS_ZSTD_MAX_WINDOW_BITS);
	}
#endif
	return B_OK;
}


/*!	Returns the decompressed data of \a source, which stays valid until Put()
	is called for it. The caller may access userland then, as no lock is held.
*/
status_t
ExtentCache::Get(const CompressedExtent& source, DecodedExtent** _extent)
{
	// shortcut: only one thread decompresses at a time; use a decoder per
	// thread when that turns out to be slow
	MutexLocker locker(fLock);

	ExtentList::Iterator iterator = fExtents.GetIterator();
	while (DecodedExtent* extent = iterator.Next()) {
		// deduplicated files can use a different part of the same extent
		if (extent->source.offset == source.offset
			&& extent->source.size == source.size
			&& extent->source.algorithm == source.algorithm
			&& extent->source.rotation == source.rotation
			&& extent->source.length >= source.length) {
			iterator.Remove();
			fExtents.Add(extent);
			extent->references++;
			*_extent = extent;
			return B_OK;
		}
	}

	// make room
	iterator.Rewind();
	while (DecodedExtent* extent = iterator.Next()) {
		if (fCount < kMaxCacheCount && fSize + source.length <= kMaxCacheSize)
			break;
		if (extent->references > 0)
			continue;
		iterator.Remove();
		fSize -= extent->source.length;
		fCount--;
		delete extent;
	}

	DecodedExtent* extent = new(std::nothrow) DecodedExtent(source);
	if (extent == NULL || extent->data == NULL) {
		delete extent;
		return B_NO_MEMORY;
	}
	status_t status = _Decode(extent);
	if (status != B_OK) {
		delete extent;
		return status;
	}

	fExtents.Add(extent);
	fSize += source.length;
	fCount++;
	*_extent = extent;
	return B_OK;
}


void
ExtentCache::Put(DecodedExtent* extent)
{
	MutexLocker locker(fLock);
	extent->references--;
}


/*static*/ uint16
ExtentCache::SupportedAlgorithms()
{
	return (1 << EROFS_ALGORITHM_LZ4) | (1 << EROFS_ALGORITHM_LZMA)
#ifdef ZSTD_ENABLED
		| (1 << EROFS_ALGORITHM_ZSTD)
#endif
		| (1 << EROFS_ALGORITHM_DEFLATE);
}


status_t
ExtentCache::_Decode(DecodedExtent* extent)
{
	const CompressedExtent& source = extent->source;
	uint8* input = (uint8*)malloc(source.size);
	if (input == NULL)
		return B_NO_MEMORY;
	MemoryDeleter inputDeleter(input);
	if (read_pos(fDevice, source.offset, input, source.size)
			!= (ssize_t)source.size)
		return B_IO_ERROR;

	if (source.algorithm == EROFS_ALGORITHM_NONE) {
		// interlaced data starts at the same offset in the block as in the
		// file, and continues at the start of the block
		size_t length = source.length;
		size_t first = min_c(length, (size_t)(source.size - source.rotation));
		memcpy(extent->data, input + source.rotation, first);
		memcpy(extent->data + first, input, length - first);
		return B_OK;
	}

	if (source.algorithm >= EROFS_ALGORITHM_NONE
		|| (fAlgorithms & (1 << source.algorithm)) == 0)
		return B_BAD_DATA;

	// the data is at the end of its blocks, and never starts with a zero
	size_t padding = 0;
	while (padding < source.size && input[padding] == 0)
		padding++;
	if (!_Decompress(source.algorithm, input + padding, source.size - padding,
			extent->data, source.length)) {
		ERROR("could not decompress the extent at %" B_PRIu64 "\n",
			source.offset);
		return B_BAD_DATA;
	}
	return B_OK;
}


/*!	Decompresses until \a output is full. There can be more data than that, as
	deduplicated files can use only the start of an extent.
*/
bool
ExtentCache::_Decompress(uint8 algorithm, const uint8* input,
	size_t inputLength, uint8* output, size_t outputLength)
{
	switch (algorithm) {
		case EROFS_ALGORITHM_LZ4:
			return lz4_decompress_partial(input, inputLength, output,
				outputLength) == (ssize_t)outputLength;

		case EROFS_ALGORITHM_LZMA:
		{
			xz_dec_microlzma_reset(fLZMA, inputLength, outputLength, false);
			struct xz_buf buffer = { input, 0, inputLength, output, 0,
				outputLength };
			return xz_dec_microlzma_run(fLZMA, &buffer) == XZ_STREAM_END;
		}

		case EROFS_ALGORITHM_DEFLATE:
		{
			z_stream stream;
			memset(&stream, 0, sizeof(stream));
			// raw data, without a zlib header
			if (inflateInit2(&stream, -MAX_WBITS) != Z_OK)
				return false;
			stream.next_in = (Bytef*)input;
			stream.avail_in = inputLength;
			stream.next_out = output;
			stream.avail_out = outputLength;
			inflate(&stream, Z_SYNC_FLUSH);
			inflateEnd(&stream);
			return stream.avail_out == 0;
		}

#ifdef ZSTD_ENABLED
		case EROFS_ALGORITHM_ZSTD:
		{
			ZSTD_DCtx_reset(fZstd, ZSTD_reset_session_only);
			ZSTD_inBuffer in = { input, inputLength, 0 };
			ZSTD_outBuffer out = { output, outputLength, 0 };
			return !ZSTD_isError(ZSTD_decompressStream(fZstd, &out, &in))
				&& out.pos == outputLength;
		}
#endif
	}
	return false;
}
