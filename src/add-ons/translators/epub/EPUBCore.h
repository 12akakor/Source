/*
 * Copyright 2026, The RenkuOS authors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef EPUB_CORE_H
#define EPUB_CORE_H
#include <stddef.h>
#include <stdint.h>
#include <string>
#include <vector>
namespace EPUBCore {
enum {
	STYLE_BOLD = 1, STYLE_ITALIC = 2, STYLE_UNDERLINE = 4,
	STYLE_STRIKEOUT = 8, STYLE_MONO = 16
};
struct StyleRun {
	size_t offset;
	uint8_t flags;
	uint8_t heading;
};
bool IsEPUB(const uint8_t* data, size_t size);
bool ExtractText(const uint8_t* data, size_t size, std::string& text,
	std::vector<StyleRun>* styles = NULL);
}	// namespace EPUBCore
#endif	// EPUB_CORE_H
