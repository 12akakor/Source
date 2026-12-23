/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef EXTENT_CACHE_H
#define EXTENT_CACHE_H


#include <lock.h>
#include <util/DoublyLinkedList.h>

#include "CompressedMap.h"


struct xz_dec_microlzma;
struct ZSTD_DCtx_s;


struct DecodedExtent : DoublyLinkedListLinkImpl<DecodedExtent> {
								DecodedExtent(const CompressedExtent& source);
								~DecodedExtent();

			CompressedExtent	source;
			uint8*				data;
			int32				references;
};


/*!	Decompresses extents and keeps the most recently used ones, as an extent
	can be much larger than a single read, and files can share them.
*/
class ExtentCache {
public:
								ExtentCache(int device);
								~ExtentCache();

			status_t			Init(uint16 algorithms);

			status_t			Get(const CompressedExtent& source,
									DecodedExtent** _extent);
			void				Put(DecodedExtent* extent);

	static	uint16				SupportedAlgorithms();

private:
			typedef DoublyLinkedList<DecodedExtent> ExtentList;

			status_t			_Decode(DecodedExtent* extent);
			bool				_Decompress(uint8 algorithm,
									const uint8* input, size_t inputLength,
									uint8* output, size_t outputLength);

			mutex				fLock;
			int					fDevice;
			uint16				fAlgorithms;
			ExtentList			fExtents;
				// least recently used first
			size_t				fSize;
			uint32				fCount;
			struct xz_dec_microlzma* fLZMA;
			struct ZSTD_DCtx_s*	fZstd;
};


#endif	// EXTENT_CACHE_H
