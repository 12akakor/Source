/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

#include "EPUBTranslator.h"

#include <stdlib.h>
#include <string.h>

#include <algorithm>
#include <map>
#include <new>
#include <string>
#include <vector>

#include <Application.h>
#include <ByteOrder.h>
#include <Catalog.h>
#include <Font.h>
#include <fs_attr.h>
#include <InterfaceDefs.h>
#include <Node.h>
#include <String.h>
#include <TextView.h>
#include <Uuid.h>

#include "ConfigView.h"
#include "EPUBCore.h"


#undef B_TRANSLATION_CONTEXT
#define B_TRANSLATION_CONTEXT "EPUBTranslator"


// The book is read whole.
static const off_t kMaxFileSize = 256 * 1024 * 1024;

static const translation_format sInputFormats[] = {
	{ EPUB_FORMAT, B_TRANSLATOR_TEXT, 0.8f, 0.8f, "application/epub+zip",
		"EPUB book" },
	{ B_STYLED_TEXT_FORMAT, B_TRANSLATOR_TEXT, 0.4f, 0.6f,
		"text/x-vnd.Be-stxt", "Be styled text file" },
	{ B_TRANSLATOR_TEXT, B_TRANSLATOR_TEXT, 0.4f, 0.6f, "text/plain",
		"Plain text file" }
};

static const translation_format sOutputFormats[] = {
	{ B_STYLED_TEXT_FORMAT, B_TRANSLATOR_TEXT, 0.8f, 0.8f,
		"text/x-vnd.Be-stxt", "Be styled text file" },
	{ B_TRANSLATOR_TEXT, B_TRANSLATOR_TEXT, 0.8f, 0.8f, "text/plain",
		"Plain text file" },
	{ EPUB_FORMAT, B_TRANSLATOR_TEXT, 0.4f, 0.6f, "application/epub+zip",
		"EPUB book" }
};

// How much larger than the body text the headings are, by level.
static const float kHeadingSizes[] = { 1, 2, 1.6, 1.4, 1.2, 1.1, 1 };


static bool
IsTextType(uint32 type)
{
	return type == 0 || type == B_TRANSLATOR_TEXT
		|| type == B_STYLED_TEXT_FORMAT;
}


// Reads all of the source from its position on, and leaves it there. The
// caller frees the data.
static status_t
ReadAll(BPositionIO* source, off_t maxSize, char*& data, size_t& size)
{
	off_t start = source->Position();
	off_t end = source->Seek(0, SEEK_END);
	source->Seek(start, SEEK_SET);
	if (start < 0 || end < start)
		return B_IO_ERROR;
	if (end - start > maxSize)
		return B_FILE_TOO_LARGE;
	if (end == start)
		return B_NO_TRANSLATOR;
	size = end - start;
	data = (char*)malloc(size);
	if (data == NULL)
		return B_NO_MEMORY;
	ssize_t bytesRead = source->ReadAt(start, data, size);
	if (bytesRead >= 0 && (size_t)bytesRead == size)
		return B_OK;
	free(data);
	return bytesRead < 0 ? bytesRead : B_IO_ERROR;
}


static bool
IsPlainText(const char* data, size_t size)
{
	return size <= EPUBCore::kMaxTextSize
		&& EPUBCore::IsPlainText(std::string(data, size));
}


template<typename Header>
static status_t
WriteHeader(BPositionIO* target, Header header)
{
	status_t status = swap_data(B_UINT32_TYPE, &header, sizeof(header),
		B_SWAP_HOST_TO_BENDIAN);
	if (status != B_OK)
		return status;
	return target->WriteExactly(&header, sizeof(header));
}


static void
SetRun(text_run& target, const EPUBCore::Run& source)
{
	uint16 face = 0;
	if ((source.style & EPUBCore::kBold) != 0 || source.heading > 0)
		face |= B_BOLD_FACE;
	if ((source.style & EPUBCore::kItalic) != 0)
		face |= B_ITALIC_FACE;
	if ((source.style & EPUBCore::kUnderline) != 0)
		face |= B_UNDERSCORE_FACE;
	if ((source.style & EPUBCore::kStrikeout) != 0)
		face |= B_STRIKEOUT_FACE;

	target.offset = source.offset;
	target.font = (source.style & EPUBCore::kMonospace) != 0
		? *be_fixed_font : *be_plain_font;
	target.font.SetSize(target.font.Size() * kHeadingSizes[source.heading]);
	target.font.SetFace(face != 0 ? face : B_REGULAR_FACE);
	target.color = ui_color(B_DOCUMENT_TEXT_COLOR);
}


