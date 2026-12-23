/*
 * Copyright 2018-2019 HUAWEI, Inc.
 * Created by Gao Xiang <xiang@kernel.org>
 * Modified by Huang Jianan <huangjianan@oppo.com>
 * Modifications Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


//!	The index of compressed files, from lib/zmap.c of erofs-utils.


#include "CompressedMap.h"

#include <string.h>

#include <kernel.h>

#include "Volume.h"


CompressedMap::CompressedMap(const Volume* volume, off_t bodyEnd,
	off_t fileSize, bool compact)
	:
	fVolume(volume),
	fHeader(ROUNDUP(bodyEnd, (off_t)8)),
	fFileSize(fileSize),
	fCompact(compact),
	fAdvise(0),
	fAlgorithms(0),
	fClusterBits(0),
	fAllInFragment(false),
	fTailHead(UINT64_MAX),
	fTailOffset(0),
	fTailSize(0)
{
}


status_t
CompressedMap::Init()
{
	erofs_map_header header;
	status_t status = fVolume->ReadCached(fHeader, &header, sizeof(header));
	if (status != B_OK)
		return status;

	if ((header.cluster_bits & EROFS_MAP_ALL_IN_FRAGMENT) != 0) {
		// the other bits of the header are the offset
		uint64 offset;
		memcpy(&offset, &header, sizeof(offset));
		fTailOffset = B_LENDIAN_TO_HOST_INT64(offset) & ~((uint64)1 << 63);
		fAllInFragment = true;
		return B_OK;
	}

	fAdvise = B_LENDIAN_TO_HOST_INT16(header.advise);
	fAlgorithms = header.algorithms;
	fClusterBits = fVolume->BlockBits() + (header.cluster_bits & 0xf);
	if (fCompact) {
		bool big1 = (fAdvise & EROFS_MAP_BIG_EXTENTS_1) != 0;
		bool big2 = (fAdvise & EROFS_MAP_BIG_EXTENTS_2) != 0;
		if (fClusterBits > EROFS_MAX_COMPACT_CLUSTER_BITS || big1 != big2)
			return B_BAD_DATA;
	} else if ((fAdvise & EROFS_MAP_EXTENT_RECORDS) != 0
		|| fClusterBits > EROFS_MAX_BLOCK_BITS) {
		// the records only occur with the 48-bit layout
		return B_NOT_SUPPORTED;
	}

	bool fragment = (fAdvise & EROFS_MAP_FRAGMENT) != 0;
	uint32 tail = B_LENDIAN_TO_HOST_INT32(header.tail);
	if (!fragment && (fAdvise & EROFS_MAP_INLINE) != 0)
		fTailSize = tail >> 16;
	if (!fragment && fTailSize == 0)
		return B_OK;

	Cluster cluster;
	status = _LoadCluster((fFileSize - 1) >> fClusterBits, cluster);
	if (status != B_OK)
		return status;
	fTailOffset = fragment ? tail : cluster.indexEnd;

	uint64 head;
	status = _FindHead(fFileSize - 1, head, cluster);
	if (status != B_OK)
		return status;
	if (fragment && !fCompact)
		fTailOffset |= (uint64)cluster.block << 32;
	fTailHead = head;
	return B_OK;
}


/*!	Finds the extent that \a pos, which must be inside the file, is in.
*/
status_t
CompressedMap::Find(off_t pos, CompressedExtent& extent) const
{
	extent.rotation = 0;
	extent.algorithm = 0;
	extent.size = 0;
	if (fAllInFragment) {
		extent.start = 0;
		extent.length = fFileSize;
		extent.offset = fTailOffset;
		extent.isFragment = true;
		return B_OK;
	}

	uint64 head;
	Cluster cluster;
	status_t status = _FindHead(pos, head, cluster);
	if (status != B_OK)
		return status;

	const uint8 type = cluster.type;
	const bool big = (fAdvise & (type == EROFS_CLUSTER_HEAD_1
		? EROFS_MAP_BIG_EXTENTS_1 : EROFS_MAP_BIG_EXTENTS_2)) != 0;
	extent.start = ((off_t)head << fClusterBits) + cluster.offset;
	extent.isFragment = false;

	if (head == fTailHead) {
		extent.length = fFileSize - extent.start;
		extent.offset = fTailOffset;
		extent.size = fTailSize;
		if ((fAdvise & EROFS_MAP_FRAGMENT) != 0) {
			extent.isFragment = true;
			return B_OK;
		}
		// like the tails of uncompressed files, it must not reach into the
		// next block
		if ((extent.offset & (fVolume->BlockSize() - 1)) + extent.size
				> fVolume->BlockSize())
			return B_BAD_DATA;
	} else {
		extent.offset = (uint64)cluster.block << fVolume->BlockBits();

		// the extent ends where the next one starts
		uint32 blockCount = 1;
		uint64 next = head + 1;
		off_t end;
		while (true) {
			end = (off_t)next << fClusterBits;
			if (end >= fFileSize) {
				end = fFileSize;
				break;
			}
			if (end - extent.start > EROFS_MAX_EXTENT_LENGTH)
				return B_BAD_DATA;

			status = _LoadCluster(next, cluster);
			if (status != B_OK)
				return status;
			if (cluster.type != EROFS_CLUSTER_NO_HEAD) {
				end += cluster.offset;
				break;
			}
			if (big && next == head + 1) {
				blockCount = cluster.blockCount;
				if (blockCount == 0)
					return B_BAD_DATA;
			}
			// old versions of mkfs.erofs wrote 0
			next += max_c(cluster.toNextHead, (uint32)1);
		}
		extent.length = end - extent.start;
		if (blockCount
				> (uint32)EROFS_MAX_EXTENT_SIZE >> fVolume->BlockBits())
			return B_BAD_DATA;
		extent.size = blockCount << fVolume->BlockBits();
	}

	// in a damaged index, the next extent can start before pos
	if (extent.length <= pos - extent.start
		|| extent.length > EROFS_MAX_EXTENT_LENGTH
		|| !fVolume->IsOnDevice(extent.offset, extent.size))
		return B_BAD_DATA;

	if (type == EROFS_CLUSTER_PLAIN) {
		if (extent.length > (off_t)extent.size)
			return B_BAD_DATA;
		extent.algorithm = EROFS_ALGORITHM_NONE;
		// mkfs.erofs never interlaces inline tails, also when this is set
		if ((fAdvise & EROFS_MAP_INTERLACED) != 0 && head != fTailHead) {
			if (extent.size > fVolume->BlockSize())
				return B_BAD_DATA;
			extent.rotation = extent.start & (fVolume->BlockSize() - 1);
		}
	} else if (type == EROFS_CLUSTER_HEAD_1)
		extent.algorithm = fAlgorithms & 0xf;
	else
		extent.algorithm = fAlgorithms >> 4;
	return B_OK;
}


