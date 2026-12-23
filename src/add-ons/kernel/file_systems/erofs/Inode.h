/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef INODE_H
#define INODE_H


#include <sys/stat.h>
#include <sys/uio.h>

#include "CompressedMap.h"
#include "Volume.h"


class Inode {
public:
								Inode(Volume* volume, ino_t id,
									bool isPacked = false);
								~Inode();

			status_t			Init();

			Volume*				GetVolume() const { return fVolume; }
			ino_t				ID() const { return fID; }
			mode_t				Mode() const { return fMode; }
			bool				IsDirectory() const { return S_ISDIR(fMode); }
			bool				IsFile() const { return S_ISREG(fMode); }
			bool				IsSymLink() const { return S_ISLNK(fMode); }
			off_t				Size() const { return fSize; }

			void				FillStat(struct stat& stat) const;
			status_t			CheckPermissions(int accessMode) const;

			void*				FileCache() const { return fFileCache; }

			status_t			ReadPages(off_t pos, const iovec* vecs,
									size_t count, size_t* _length) const;
			status_t			ReadCached(off_t pos, void* buffer,
									size_t length) const;

private:
			enum ExtentType {
				EXTENT_DIRECT,
				EXTENT_CACHED,
					// read it through the block cache
				EXTENT_HOLE,
				EXTENT_COMPRESSED,
				EXTENT_FRAGMENT
			};

			struct Extent {
				ExtentType		type;
				uint64			offset;
					// on the device, in the decompressed data or in the
					// packed inode
				off_t			length;
				CompressedExtent compressed;
			};

			struct VecPosition {
				const iovec*	vecs;
				size_t			count;
				uint32			index;
				size_t			offset;
			};

			status_t			_Read(off_t pos, size_t length,
									VecPosition& target) const;

			status_t			_Map(off_t pos, Extent& extent) const;

			Volume*				fVolume;
			ino_t				fID;
			uint16				fFormat;
			mode_t				fMode;
			uid_t				fUID;
			gid_t				fGID;
			struct timespec		fModificationTime;
			nlink_t				fLinkCount;
			off_t				fSize;
			uint32				fData;
				// start block, device number or chunk format
			off_t				fBodyEnd;
				// offset of what follows the inode and its xattrs: the
				// inline tail or the chunk array

			CompressedMap*		fCompressedMap;
			bool				fIsPacked;
				// holds the fragments of other files and is not a vnode

			void*				fFileCache;
};


#endif	// INODE_H