static status_t
WriteStyledText(BPositionIO* target, const std::string& text,
	const std::vector<EPUBCore::Run>& runs)
{
	TranslatorStyledTextStreamHeader streamHeader;
	streamHeader.header.magic = B_STYLED_TEXT_FORMAT;
	streamHeader.header.header_size = sizeof(streamHeader);
	streamHeader.header.data_size = 0;
	streamHeader.version = 100;
	status_t status = WriteHeader(target, streamHeader);
	if (status != B_OK)
		return status;

	TranslatorStyledTextTextHeader textHeader;
	textHeader.header.magic = B_TRANSLATOR_TEXT;
	textHeader.header.header_size = sizeof(textHeader);
	textHeader.header.data_size = text.size();
	textHeader.charset = B_UNICODE_UTF8;
	status = WriteHeader(target, textHeader);
	if (status == B_OK)
		status = target->WriteExactly(text.data(), text.size());
	if (status != B_OK)
		return status;

	// Fonts need the app_server. Text without styles is valid, too.
	if (be_app == NULL)
		return B_OK;

	text_run_array* array = BTextView::AllocRunArray(runs.size());
	if (array == NULL)
		return B_NO_MEMORY;
	for (size_t i = 0; i < runs.size(); i++)
		SetRun(array->runs[i], runs[i]);
	int32 size = 0;
	void* flattened = BTextView::FlattenRunArray(array, &size);
	BTextView::FreeRunArray(array);
	if (flattened == NULL)
		return B_NO_MEMORY;

	TranslatorStyledTextStyleHeader styleHeader;
	styleHeader.header.magic = 'STYL';
	styleHeader.header.header_size = sizeof(styleHeader);
	styleHeader.header.data_size = size;
	styleHeader.apply_offset = 0;
	styleHeader.apply_length = text.size();
	status = WriteHeader(target, styleHeader);
	if (status == B_OK)
		status = target->WriteExactly(flattened, size);
	free(flattened);
	return status;
}


// The opposite of SetRun(). A heading is bold, and larger than most of the
// text.
static void
GetRuns(const void* flattened, size_t flattenedSize, size_t textSize,
	std::vector<EPUBCore::Run>& runs)
{
	// Fonts need the app_server.
	if (be_app == NULL)
		return;
	text_run_array* array = BTextView::UnflattenRunArray(flattened,
		flattenedSize, NULL);
	if (array == NULL)
		return;

	try {
		std::map<float, size_t> lengths;
		float bodySize = 0;
		for (int32 i = 0; i < array->count; i++) {
			// The text may have been cut without the styles.
			size_t end = textSize;
			if (i + 1 < array->count)
				end = std::min(end, (size_t)array->runs[i + 1].offset);
			size_t start = array->runs[i].offset;
			if (end <= start)
				continue;
			float size = array->runs[i].font.Size();
			lengths[size] += end - start;
			if (lengths[size] > lengths[bodySize])
				bodySize = size;
		}

		for (int32 i = 0; i < array->count; i++) {
			const BFont& font = array->runs[i].font;
			EPUBCore::Run run = { (size_t)array->runs[i].offset, 0, 0 };
			uint16 face = font.Face();
			if ((face & B_BOLD_FACE) != 0)
				run.style |= EPUBCore::kBold;
			if ((face & B_ITALIC_FACE) != 0)
				run.style |= EPUBCore::kItalic;
			if ((face & B_UNDERSCORE_FACE) != 0)
				run.style |= EPUBCore::kUnderline;
			if ((face & B_STRIKEOUT_FACE) != 0)
				run.style |= EPUBCore::kStrikeout;
			if (font.IsFixed())
				run.style |= EPUBCore::kMonospace;
			// the first level that is not much larger than this
			for (int level = 1; level <= 5 && run.heading == 0
					&& (face & B_BOLD_FACE) != 0; level++) {
				if (font.Size() > bodySize
						* (kHeadingSizes[level] + kHeadingSizes[level + 1]) / 2)
					run.heading = level;
			}
			if (runs.empty() || runs.back().style != run.style
				|| runs.back().heading != run.heading)
				runs.push_back(run);
		}
	} catch (...) {
		BTextView::FreeRunArray(array);
		throw;
	}
	BTextView::FreeRunArray(array);
}


static bool
IsStyledText(const char* data, size_t size)
{
	static const char kHeader[] = "STXT\0\0\0\x10\0\0\0\0\0\0\0\x64";
	return size >= 16 && memcmp(data, kHeader, 16) == 0;
}


