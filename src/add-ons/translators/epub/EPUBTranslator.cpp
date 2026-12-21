/*
 * Copyright 2026, The RenkuOS authors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 *
 * EPUB e-book translator for Haiku/RenkuOS
 */
#include "EPUBTranslator.h"
#include "EPUBCore.h"
#include <ByteOrder.h>
#include <Catalog.h>
#include <Errors.h>
#include <Font.h>
#include <TypeConstants.h>
#include <limits.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <new>
#include <string>
#undef B_TRANSLATION_CONTEXT
#define B_TRANSLATION_CONTEXT "EPUBTranslator"
namespace {
const size_t kMaxInputSize = 128 * 1024 * 1024;
const translation_format sInputFormats[] = {
	{ EPUB_FILE_FORMAT, B_TRANSLATOR_TEXT, 0.8f, 0.8f,
		"application/epub+zip", "EPUB e-book" }
};
const translation_format sOutputFormats[] = {
	{ B_STYLED_TEXT_FORMAT, B_TRANSLATOR_TEXT, 0.8f, 0.8f,
		"text/x-vnd.Be-stxt", "Be styled text file" },
	{ B_TRANSLATOR_TEXT, B_TRANSLATOR_TEXT, 0.8f, 0.8f,
		"text/plain", "Plain text file" }
};
const TranSetting sDefaultSettings[] = {
	{ B_TRANSLATOR_EXT_HEADER_ONLY, TRAN_SETTING_BOOL, false },
	{ B_TRANSLATOR_EXT_DATA_ONLY, TRAN_SETTING_BOOL, false }
};
const uint32 kNumInputFormats = sizeof(sInputFormats) / sizeof(translation_format);
const uint32 kNumOutputFormats = sizeof(sOutputFormats) / sizeof(translation_format);
const uint32 kNumDefaultSettings = sizeof(sDefaultSettings) / sizeof(TranSetting);
status_t ReadSource(BPositionIO* source, std::string& data) {
	off_t size = source->Seek(0, SEEK_END);
	if (size < 0) return (status_t)size;
	if ((uint64_t)size > kMaxInputSize) return B_FILE_TOO_LARGE;
	if (source->Seek(0, SEEK_SET) != 0) return B_ERROR;
	data.resize((size_t)size);
	size_t total = 0;
	while (total < data.size()) {
		ssize_t read = source->Read(&data[total], data.size() - total);
		if (read < 0) return (status_t)read;
		if (read == 0) break;
		total += (size_t)read;
	}
	data.resize(total); return B_OK;
}
status_t WriteAll(BPositionIO* target, const void* data, size_t size) {
	const char* bytes = (const char*)data;
	while (size > 0) {
		ssize_t written = target->Write(bytes, size);
		if (written < 0) return (status_t)written;
		if (written == 0) return B_IO_ERROR;
		bytes += written; size -= (size_t)written;
	}
	return B_OK;
}
template<typename Header>
status_t WriteHeader(BPositionIO* target, Header& header) {
	status_t status = swap_data(B_UINT32_TYPE, &header, sizeof(header),
		B_SWAP_HOST_TO_BENDIAN);
	return status != B_OK ? status : WriteAll(target, &header, sizeof(header));
}
struct FlatRun {
	int32 offset;
	char family[64];
	char style[64];
	float size;
	float shear;
	uint16 face;
	uint8 red, green, blue, alpha;
	uint16 reserved;
};
struct FlatRuns {
	uint32 magic, version;
	int32 count;
};
typedef char FlatRunLayoutCheck[
	sizeof(FlatRun) == 148 && sizeof(FlatRuns) == 12 ? 1 : -1];
void FillFlatRun(FlatRun& run, const EPUBCore::StyleRun& style) {
	memset(&run, 0, sizeof(run));
	BFont font = (style.flags & EPUBCore::STYLE_MONO) ? be_fixed_font
		: be_plain_font;
	uint8 heading = style.heading <= 6 ? style.heading : 0;
	static const float kHeadingScale[] = { 1.0f, 2.0f, 1.6f, 1.4f, 1.2f,
		1.1f, 1.0f };
	if (heading > 0) font.SetSize(font.Size() * kHeadingScale[heading]);
	uint16 face = 0;
	if ((style.flags & EPUBCore::STYLE_BOLD) != 0 || heading > 0)
		face |= B_BOLD_FACE;
	if ((style.flags & EPUBCore::STYLE_ITALIC) != 0) face |= B_ITALIC_FACE;
	if ((style.flags & EPUBCore::STYLE_UNDERLINE) != 0)
		face |= B_UNDERSCORE_FACE;
	if ((style.flags & EPUBCore::STYLE_STRIKEOUT) != 0)
		face |= B_STRIKEOUT_FACE;
	if (face == 0) face = B_REGULAR_FACE;
	font.SetFace(face);
	font_family family; font_style fontStyle;
	font.GetFamilyAndStyle(&family, &fontStyle);
	memcpy(run.family, family, sizeof(family));
	memcpy(run.style, fontStyle, sizeof(fontStyle));
	run.offset = B_HOST_TO_BENDIAN_INT32((int32)style.offset);
	run.size = B_HOST_TO_BENDIAN_FLOAT(font.Size());
	run.shear = B_HOST_TO_BENDIAN_FLOAT(font.Shear());
	run.face = B_HOST_TO_BENDIAN_INT16(face);
	rgb_color color = ui_color(B_PANEL_TEXT_COLOR);
	run.red = color.red; run.green = color.green; run.blue = color.blue;
	run.alpha = 255;
}
status_t WriteStyles(BPositionIO* target, const std::vector<EPUBCore::StyleRun>& styles,
	size_t textSize) {
	if (styles.empty()) return B_OK;
	size_t count = styles.size();
	size_t size = sizeof(FlatRuns) + count * sizeof(FlatRun);
	uint8_t* buffer = (uint8_t*)malloc(size);
	if (buffer == NULL) return B_NO_MEMORY;
	FlatRuns* array = (FlatRuns*)buffer;
	FlatRun* runs = (FlatRun*)(buffer + sizeof(FlatRuns));
	array->magic = B_HOST_TO_BENDIAN_INT32('Ali!');
	array->version = 0;
	array->count = B_HOST_TO_BENDIAN_INT32((int32)count);
	for (size_t i = 0; i < count; i++) FillFlatRun(runs[i], styles[i]);
	TranslatorStyledTextStyleHeader header;
	memset(&header, 0, sizeof(header));
	header.header.magic = 'STYL';
	header.header.header_size = sizeof(header);
	header.header.data_size = (uint32)size;
	header.apply_offset = 0;
	header.apply_length = (uint32)textSize;
	status_t status = WriteHeader(target, header);
	if (status == B_OK) status = WriteAll(target, buffer, size);
	free(buffer);
	return status;
}
}	// namespace
EPUBTranslator::EPUBTranslator()
	:
	BaseTranslator(B_TRANSLATE("EPUB e-books"),
		B_TRANSLATE("EPUB e-book translator"), EPUB_TRANSLATOR_VERSION,
		sInputFormats, kNumInputFormats, sOutputFormats, kNumOutputFormats,
		"EPUBTranslator_Settings", sDefaultSettings, kNumDefaultSettings,
		B_TRANSLATOR_TEXT, EPUB_FILE_FORMAT)
{
}
EPUBTranslator::~EPUBTranslator() {}
status_t EPUBTranslator::DerivedIdentify(BPositionIO* source,
	const translation_format* /*inFormat*/, BMessage* /*ioExtension*/,
	translator_info* info, uint32 outType)
{
	if (source == NULL || info == NULL) return B_BAD_VALUE;
	if (outType != 0 && outType != B_TRANSLATOR_TEXT
		&& outType != B_STYLED_TEXT_FORMAT) return B_NO_TRANSLATOR;
	std::string data;
	if (ReadSource(source, data) != B_OK
		|| !EPUBCore::IsEPUB((const uint8_t*)data.data(), data.size()))
		return B_NO_TRANSLATOR;
	info->type = EPUB_FILE_FORMAT; info->group = B_TRANSLATOR_TEXT;
	info->quality = sInputFormats[0].quality;
	info->capability = sInputFormats[0].capability;
	strlcpy(info->name, sInputFormats[0].name, sizeof(info->name));
	strlcpy(info->MIME, sInputFormats[0].MIME, sizeof(info->MIME));
	return B_OK;
}
status_t EPUBTranslator::DerivedTranslate(BPositionIO* source,
	const translator_info* /*info*/, BMessage* /*ioExtension*/,
	uint32 outType, BPositionIO* target, int32 /*baseType*/)
{
	if (source == NULL || target == NULL) return B_BAD_VALUE;
	if (outType == 0) outType = B_TRANSLATOR_TEXT;
	if (outType != B_TRANSLATOR_TEXT && outType != B_STYLED_TEXT_FORMAT)
		return B_NO_TRANSLATOR;
	std::string data, text;
	std::vector<EPUBCore::StyleRun> styles;
	status_t status = ReadSource(source, data);
	if (status != B_OK) return status;
	if (!EPUBCore::IsEPUB((const uint8_t*)data.data(), data.size()))
		return B_NO_TRANSLATOR;
	if (!EPUBCore::ExtractText((const uint8_t*)data.data(), data.size(), text,
			&styles))
		return B_BAD_DATA;
	if (outType == B_TRANSLATOR_TEXT)
		return WriteAll(target, text.data(), text.size());
	if (text.size() > (size_t)UINT32_MAX) return B_FILE_TOO_LARGE;
	TranslatorStyledTextStreamHeader streamHeader;
	memset(&streamHeader, 0, sizeof(streamHeader));
	streamHeader.header.magic = B_STYLED_TEXT_FORMAT;
	streamHeader.header.header_size = sizeof(streamHeader);
	streamHeader.header.data_size = 0; streamHeader.version = 100;
	TranslatorStyledTextTextHeader textHeader;
	memset(&textHeader, 0, sizeof(textHeader));
	textHeader.header.magic = B_TRANSLATOR_TEXT;
	textHeader.header.header_size = sizeof(textHeader);
	textHeader.header.data_size = (uint32)text.size();
	textHeader.charset = B_UNICODE_UTF8;
	status = WriteHeader(target, streamHeader);
	if (status != B_OK) return status;
	status = WriteHeader(target, textHeader);
	if (status != B_OK) return status;
	status = WriteAll(target, text.data(), text.size());
	if (status != B_OK) return status;
	return WriteStyles(target, styles, text.size());
}
BTranslator* make_nth_translator(int32 n, image_id /*you*/, uint32 /*flags*/,
	...)
{
	if (n != 0) return NULL;
	return new (std::nothrow) EPUBTranslator();
}