/*!	Sets \a number and \a cluster to the head of the extent that \a pos is in.
*/
status_t
CompressedMap::_FindHead(off_t pos, uint64& number, Cluster& cluster) const
{
	number = pos >> fClusterBits;
	uint32 offset = pos & ((1 << fClusterBits) - 1);

	status_t status = _LoadCluster(number, cluster);
	if (status != B_OK)
		return status;

	uint32 distance = 0;
	if (cluster.type == EROFS_CLUSTER_NO_HEAD)
		distance = cluster.toHead;
	else if (offset < cluster.offset)
		distance = 1;
	else
		return B_OK;

	do {
		if (distance == 0 || distance > number)
			return B_BAD_DATA;
		number -= distance;
		if (pos - ((off_t)number << fClusterBits)
				> EROFS_MAX_EXTENT_LENGTH + (1 << fClusterBits))
			return B_BAD_DATA;

		status = _LoadCluster(number, cluster);
		if (status != B_OK)
			return status;
		distance = cluster.toHead;
	} while (cluster.type == EROFS_CLUSTER_NO_HEAD);
	return B_OK;
}


status_t
CompressedMap::_LoadCluster(uint64 number, Cluster& cluster) const
{
	memset(&cluster, 0, sizeof(cluster));
	status_t status = fCompact ? _LoadCompactCluster(number, cluster)
		: _LoadFullCluster(number, cluster);
	if (status == B_OK && cluster.type != EROFS_CLUSTER_NO_HEAD
		&& cluster.offset >= (uint32)1 << fClusterBits)
		return B_BAD_DATA;
	return status;
}


status_t
CompressedMap::_LoadFullCluster(uint64 number, Cluster& cluster) const
{
	erofs_cluster_index index;
	// 8 unused bytes follow the header
	off_t offset = fHeader + sizeof(erofs_map_header) + 8
		+ number * sizeof(index);
	status_t status = fVolume->ReadCached(offset, &index, sizeof(index));
	if (status != B_OK)
		return status;

	cluster.indexEnd = offset + sizeof(index);
	cluster.type = B_LENDIAN_TO_HOST_INT16(index.advise)
		& EROFS_CLUSTER_TYPE_MASK;
	if (cluster.type != EROFS_CLUSTER_NO_HEAD) {
		cluster.offset = B_LENDIAN_TO_HOST_INT16(index.offset);
		cluster.block = B_LENDIAN_TO_HOST_INT32(index.block);
		return B_OK;
	}

	cluster.toHead = B_LENDIAN_TO_HOST_INT16(index.distance[0]);
	cluster.toNextHead = B_LENDIAN_TO_HOST_INT16(index.distance[1]);
	if ((cluster.toHead & EROFS_CLUSTER_BLOCK_COUNT) != 0) {
		cluster.blockCount = cluster.toHead & ~EROFS_CLUSTER_BLOCK_COUNT;
		cluster.toHead = 1;
	}
	return B_OK;
}


