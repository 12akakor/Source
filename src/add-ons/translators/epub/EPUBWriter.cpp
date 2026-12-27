/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

#include "EPUBCore.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

#include <algorithm>

#include "ZipWriter.h"


namespace EPUBCore {

namespace {

// A longer chapter continues in another document, as readers are slow with
// large ones. A paragraph is only divided at the second size.
const size_t kDocumentSize = 256 * 1024;
const size_t kMaxDocumentSize = 1024 * 1024;
const int kMaxChapters = 10000;
const size_t kMaxTitleLength = 80;


struct Line {
	size_t	start;
	size_t	end;		// without white space
	size_t	next;
	int		heading;	// if all of the line is one
};


// Finds the line at the position. The run is the one that the last line ended
// in.
Line
GetLine(const std::string& text, const std::vector<Run>& runs, size_t position,
	size_t& run)
{
	Line line;
	line.start = position;
	line.end = std::min(text.find('\n', position), text.size());
	line.next = std::min(line.end + 1, text.size());
	while (line.end > line.start && (uint8_t)text[line.end - 1] <= ' ')
		line.end--;

	while (run + 1 < runs.size() && runs[run + 1].offset <= position)
		run++;
	line.heading = runs.empty() ? 0 : runs[run].heading;
	for (size_t i = run + 1; i < runs.size() && runs[i].offset < line.end; i++) {
		if (runs[i].heading != line.heading)
			line.heading = 0;
	}
	if (line.end == line.start)
		line.heading = 0;
	return line;
}


// The text for XML, without the characters that XML does not have.
std::string
Escape(const std::string& text, size_t start, size_t end)
{
	std::string result;
	while (start < end) {
		char c = text[start];
		size_t length = CharacterLength(text, start);
		if (length == 0) {
			result += "\xef\xbf\xbd";
			length = 1;
		} else if (c == '&')
			result += "&amp;";
		else if (c == '<')
			result += "&lt;";
		else if (c == '>')
			result += "&gt;";
		else if (c == '\r' || c == '\f')
			result += ' ';
		else if (((uint8_t)c >= ' ' || c == '\t')
			&& (length != 3
				|| (memcmp(text.data() + start, "\xef\xbf\xbe", 3) != 0
					&& memcmp(text.data() + start, "\xef\xbf\xbf", 3) != 0)))
			result.append(text, start, length);
		start += length;
	}
	return result;
}


// A title must not be empty.
std::string
EscapeTitle(const std::string& text, const std::string& fallback)
{
	std::string result = Escape(text, 0, text.size());
	return result.find_first_not_of(" \t") == std::string::npos
		? fallback : result;
}


std::string
EscapeStyled(const std::string& text, const std::vector<Run>& runs, size_t run,
	const Line& line)
{
	static const struct {
		int			style;
		const char*	start;
		const char*	end;
	} kTags[] = {
		{ kBold, "<b>", "</b>" }, { kItalic, "<i>", "</i>" },
		{ kUnderline, "<u>", "</u>" }, { kStrikeout, "<s>", "</s>" },
		{ kMonospace, "<code>", "</code>" }
	};
	const int kCount = sizeof(kTags) / sizeof(kTags[0]);

	std::string result;
	for (size_t position = line.start; position < line.end; run++) {
		size_t end = line.end;
		if (run + 1 < runs.size())
			end = std::min(end, runs[run + 1].offset);
		// The styles of a file that another program changed can start anywhere.
		while (end < line.end && ((uint8_t)text[end] & 0xc0) == 0x80)
			end++;
		if (end <= position)
			continue;
		int style = runs.empty() ? 0 : runs[run].style;
		if (line.heading > 0)
			style &= ~kBold;
		for (int i = 0; i < kCount; i++) {
			if ((style & kTags[i].style) != 0)
				result += kTags[i].start;
		}
		result += Escape(text, position, end);
		for (int i = kCount - 1; i >= 0; i--) {
			if ((style & kTags[i].style) != 0)
				result += kTags[i].end;
		}
		position = end;
	}
	return result;
}


std::string
MakeDocument(const std::string& title, const std::string& body)
{
	// The style keeps the spaces and tabs, as StyledEdit does.
	return "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n<!DOCTYPE html>\n"
		"<html xmlns=\"http://www.w3.org/1999/xhtml\" "
		"xmlns:epub=\"http://www.idpf.org/2007/ops\">\n<head><title>" + title
		+ "</title><style>p, h1, h2, h3, h4, h5, h6 { white-space: pre-wrap; }"
		"</style></head>\n<body>\n" + body + "</body>\n</html>\n";
}

}	// namespace


// #pragma mark -


bool
IsPlainText(const std::string& text)
{
	for (size_t i = 0; i < text.size();) {
		uint8_t c = text[i];
		size_t length = CharacterLength(text, i);
		if (length == 0 || c == 0x7f || (c < ' ' && c != '\t' && c != '\n'
				&& c != '\r' && c != '\f'))
			return false;
		i += length;
	}
	return !text.empty();
}


Status
Write(const std::string& text, const std::vector<Run>& runs,
	Metadata& metadata, std::string& book)
{
	if (text.size() > kMaxTextSize)
		return kTooLarge;

	// Look for the first line, the first heading, and the highest level.
	std::string firstLine;
	std::string firstHeading;
	int topLevel = 6;
	size_t run = 0;
	Line line;
	for (size_t i = 0; i < text.size(); i = line.next) {
		line = GetLine(text, runs, i, run);
		std::string& first = line.heading > 0 ? firstHeading : firstLine;
		if (first.empty()) {
			size_t end = line.start;
			for (size_t count = 0; end < line.end && count < kMaxTitleLength;
					count++)
				end += std::max(CharacterLength(text, end), (size_t)1);
			first = text.substr(line.start, end - line.start);
		}
		if (line.heading > 0)
			topLevel = std::min(topLevel, line.heading);
	}
	if (firstLine.empty() && firstHeading.empty())
		return kInvalid;

	std::string& bookTitle = metadata["title"];
	if (bookTitle.empty())
		bookTitle = firstHeading.empty() ? firstLine : firstHeading;
	const std::string title = EscapeTitle(bookTitle, "Untitled");

	ZipWriter archive;
	archive.Add("mimetype", "application/epub+zip", false);
	archive.Add("META-INF/container.xml", "<?xml version=\"1.0\"?>\n"
		"<container version=\"1.0\" "
		"xmlns=\"urn:oasis:names:tc:opendocument:xmlns:container\">\n"
		"<rootfiles><rootfile full-path=\"book.opf\" "
		"media-type=\"application/oebps-package+xml\"/></rootfiles>\n"
		"</container>\n");

	std::string manifest;
	std::string spine;
	std::string contents;
	std::string body;
	std::string chapterTitle = title;
	std::string entry = title;
		// for the table of contents, or empty if a chapter continues
	bool inParagraph = false;
	int documents = 0;
	run = 0;
	for (size_t i = 0; i <= text.size(); i = line.next) {
		bool atEnd = i == text.size();
		if (atEnd) {
			line.start = line.end = i;
			line.next = i + 1;
			line.heading = 0;
		} else
			line = GetLine(text, runs, i, run);

		if (inParagraph && (line.end == line.start || line.heading > 0
				|| body.size() > kMaxDocumentSize)) {
			body += "</p>\n";
			inParagraph = false;
		}

		bool newChapter = line.heading > 0
			&& line.heading <= std::max(topLevel, 2) && documents < kMaxChapters;
		if (!body.empty() && (atEnd || newChapter
				|| (!inParagraph && body.size() > kDocumentSize))) {
			char name[32];
			snprintf(name, sizeof(name), "text%d.xhtml", ++documents);
			archive.Add(name, MakeDocument(chapterTitle, body));
			manifest += std::string("<item id=\"") + name + "\" href=\"" + name
				+ "\" media-type=\"application/xhtml+xml\"/>\n";
			spine += std::string("<itemref idref=\"") + name + "\"/>\n";
			if (!entry.empty()) {
				contents += std::string("<li><a href=\"") + name + "\">" + entry
					+ "</a></li>\n";
			}
			entry.erase();
			body.erase();
		}
		if (newChapter) {
			chapterTitle = entry = EscapeTitle(
				text.substr(line.start, line.end - line.start), title);
		}
		if (line.end == line.start)
			continue;

		std::string styled = EscapeStyled(text, runs, run, line);
		if (line.heading > 0) {
			char tag[] = "h0>";
			tag[1] += line.heading;
			body += std::string("<") + tag + styled + "</" + tag + "\n";
		} else {
			body += inParagraph ? "<br/>" : "<p>";
			body += styled;
			inParagraph = true;
		}
	}

	archive.Add("contents.xhtml", MakeDocument(title,
		"<nav epub:type=\"toc\"><ol>\n" + contents + "</ol></nav>\n"));

	time_t now = time(NULL);
	struct tm utc;
	char modified[32];
	strftime(modified, sizeof(modified), "%Y-%m-%dT%H:%M:%SZ",
		gmtime_r(&now, &utc));
	const std::string& identifier = metadata["identifier"];
	const std::string& creator = metadata["creator"];
	std::string package = "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
		"<package xmlns=\"http://www.idpf.org/2007/opf\" version=\"3.0\" "
		"unique-identifier=\"id\">\n"
		"<metadata xmlns:dc=\"http://purl.org/dc/elements/1.1/\">\n"
		"<dc:identifier id=\"id\">" + Escape(identifier, 0, identifier.size())
		+ "</dc:identifier>\n<dc:title>" + title + "</dc:title>\n"
		// The language is not known.
		"<dc:language>und</dc:language>\n";
	if (!creator.empty()) {
		package += "<dc:creator>" + Escape(creator, 0, creator.size())
			+ "</dc:creator>\n";
	}
	package += std::string("<meta property=\"dcterms:modified\">") + modified
		+ "</meta>\n</metadata>\n<manifest>\n"
		"<item id=\"contents\" href=\"contents.xhtml\" properties=\"nav\" "
		"media-type=\"application/xhtml+xml\"/>\n" + manifest
		+ "</manifest>\n<spine>\n" + spine + "</spine>\n</package>\n";
	archive.Add("book.opf", package);
	book = archive.Data();
	return kOk;
}

}	// namespace EPUBCore
