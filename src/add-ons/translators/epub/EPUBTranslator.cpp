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
	status_t status = ReadSource(source, data);
	if (status != B_OK) return status;
	if (!EPUBCore::IsEPUB((const uint8_t*)data.data(), data.size()))
		return B_NO_TRANSLATOR;
	if (!EPUBCore::ExtractText((const uint8_t*)data.data(), data.size(), text))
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
	return WriteAll(target, text.data(), text.size());
}
BTranslator* make_nth_translator(int32 n, image_id /*you*/, uint32 /*flags*/,
	...)
{
	if (n != 0) return NULL;
	return new (std::nothrow) EPUBTranslator();
}
