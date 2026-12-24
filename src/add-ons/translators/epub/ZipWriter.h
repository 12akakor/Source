/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef ZIP_WRITER_H
#define ZIP_WRITER_H


#include <string.h>

#include <new>
#include <string>

#include <zlib.h>


// Makes a ZIP archive of up to 65535 files and 4 GiB in memory. Throws
// std::bad_alloc.
class ZipWriter {
public:
	ZipWriter()
		:
		fCount(0)
	{
	}

	void Add(const char* name, const std::string& contents, bool deflated = true)
	{
		std::string stored(contents);
		if (deflated) {
			stored.resize(contents.size() + contents.size() / 100 + 100);
			z_stream stream;
			memset(&stream, 0, sizeof(stream));
			if (deflateInit2(&stream, 9, Z_DEFLATED, -MAX_WBITS, 8,
					Z_DEFAULT_STRATEGY) != Z_OK)
				throw std::bad_alloc();
			stream.next_in = (Bytef*)contents.data();
			stream.avail_in = contents.size();
			stream.next_out = (Bytef*)&stored[0];
			stream.avail_out = stored.size();
			deflate(&stream, Z_FINISH);
			stored.resize(stream.total_out);
			deflateEnd(&stream);
		}
		Add(name, contents, stored, deflated);
	}

	void Add(const char* name, const std::string& contents,
		const std::string& stored, bool deflated)
	{
		std::string fields;
		Append(fields, 20, 2);
		Append(fields, 0, 2);
		Append(fields, deflated ? 8 : 0, 2);
		// the time, and the first date there is, January 1, 1980
		Append(fields, 0, 2);
		Append(fields, 0x21, 2);
		Append(fields, crc32(0, (const Bytef*)contents.data(),
			contents.size()), 4);
		Append(fields, stored.size(), 4);
		Append(fields, contents.size(), 4);
		Append(fields, strlen(name), 2);
		Append(fields, 0, 2);

		fDirectory += std::string("PK\1\2\24\0", 6) + fields + std::string(10, '\0');
		Append(fDirectory, fData.size(), 4);
		fDirectory += name;
		fData += "PK\3\4" + fields + name + stored;
		fCount++;
	}

	std::string Data() const
	{
		std::string end("PK\5\6\0\0\0\0", 8);
		Append(end, fCount, 2);
		Append(end, fCount, 2);
		Append(end, fDirectory.size(), 4);
		Append(end, fData.size(), 4);
		Append(end, 0, 2);
		return fData + fDirectory + end;
	}

private:
	static void Append(std::string& data, unsigned long value, int size)
	{
		for (; size > 0; size--, value >>= 8)
			data += (char)(value & 0xff);
	}

	std::string	fData;
	std::string	fDirectory;
	int		fCount;
};


#endif	// ZIP_WRITER_H
