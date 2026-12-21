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
struct Options {
	enum {
		SEPARATOR_BLANK = 0, SEPARATOR_PAGE_BREAK = 1, SEPARATOR_RULE = 2,
		FOOTNOTES_INLINE = 0, FOOTNOTES_END = 1, FOOTNOTES_FILTER = 2
	};
	int chapterSeparator;
	int footnoteMode;
	bool normalizeWhitespace;
	int chapter;	// 0 for all chapters, otherwise 1-based spine index
	Options()
		:
		chapterSeparator(SEPARATOR_BLANK),
		footnoteMode(FOOTNOTES_INLINE),
		normalizeWhitespace(false),
		chapter(0)
	{
	}
};
struct TocItem {
	std::string title;
	std::string path;
	int depth;
};
struct BookInfo {
	std::string title;
	std::string author;
	std::string description;
	std::vector<TocItem> toc;
	int chapterCount;
	bool drmProtected;
	BookInfo() : chapterCount(0), drmProtected(false) {}
};
bool IsEPUB(const uint8_t* data, size_t size);
bool Inspect(const uint8_t* data, size_t size, BookInfo& info);
bool ExtractText(const uint8_t* data, size_t size, std::string& text,
	std::vector<StyleRun>* styles = NULL, const Options* options = NULL);
bool ExtractHTML(const uint8_t* data, size_t size, std::string& html,
	const Options* options = NULL);
bool ExtractCover(const uint8_t* data, size_t size, std::string& image,
	std::string& mediaType);
}	// namespace EPUBCore
#endif	// EPUB_CORE_H