static status_t
ReadStyledText(const char* data, size_t size, std::string& text,
	std::vector<EPUBCore::Run>& runs)
{
	TranslatorStyledTextRecordHeader header;
	for (size_t position = 0; size - position >= sizeof(header);) {
		memcpy(&header, data + position, sizeof(header));
		swap_data(B_UINT32_TYPE, &header, sizeof(header),
			B_SWAP_BENDIAN_TO_HOST);
		size_t left = size - position;
		if (header.header_size < sizeof(header) || header.header_size > left
			|| header.data_size > left - header.header_size)
			return B_BAD_DATA;
		position += header.header_size;
		if (header.magic == B_TRANSLATOR_TEXT) {
			if (header.data_size > EPUBCore::kMaxTextSize)
				return B_FILE_TOO_LARGE;
			text.assign(data + position, header.data_size);
		} else if (header.magic == 'STYL')
			GetRuns(data + position, header.data_size, text.size(), runs);
		position += header.data_size;
	}
	return B_OK;
}


// Reads what StyledEdit stores with a text file.
static void
ReadAttributes(BPositionIO* source, size_t textSize,
	std::vector<EPUBCore::Run>& runs, EPUBCore::Metadata& metadata)
{
	BNode* node = dynamic_cast<BNode*>(source);
	if (node == NULL)
		return;

	BString value;
	if (node->ReadAttrString("META:title", &value) == B_OK)
		metadata["title"] = value.String();
	if (node->ReadAttrString("META:author", &value) == B_OK)
		metadata["creator"] = value.String();

	attr_info info;
	if (node->GetAttrInfo("styles", &info) != B_OK || info.size <= 0
		|| info.size > (off_t)EPUBCore::kMaxTextSize)
		return;
	std::string styles;
	styles.resize(info.size);
	if (node->ReadAttr("styles", B_RAW_TYPE, 0, &styles[0], info.size)
			== info.size)
		GetRuns(styles.data(), styles.size(), textSize, runs);
}


// Stores the metadata as attributes of the book, for Tracker and queries.
// Attributes that are there already may have been edited, so they stay.
static void
WriteAttributes(BPositionIO* book, const EPUBCore::Metadata& metadata)
{
	static const struct {
		const char*	element;
		const char*	attribute;
	} kAttributes[] = {
		{ "title", "META:title" },
		{ "creator", "META:author" },
		{ "subject", "META:keyw" },
		{ "publisher", "EPUB:publisher" },
		{ "language", "EPUB:language" },
		{ "date", "EPUB:date" },
		{ "identifier", "EPUB:identifier" }
	};

	BNode* node = dynamic_cast<BNode*>(book);
	if (node == NULL)
		return;

	for (size_t i = 0; i < sizeof(kAttributes) / sizeof(kAttributes[0]); i++) {
		EPUBCore::Metadata::const_iterator found
			= metadata.find(kAttributes[i].element);
		attr_info info;
		if (found == metadata.end() || found->second.empty()
			|| node->GetAttrInfo(kAttributes[i].attribute, &info)
				!= B_ENTRY_NOT_FOUND)
			continue;
		// This fails on a read-only volume or one without attributes, which
		// does not matter for the translation.
		BString value(found->second.c_str());
		node->WriteAttrString(kAttributes[i].attribute, &value);
	}
}


// #pragma mark -


EPUBTranslator::EPUBTranslator()
	:
	BaseTranslator(B_TRANSLATE("EPUB books"), B_TRANSLATE("EPUB translator"),
		EPUB_TRANSLATOR_VERSION,
		sInputFormats, sizeof(sInputFormats) / sizeof(sInputFormats[0]),
		sOutputFormats, sizeof(sOutputFormats) / sizeof(sOutputFormats[0]),
		"EPUBTranslator_Settings", NULL, 0, B_TRANSLATOR_TEXT, EPUB_FORMAT)
{
}


EPUBTranslator::~EPUBTranslator()
{
}