static uint32
decode_entry(const uint8* pack, uint32 valueBits, uint32 entryBits, int32 i,
	uint8& type)
{
	uint32 position = entryBits * i;
	uint32 value;
	memcpy(&value, pack + position / 8, sizeof(value));
	value = B_LENDIAN_TO_HOST_INT32(value) >> (position % 8);
	type = (value >> valueBits) & EROFS_CLUSTER_TYPE_MASK;
	return value & ((1 << valueBits) - 1);
}


/*!	The compact index consists of packs of 2 or 16 entries, followed by the
	block number that the extents of the pack start after. The packs of 16
	entries are aligned to their size, with small packs before and after them.
*/
status_t
CompressedMap::_LoadCompactCluster(uint64 number, Cluster& cluster) const
{
	const uint64 count = ((uint64)fFileSize + fVolume->BlockSize() - 1)
		>> fVolume->BlockBits();
	if (number >= count)
		return B_BAD_DATA;

	off_t offset = fHeader + sizeof(erofs_map_header);
	const uint64 smallCount = ((32 - offset % 32) / 4) & 7;
	uint64 largeCount = 0;
	if ((fAdvise & EROFS_MAP_LARGE_PACKS) != 0 && smallCount < count)
		largeCount = ROUNDDOWN(count - smallCount, (uint64)16);

	uint32 bytesPerEntry = 4;
	if (number >= smallCount) {
		offset += smallCount * 4;
		number -= smallCount;
		if (number < largeCount)
			bytesPerEntry = 2;
		else {
			offset += largeCount * 2;
			number -= largeCount;
		}
	}
	offset += number * bytesPerEntry;

	if (bytesPerEntry == 2 && fClusterBits > 12)
		return B_NOT_SUPPORTED;
	const int32 entryCount = bytesPerEntry == 2 ? 16 : 2;
	const uint32 packSize = entryCount * bytesPerEntry;
	const uint32 valueBits = max_c(fClusterBits, 12);
	const uint32 entryBits = (packSize - sizeof(uint32)) * 8 / entryCount;

	uint8 pack[32];
	int32 i = offset % packSize / bytesPerEntry;
	offset = ROUNDDOWN(offset, (off_t)packSize);
	status_t status = fVolume->ReadCached(offset, pack, packSize);
	if (status != B_OK)
		return status;
	cluster.indexEnd = offset + packSize;

	uint32 value = decode_entry(pack, valueBits, entryBits, i, cluster.type);
	uint8 type;

	if (cluster.type == EROFS_CLUSTER_NO_HEAD) {
		// Only the last entry of a pack has the distance to the next head,
		// the others the distance to their own.
		for (int32 next = i; ; next++) {
			uint32 nextValue = decode_entry(pack, valueBits, entryBits, next,
				type);
			if (type != EROFS_CLUSTER_NO_HEAD)
				break;
			cluster.toNextHead++;
			if (next == entryCount - 1) {
				if ((nextValue & EROFS_CLUSTER_BLOCK_COUNT) == 0)
					cluster.toNextHead += nextValue - 1;
				break;
			}
		}

		if ((value & EROFS_CLUSTER_BLOCK_COUNT) != 0) {
			cluster.blockCount = value & ~EROFS_CLUSTER_BLOCK_COUNT;
			cluster.toHead = 1;
		} else if (i < entryCount - 1)
			cluster.toHead = value;
		else {
			value = decode_entry(pack, valueBits, entryBits, i - 1, type);
			if (type != EROFS_CLUSTER_NO_HEAD)
				value = 0;
			else if ((value & EROFS_CLUSTER_BLOCK_COUNT) != 0)
				value = 1;
			cluster.toHead = value + 1;
		}
		return B_OK;
	}

	cluster.offset = value;

	// add up the blocks of the extents before this one in the pack
	const bool big = (fAdvise & EROFS_MAP_BIG_EXTENTS_1) != 0;
	uint32 blocks = big ? 0 : 1;
	while (i > 0) {
		i--;
		value = decode_entry(pack, valueBits, entryBits, i, type);
		if (type != EROFS_CLUSTER_NO_HEAD)
			blocks++;
		else if (!big) {
			i -= value;
			if (i >= 0)
				blocks++;
		} else if ((value & EROFS_CLUSTER_BLOCK_COUNT) != 0) {
			i--;
			blocks += value & ~EROFS_CLUSTER_BLOCK_COUNT;
		} else {
			if (value <= 1)
				return B_BAD_DATA;
			i -= value - 2;
		}
	}

	uint32 base;
	memcpy(&base, pack + packSize - sizeof(base), sizeof(base));
	cluster.block = B_LENDIAN_TO_HOST_INT32(base) + blocks;
	return B_OK;
}
