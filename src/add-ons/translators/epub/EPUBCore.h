/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef EPUB_CORE_H
#define EPUB_CORE_H


#include <stddef.h>
#include <stdint.h>

#include <string>
#include <vector>


// Reads the text of an EPUB book. Independent of Haiku, so that the host can
// test it. Throws std::bad_alloc.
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

// How much of the file IsEPUB() needs.
const size_t kHeaderSize = 128;

bool IsEPUB(const uint8_t* data, size_t size);
Status Read(const uint8_t* data, size_t size, std::string& text,
	std::vector<Run>& runs);

}	// namespace EPUBCore

#endif	// EPUB_CORE_H