status_t
EPUBTranslator::DerivedIdentify(BPositionIO* source,
	const translation_format* format, BMessage* extension,
	translator_info* info, uint32 outType)
{
	if (!IsTextType(outType) && outType != EPUB_FORMAT)
		return B_NO_TRANSLATOR;

	char header[EPUBCore::kHeaderSize];
	ssize_t size = source->ReadAt(source->Position(), header, sizeof(header));
	if (size < 0)
		return B_NO_TRANSLATOR;

	int32 index = 0;
	if (outType == EPUB_FORMAT) {
		// Text in another encoding is left to the STXT translator, which makes
		// styled text of it.
		index = IsStyledText(header, size) ? 1 : 2;
		if (index == 2) {
			char* data;
			size_t textSize;
			if (ReadAll(source, EPUBCore::kMaxTextSize, data, textSize) != B_OK)
				return B_NO_TRANSLATOR;
			bool isText = false;
			try {
				isText = IsPlainText(data, textSize);
			} catch (...) {
			}
			free(data);
			if (!isText)
				return B_NO_TRANSLATOR;
		}
	} else if (!EPUBCore::IsEPUB((uint8*)header, size))
		return B_NO_TRANSLATOR;

	info->type = sInputFormats[index].type;
	info->group = sInputFormats[index].group;
	info->quality = sInputFormats[index].quality;
	info->capability = sInputFormats[index].capability;
	strlcpy(info->name, sInputFormats[index].name, sizeof(info->name));
	strlcpy(info->MIME, sInputFormats[index].MIME, sizeof(info->MIME));
	return B_OK;
}


static status_t
ToStatus(EPUBCore::Status status)
{
	switch (status) {
		case EPUBCore::kOk:
			return B_OK;
		case EPUBCore::kEncrypted:
			return B_NOT_ALLOWED;
		case EPUBCore::kTooLarge:
			return B_FILE_TOO_LARGE;
		default:
			return B_BAD_DATA;
	}
}


static status_t
ReadBook(BPositionIO* source, const char* data, size_t size, uint32 outType,
	BPositionIO* target)
{
	std::string text;
	std::vector<EPUBCore::Run> runs;
	EPUBCore::Metadata metadata;
	status_t status = ToStatus(EPUBCore::Read((const uint8*)data, size,
		text, runs, metadata));
	// a book inside another file is not described by that file
	if (source->Position() == 0)
		WriteAttributes(source, metadata);
	if (status != B_OK)
		return status;
	return outType == B_STYLED_TEXT_FORMAT
		? WriteStyledText(target, text, runs)
		: target->WriteExactly(text.data(), text.size());
}


static status_t
WriteBook(BPositionIO* source, const char* data, size_t size,
	BPositionIO* target)
{
	std::string text;
	std::vector<EPUBCore::Run> runs;
	EPUBCore::Metadata metadata;
	if (IsStyledText(data, size)) {
		status_t status = ReadStyledText(data, size, text, runs);
		if (status != B_OK)
			return status;
		// The STXT translator takes some binary files for text.
		if (text.find('\0') != std::string::npos)
			return B_BAD_DATA;
	} else if (IsPlainText(data, size)) {
		text.assign(data, size);
		// text inside another file is not described by that file
		if (source->Position() == 0)
			ReadAttributes(source, text.size(), runs, metadata);
	} else
		return B_NO_TRANSLATOR;

	metadata["identifier"] = std::string("urn:uuid:")
		+ BPrivate::BUuid().SetToRandom().ToString().String();
	std::string book;
	status_t status = ToStatus(EPUBCore::Write(text, runs, metadata, book));
	if (status == B_OK)
		status = target->WriteExactly(book.data(), book.size());
	if (status == B_OK)
		WriteAttributes(target, metadata);
	return status;
}


status_t
EPUBTranslator::DerivedTranslate(BPositionIO* source,
	const translator_info* info, BMessage* extension, uint32 outType,
	BPositionIO* target, int32 baseType)
{
	if (!IsTextType(outType) && outType != EPUB_FORMAT)
		return B_NO_TRANSLATOR;

	char* data;
	size_t size;
	status_t status = ReadAll(source, kMaxFileSize, data, size);
	if (status != B_OK)
		return status;

	// When memory runs out, the exception must not reach the application. This
	// does not help with gcc 2, see EPUBCore.h.
	try {
		status = outType == EPUB_FORMAT
			? WriteBook(source, data, size, target)
			: ReadBook(source, data, size, outType, target);
	} catch (...) {
		status = B_NO_MEMORY;
	}
	free(data);
	return status;
}


BView*
EPUBTranslator::NewConfigView(TranslatorSettings* settings)
{
	settings->Release();
	return new(std::nothrow) ConfigView();
}


// #pragma mark -


BTranslator*
make_nth_translator(int32 n, image_id image, uint32 flags, ...)
{
	return n == 0 ? new(std::nothrow) EPUBTranslator() : NULL;
}
