/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef COMPRESSED_MAP_H
#define COMPRESSED_MAP_H


#include "erofs.h"


class Volume;


struct CompressedExtent {
	off_t	start;
		// in the file
	off_t	length;
	uint64	offset;
		// on the device, or in the packed inode for a fragment
	uint32	size;
		// on the device
	uint32	rotation;
		// interlaced extents: where in the block the data starts
	uint8	algorithm;
	bool	isFragment;
};


/*!	Finds the compressed extents of a file. The index of such a file has an
	entry for every logical cluster, usually a block. An entry is the head of
	an extent that starts somewhere in the cluster, or it gives the distances
	to the heads before and after it.
*/
class CompressedMap {
public:
								CompressedMap(const Volume* volume,
									off_t bodyEnd, off_t fileSize,
									bool compact);

			status_t			Init();
			status_t			Find(off_t pos, CompressedExtent& extent) const;

private:
			struct Cluster {
				uint8			type;
				uint32			offset;
					// heads: where in the cluster the extent starts
				uint32			block;
				uint32			blockCount;
					// only in the cluster after a head, or 0
				uint32			toHead;
				uint32			toNextHead;
				off_t			indexEnd;
					// the end of the entry or its pack
			};

			status_t			_LoadCluster(uint64 number,
									Cluster& cluster) const;
			status_t			_LoadFullCluster(uint64 number,
									Cluster& cluster) const;
			status_t			_LoadCompactCluster(uint64 number,
									Cluster& cluster) const;
			status_t			_FindHead(off_t pos, uint64& number,
									Cluster& cluster) const;

			const Volume*		fVolume;
			off_t				fHeader;
			off_t				fFileSize;
			bool				fCompact;

			uint16				fAdvise;
			uint8				fAlgorithms;
			uint8				fClusterBits;

			// The last extent can be stored behind the index or in the packed
			// inode, which can also hold the whole file.
			bool				fAllInFragment;
			uint64				fTailHead;
			uint64				fTailOffset;
			uint32				fTailSize;
};


#endif	// COMPRESSED_MAP_H
