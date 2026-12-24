/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef EPUB_CORE_H
#define EPUB_CORE_H


#include <stddef.h>
#include <stdint.h>

#include <map>
#include <string>
#include <vector>


// Reads the text of an EPUB book, and makes a book of text. Independent of
// Haiku, so that the host can test it. When memory runs out, this throws
// std::bad_alloc, but with gcc 2 its containers end the program.
namespace EPUBCore {

enum {
	kBold		= 1,
	kItalic		= 2,
	kUnderline	= 4,
	kStrikeout	= 8,
	kMonospace	= 16
};

struct Run {
	size_t	offset;
	int		style;
	int		heading;	// 1 to 6, or 0 for body text
};

enum Status {
	kOk,
	kInvalid,
	kEncrypted,
	kTooLarge
};

// The Dublin Core elements of the package by name, such as "title". More than
// one creator or subject is joined with commas.
typedef std::map<std::string, std::string> Metadata;

// How much of the file IsEPUB() needs.
const size_t kHeaderSize = 128;
// less on 32 bit, where the memory of an application runs out sooner
const size_t kMaxTextSize = (sizeof(size_t) > 4 ? 64 : 16) * 1024 * 1024;

bool IsEPUB(const uint8_t* data, size_t size);
// The metadata can be there even if this fails, as for an encrypted book.
Status Read(const uint8_t* data, size_t size, std::string& text,
	std::vector<Run>& runs, Metadata& metadata);

// Whether this is UTF-8 without the control characters of a binary file.
bool IsPlainText(const std::string& text);
// Makes a book of UTF-8 text. An empty line ends a paragraph. A line that is
// all heading is one, and those of the upper levels start a chapter. The
// metadata must have an identifier, and gets a title if it has none.
Status Write(const std::string& text, const std::vector<Run>& runs,
	Metadata& metadata, std::string& book);

// The length of the valid UTF-8 character at the position, or 0.
size_t CharacterLength(const std::string& text, size_t position);

}	// namespace EPUBCore

#endif	// EPUB_CORE_H
