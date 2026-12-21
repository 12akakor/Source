/*
 * Copyright 2026, The RenkuOS authors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#include "EPUBTranslatorTest.h"
#include <cppunit/TestCaller.h>
#include <cppunit/TestSuite.h>
#include <DataIO.h>
#include <Errors.h>
#include <Font.h>
#include <image.h>
#include <Message.h>
#include <OS.h>
#include <string.h>
#include <Translator.h>
#include <TranslatorFormats.h>
#include <TranslatorRoster.h>
#include <string>
#include <vector>
#include "TranslatorTestAddOn.h"
static const char* kTranslatorPath
	= "/boot/home/config/add-ons/Translators/EPUBTranslator";
static const uint32 kEpubFormat = 'EPUB';
static const uint32 kEpubHtmlFormat = 'HTML';
static uint32 Crc32(const std::string& data) {
	uint32 crc = 0xffffffff;
	for (size_t i = 0; i < data.size(); i++) {
		crc ^= (uint8)data[i];
		for (int bit = 0; bit < 8; bit++)
			crc = (crc >> 1) ^ (0xedb88320 & (uint32)-(int)(crc & 1));
	}
	return ~crc;
}
static void Put16(std::string& out, uint16 value) {
	out += (char)(value & 0xff); out += (char)((value >> 8) & 0xff);
}
static void Put32(std::string& out, uint32 value) {
	Put16(out, value & 0xffff); Put16(out, value >> 16);
}
class ZipBuilder {
public:
	void Add(const std::string& name, const std::string& content) {
		Entry entry;
		entry.name = name; entry.offset = fData.size();
		entry.size = content.size(); entry.crc = Crc32(content);
		fEntries.push_back(entry);
		Put32(fData, 0x04034b50); Put16(fData, 20); Put16(fData, 0); Put16(fData, 0);
		Put16(fData, 0); Put16(fData, 0); Put32(fData, entry.crc);
		Put32(fData, entry.size); Put32(fData, entry.size);
		Put16(fData, name.size()); Put16(fData, 0);
		fData += name; fData += content;
	}
	std::string Finish() {
		uint32 cdOffset = fData.size();
		for (size_t i = 0; i < fEntries.size(); i++) {
			const Entry& entry = fEntries[i];
			Put32(fData, 0x02014b50); Put16(fData, 20); Put16(fData, 20);
			Put16(fData, 0); Put16(fData, 0); Put16(fData, 0); Put16(fData, 0);
			Put32(fData, entry.crc); Put32(fData, entry.size); Put32(fData, entry.size);
			Put16(fData, entry.name.size()); Put16(fData, 0); Put16(fData, 0);
			Put16(fData, 0); Put16(fData, 0); Put32(fData, 0);
			Put32(fData, entry.offset); fData += entry.name;
		}
		uint32 cdSize = fData.size() - cdOffset;
		Put32(fData, 0x06054b50); Put16(fData, 0); Put16(fData, 0);
		Put16(fData, fEntries.size()); Put16(fData, fEntries.size());
		Put32(fData, cdSize); Put32(fData, cdOffset); Put16(fData, 0);
		return fData;
	}
private:
	struct Entry { std::string name; uint32 offset, size, crc; };
	std::string fData; std::vector<Entry> fEntries;
};
static std::string BuildEPUB(const char* mimetype = "application/epub+zip") {
	ZipBuilder zip;
	zip.Add("mimetype", mimetype);
	zip.Add("META-INF/container.xml",
		"<?xml version=\"1.0\"?>\n<container version=\"1.0\""
		" xmlns=\"urn:oasis:names:tc:opendocument:xmlns:container\">\n"
		"<rootfiles><rootfile full-path=\"OEBPS/content.opf\""
		" media-type=\"application/oebps-package+xml\"/></rootfiles></container>\n");
	zip.Add("OEBPS/content.opf",
		"<?xml version=\"1.0\"?>\n"
		"<package xmlns=\"http://www.idpf.org/2007/opf\" version=\"2.0\">\n"
		"<metadata><dc:title xmlns:dc=\"http://purl.org/dc/elements/1.1/\">"
		"Test</dc:title></metadata>\n<manifest>\n"
		"<item id=\"nav\" href=\"nav.xhtml\" media-type=\"application/xhtml+xml\" properties=\"nav\"/>\n"
		"<item id=\"c2\" href=\"text/ch%202.xhtml\" media-type=\"application/xhtml+xml\"/>\n"
		"<item id=\"c1\" href=\"text/ch1.xhtml\" media-type=\"application/xhtml+xml\"/>\n"
		"<item id=\"css\" href=\"style.css\" media-type=\"text/css\"/>\n"
		"</manifest>\n"
		"<spine><itemref idref=\"c1\"/><itemref idref=\"c2\"/></spine></package>\n");
	zip.Add("OEBPS/nav.xhtml",
		"<html xmlns=\"http://www.w3.org/1999/xhtml\"><body>"
		"<nav epub:type=\"toc\"><ol>"
		"<li><a href=\"text/ch1.xhtml\">Chapter One</a></li>"
		"<li><a href=\"text/ch%202.xhtml\">Second Chapter</a></li>"
		"</ol></nav></body></html>\n");
	zip.Add("OEBPS/text/ch1.xhtml",
		"<?xml version=\"1.0\" encoding=\"utf-8\"?>\n<!DOCTYPE html>\n"
		"<html xmlns=\"http://www.w3.org/1999/xhtml\">"
		"<head><title>Ignored</title><style>p{color:red}</style></head>"
		"<body>\n<h1>Chapter One</h1>\n"
		"<p>Hello &amp; welcome &#x2014; caf&eacute;.</p>\n"
		"<p>Second <em>paragraph</em> with&nbsp;spaces.</p>\n"
		"<script>bad()</script>\n"
		"<ul><li>Item A</li><li>Item B</li></ul>\n"
		"<pre>line 1\n  line 2</pre>\n</body></html>\n");
	zip.Add("OEBPS/text/ch 2.xhtml", "<html><body>"
		"<p>Chapter two &lt;text&gt;.</p><p>Line one<br/>Line two</p>"
		"<p><img alt=\"Picture\"/> end.</p></body></html>\n");
	return zip.Finish();
}
static std::string Utf16LE(const std::string& text) {
	std::string out;
	out += (char)0xff; out += (char)0xfe;
	for (size_t i = 0; i < text.size(); i++) {
		out += text[i]; out += '\0';
	}
	return out;
}
static std::string BuildFeatureEPUB() {
	ZipBuilder zip;
	zip.Add("mimetype", "application/epub+zip");
	zip.Add("META-INF/container.xml",
		"<?xml version=\"1.0\"?><container version=\"1.0\">"
		"<rootfiles><rootfile full-path=\"OEBPS/content.opf\""
		" media-type=\"application/oebps-package+xml\"/></rootfiles></container>");
	zip.Add("OEBPS/content.opf",
		"<package><manifest>"
		"<item id=\"nav\" href=\"nav.xhtml\" media-type=\"application/xhtml+xml\" properties=\"nav\"/>"
		"<item id=\"f1\" href=\"text/f1.xhtml\" media-type=\"application/xhtml+xml\"/>"
		"<item id=\"skip\" href=\"text/skip.xhtml\" media-type=\"application/xhtml+xml\"/>"
		"<item id=\"f2\" href=\"text/f2.xhtml\" media-type=\"application/xhtml+xml\"/>"
		"</manifest><spine><itemref idref=\"f1\"/>"
		"<itemref idref=\"skip\" linear=\"no\"/>"
		"<itemref idref=\"f2\"/></spine></package>");
	zip.Add("OEBPS/nav.xhtml",
		"<html><body><nav epub:type=\"toc\"><ol>"
		"<li><a href=\"text/f1.xhtml\">Part &amp; One</a><ol>"
		"<li><a href=\"text/f2.xhtml\">Sub</a></li></ol></li>"
		"</ol></nav></body></html>");
	zip.Add("OEBPS/text/f1.xhtml", Utf16LE(
		"<html><body><h1>Part &amp; One</h1>"
		"<p>&nbsp;&CounterClockwiseContourIntegral;&NotEqualTilde; &fjlig;</p>"
		"<p><img alt=\"Pic\"/></p>"
		"<ul><li>One</li><li>Two<ul><li>Sub</li></ul></li></ul>"
		"<ol><li>First</li><li>Second</li></ol>"
		"<table><caption>Cap</caption>"
		"<tr><th>Name</th><th>Val</th></tr>"
		"<tr><td>A</td><td>1</td></tr></table>"
		"</body></html>"));
	zip.Add("OEBPS/text/skip.xhtml",
		"<html><body><p>Hidden</p></body></html>");
	zip.Add("OEBPS/text/f2.xhtml",
		"<html><body><p>Second body.</p></body></html>");
	return zip.Finish();
}
static std::string BuildOptionsEPUB() {
	ZipBuilder zip;
	zip.Add("mimetype", "application/epub+zip");
	zip.Add("META-INF/container.xml",
		"<container><rootfiles><rootfile full-path=\"OEBPS/content.opf\"/>"
		"</rootfiles></container>");
	zip.Add("OEBPS/content.opf",
		"<package><metadata>"
		"<dc:title>Test &amp; Book</dc:title>"
		"<dc:creator>Jane Doe</dc:creator>"
		"<dc:creator>John Roe</dc:creator>"
		"<dc:description>A <b>description</b></dc:description>"
		"</metadata><manifest>"
		"<item id=\"nav\" href=\"nav.xhtml\" media-type=\"application/xhtml+xml\""
		" properties=\"nav\"/>"
		"<item id=\"c1\" href=\"c1.xhtml\" media-type=\"application/xhtml+xml\"/>"
		"<item id=\"c2\" href=\"c2.xhtml\" media-type=\"application/xhtml+xml\"/>"
		"<item id=\"img3\" href=\"cover3.png\" media-type=\"image/png\""
		" properties=\"cover-image\"/>"
		"<item id=\"cover2\" href=\"cover2.jpg\" media-type=\"image/jpeg\"/>"
		"</manifest><meta name=\"cover\" content=\"cover2\"/>"
		"<spine><itemref idref=\"c1\"/><itemref idref=\"c2\"/></spine></package>");
	zip.Add("OEBPS/nav.xhtml",
		"<nav epub:type=\"toc\"><ol><li><a href=\"c1.xhtml\">Chapter One</a></li>"
		"<li><a href=\"c2.xhtml\">Chapter Two</a></li></ol></nav>");
	zip.Add("OEBPS/c1.xhtml",
		"<html><body><p>Sentence<a epub:type=\"noteref\" href=\"#fn1\">1</a>.</p>"
		"<aside id=\"fn1\" epub:type=\"footnote\"><p>Note text.</p></aside>"
		"<pre>a   b\t\tc\n\n\n\nd</pre></body></html>");
	zip.Add("OEBPS/c2.xhtml",
		"<html><body><p>Second chapter body.</p>"
		"<script>bad()</script><style>.x{}</style></body></html>");
	zip.Add("OEBPS/cover3.png", "PNGDATA");
	zip.Add("OEBPS/cover2.jpg", "JPGDATA");
	return zip.Finish();
}
static std::string BuildEncryptedEPUB(const std::string& encryptionXml) {
	ZipBuilder zip;
	zip.Add("mimetype", "application/epub+zip");
	zip.Add("META-INF/container.xml",
		"<container><rootfiles><rootfile full-path=\"content.opf\"/>"
		"</rootfiles></container>");
	zip.Add("content.opf",
		"<package><manifest><item id=\"c1\" href=\"c1.xhtml\""
		" media-type=\"application/xhtml+xml\"/></manifest>"
		"<spine><itemref idref=\"c1\"/></spine></package>");
	zip.Add("c1.xhtml", "<html><body><p>Body text.</p></body></html>");
	zip.Add("META-INF/encryption.xml", encryptionXml);
	return zip.Finish();
}
static std::string BuildCharsetEPUB(bool declared) {
	std::string chapter;
	if (declared)
		chapter += "<?xml version=\"1.0\" encoding=\"windows-1252\"?>";
	chapter += "<html><body><p>Caf";
	chapter += (char)0xe9;
	chapter += " ";
	chapter += (char)0x80;
	chapter += " ";
	chapter += (char)0x93;
	chapter += "quote";
	chapter += (char)0x94;
	chapter += " &#128; &#x80;</p></body></html>";
	ZipBuilder zip;
	zip.Add("mimetype", "application/epub+zip");
	zip.Add("META-INF/container.xml",
		"<container><rootfiles><rootfile full-path=\"content.opf\"/>"
		"</rootfiles></container>");
	zip.Add("content.opf",
		"<package><manifest><item id=\"c1\" href=\"c1.xhtml\""
		" media-type=\"application/xhtml+xml\"/></manifest>"
		"<spine><itemref idref=\"c1\"/></spine></package>");
	zip.Add("c1.xhtml", chapter);
	return zip.Finish();
}
static std::string BuildUTF8BomEPUB() {
	std::string chapter = "\xef\xbb\xbf";
	chapter += "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
		"<html><body><p>Caf\xc3\xa9 \xe2\x82\xac</p></body></html>";
	ZipBuilder zip;
	zip.Add("mimetype", "application/epub+zip");
	zip.Add("META-INF/container.xml",
		"<container><rootfiles><rootfile full-path=\"content.opf\"/>"
		"</rootfiles></container>");
	zip.Add("content.opf",
		"<package><manifest><item id=\"c1\" href=\"c1.xhtml\""
		" media-type=\"application/xhtml+xml\"/></manifest>"
		"<spine><itemref idref=\"c1\"/></spine></package>");
	zip.Add("c1.xhtml", chapter);
	return zip.Finish();
}
static void Configure(BMessage& message, int32 separator = 0,
	int32 footnotes = 0, bool normalize = false)
{
	message.AddInt32("epub:chapter_separator", separator);
	message.AddInt32("epub:footnotes", footnotes);
	message.AddBool("epub:normalize_whitespace", normalize);
}
static std::string MessageString(const BMessage& message, const char* name,
	int32 index = 0)
{
	const char* value = NULL;
	if (message.FindString(name, index, &value) != B_OK || value == NULL)
		return std::string();
	return std::string(value);
}
static void Fill(BMallocIO& io, const std::string& data);
static status_t TranslateBook(BTranslatorRoster* roster, BMallocIO& input,
	const std::string& epub, BMessage* extension, uint32 outType,
	std::string& output)
{
	Fill(input, epub);
	BMallocIO target;
	status_t status = roster->Translate(&input, NULL, extension, &target,
		outType);
	if (status == B_OK) {
		output.assign((const char*)target.Buffer(), target.BufferLength());
	}
	return status;
}
static const std::string& ExpectedText() {
	static const std::string text =
		"Contents\n\nChapter One\nSecond Chapter\n\nChapter One\n\n"
		"Hello & welcome \xe2\x80\x94 caf\xc3\xa9.\n\n"
		"Second paragraph with\xc2\xa0spaces.\n\n"
		"\xe2\x80\xa2 Item A\n\xe2\x80\xa2 Item B\n\n"
		"line 1\n  line 2\n\nSecond Chapter\n\nChapter two <text>.\n\n"
		"Line one\nLine two\n\n[Image: Picture] end.\n";
	return text;
}
static const std::string& ExpectedFeatureText() {
	static const std::string text =
		"Contents\n\nPart & One\n  Sub\n\nPart & One\n\n"
		"\xc2\xa0\xe2\x88\xb3\xe2\x89\x82\xcc\xb8 fj\n\n"
		"[Image: Pic]\n\n"
		"\xe2\x80\xa2 One\n\xe2\x80\xa2 Two\n  \xe2\x80\xa2 Sub\n\n"
		"1. First\n2. Second\n\n"
		"Cap\nName  Val\nA     1\n\n"
		"Sub\n\nSecond body.\n";
	return text;
}
static void Fill(BMallocIO& io, const std::string& data) {
	io.Seek(0, SEEK_SET);
	io.SetSize(0);
	if (!data.empty()) io.Write(data.data(), data.size());
	io.Seek(0, SEEK_SET);
}
// On success the roster owns the translator's initial reference; the add-on
// image stays loaded until the caller unloads it after deleting the roster.
static status_t AddTranslatorFile(BTranslatorRoster* roster, const char* path,
	image_id* _image)
{
	image_id image = load_add_on(path);
	if (image < 0) return (status_t)image;
	BTranslator* (*makeNthTranslator)(int32, image_id, uint32, ...);
	status_t status = get_image_symbol(image, "make_nth_translator",
		B_SYMBOL_TYPE_TEXT, (void**)&makeNthTranslator);
	if (status != B_OK) { unload_add_on(image); return status; }
	BTranslator* translator = makeNthTranslator(0, image, 0);
	if (translator == NULL) { unload_add_on(image); return B_ERROR; }
	status = roster->AddTranslator(translator);
	if (status != B_OK) {
		translator->Release(); unload_add_on(image); return status;
	}
	*_image = image; return B_OK;
}
static uint32 ReadBE32(const uint8* p) {
	return ((uint32)p[0] << 24) | ((uint32)p[1] << 16)
		| ((uint32)p[2] << 8) | (uint32)p[3];
}
static float ReadBEFloat(const uint8* p) {
	uint32 bits = ReadBE32(p);
	float value;
	memcpy(&value, &bits, sizeof(value));
	return value;
}
struct FlatRunView {
	int32 offset;
	uint16 face;
	float size;
	char family[64];
};
static FlatRunView RunAt(const uint8* runs, int32 count, size_t offset) {
	FlatRunView result;
	memset(&result, 0, sizeof(result));
	for (int32 i = 0; i < count; i++) {
		const uint8* p = runs + i * 148;
		int32 runOffset = (int32)ReadBE32(p);
		if ((size_t)runOffset > offset) break;
		result.offset = runOffset;
		result.size = ReadBEFloat(p + 132);
		result.face = (uint16)(((uint16)p[140] << 8) | p[141]);
		memcpy(result.family, p + 4, 64);
		result.family[63] = '\0';
	}
	return result;
}
CppUnit::Test* EPUBTranslatorTest::Suite() {
	CppUnit::TestSuite* suite = new CppUnit::TestSuite();
	typedef CppUnit::TestCaller<EPUBTranslatorTest> TC;
	suite->addTest(new TC("EPUBTranslator IdentifyTest", &EPUBTranslatorTest::IdentifyTest));
	suite->addTest(new TC("EPUBTranslator TranslateTest", &EPUBTranslatorTest::TranslateTest));
	suite->addTest(new TC("EPUBTranslator LoadAddOnTest", &EPUBTranslatorTest::LoadAddOnTest));
	suite->addTest(new TC("EPUBTranslator OptionsTest", &EPUBTranslatorTest::OptionsTest));
	return suite;
}
void EPUBTranslatorTest::IdentifyTest() {
	BTranslatorRoster* roster = new BTranslatorRoster();
	CPPUNIT_ASSERT(roster != NULL);
	image_id image = -1;
	CPPUNIT_ASSERT(AddTranslatorFile(roster, kTranslatorPath, &image) == B_OK);
	std::string epub = BuildEPUB();
	BMallocIO input; Fill(input, epub);
	translator_info info; memset(&info, 0, sizeof(info));
	CPPUNIT_ASSERT(roster->Identify(&input, NULL, &info) == B_OK);
	CheckTranslatorInfo(&info, kEpubFormat, B_TRANSLATOR_TEXT, 0.8f, 0.8f,
		"EPUB e-book", "application/epub+zip");
	NextSubTest();
	Fill(input, BuildEPUB("application/zip"));
	memset(&info, 0, sizeof(info));
	CPPUNIT_ASSERT(roster->Identify(&input, NULL, &info) == B_NO_TRANSLATOR);
	NextSubTest();
	Fill(input, "not an epub");
	memset(&info, 0, sizeof(info));
	CPPUNIT_ASSERT(roster->Identify(&input, NULL, &info) == B_NO_TRANSLATOR);
	delete roster;
	CPPUNIT_ASSERT(unload_add_on(image) == B_OK);
}
void EPUBTranslatorTest::TranslateTest() {
	BTranslatorRoster* roster = new BTranslatorRoster();
	CPPUNIT_ASSERT(roster != NULL);
	image_id image = -1;
	CPPUNIT_ASSERT(AddTranslatorFile(roster, kTranslatorPath, &image) == B_OK);
	std::string epub = BuildEPUB();
	const std::string& expected = ExpectedText();
	BMallocIO input; Fill(input, epub);
	NextSubTest();
	BMallocIO textOutput;
	CPPUNIT_ASSERT(roster->Translate(&input, NULL, NULL, &textOutput,
		B_TRANSLATOR_TEXT) == B_OK);
	std::string plain((const char*)textOutput.Buffer(), textOutput.BufferLength());
	CPPUNIT_ASSERT(plain == expected);
	NextSubTest();
	Fill(input, epub);
	BMallocIO styledOutput;
	CPPUNIT_ASSERT(roster->Translate(&input, NULL, NULL, &styledOutput,
		B_STYLED_TEXT_FORMAT) == B_OK);
	const uint8* buffer = (const uint8*)styledOutput.Buffer();
	size_t size = styledOutput.BufferLength();
	size_t stylesOffset = sizeof(TranslatorStyledTextStreamHeader)
		+ sizeof(TranslatorStyledTextTextHeader) + expected.size();
	CPPUNIT_ASSERT(size > stylesOffset
		+ sizeof(TranslatorStyledTextStyleHeader));
	CPPUNIT_ASSERT(ReadBE32(buffer) == B_STYLED_TEXT_FORMAT);
	CPPUNIT_ASSERT(ReadBE32(buffer + 4) == sizeof(TranslatorStyledTextStreamHeader));
	CPPUNIT_ASSERT(ReadBE32(buffer + 8) == 0);
	CPPUNIT_ASSERT(ReadBE32(buffer + 12) == 100);
	CPPUNIT_ASSERT(ReadBE32(buffer + 16) == B_TRANSLATOR_TEXT);
	CPPUNIT_ASSERT(ReadBE32(buffer + 20) == sizeof(TranslatorStyledTextTextHeader));
	CPPUNIT_ASSERT(ReadBE32(buffer + 24) == expected.size());
	CPPUNIT_ASSERT(ReadBE32(buffer + 28) == B_UNICODE_UTF8);
	CPPUNIT_ASSERT(std::string((const char*)buffer + 32, expected.size()) == expected);
	CPPUNIT_ASSERT(ReadBE32(buffer + stylesOffset) == 'STYL');
	CPPUNIT_ASSERT(ReadBE32(buffer + stylesOffset + 4)
		== sizeof(TranslatorStyledTextStyleHeader));
	uint32 styleDataSize = ReadBE32(buffer + stylesOffset + 8);
	CPPUNIT_ASSERT(ReadBE32(buffer + stylesOffset + 12) == 0);
	CPPUNIT_ASSERT(ReadBE32(buffer + stylesOffset + 16) == expected.size());
	CPPUNIT_ASSERT(size == stylesOffset
		+ sizeof(TranslatorStyledTextStyleHeader) + styleDataSize);
	const uint8* runs = buffer + stylesOffset
		+ sizeof(TranslatorStyledTextStyleHeader);
	CPPUNIT_ASSERT(styleDataSize >= 12);
	CPPUNIT_ASSERT(ReadBE32(runs) == 'Ali!');
	CPPUNIT_ASSERT(ReadBE32(runs + 4) == 0);
	int32 runCount = (int32)ReadBE32(runs + 8);
	CPPUNIT_ASSERT(runCount > 0);
	CPPUNIT_ASSERT(styleDataSize == 12 + (size_t)runCount * 148);
	const uint8* runData = runs + 12;
	FlatRunView contents = RunAt(runData, runCount, 0);
	CPPUNIT_ASSERT((contents.face & B_BOLD_FACE) != 0);
	CPPUNIT_ASSERT(contents.size > be_plain_font->Size());
	FlatRunView italic = RunAt(runData, runCount, expected.find("paragraph"));
	CPPUNIT_ASSERT((italic.face & B_ITALIC_FACE) != 0);
	CPPUNIT_ASSERT((italic.face & B_BOLD_FACE) == 0);
	FlatRunView secondTitle = RunAt(runData, runCount,
		expected.find("Second Chapter\n\nChapter two"));
	CPPUNIT_ASSERT((secondTitle.face & B_BOLD_FACE) != 0);
	CPPUNIT_ASSERT(secondTitle.size > be_plain_font->Size());
	FlatRunView mono = RunAt(runData, runCount, expected.find("line 1"));
	font_family fixedFamily;
	be_fixed_font->GetFamilyAndStyle(&fixedFamily, NULL);
	CPPUNIT_ASSERT(strcmp(mono.family, fixedFamily) == 0);
	NextSubTest();
	Fill(input, BuildFeatureEPUB());
	BMallocIO featureOutput;
	CPPUNIT_ASSERT(roster->Translate(&input, NULL, NULL, &featureOutput,
		B_TRANSLATOR_TEXT) == B_OK);
	std::string feature((const char*)featureOutput.Buffer(),
		featureOutput.BufferLength());
	CPPUNIT_ASSERT(feature == ExpectedFeatureText());
	CPPUNIT_ASSERT(feature.find("Hidden") == std::string::npos);
	NextSubTest();
	Fill(input, "not an epub");
	BMallocIO rejected;
	CPPUNIT_ASSERT(roster->Translate(&input, NULL, NULL, &rejected,
		B_TRANSLATOR_TEXT) != B_OK);
	delete roster;
	CPPUNIT_ASSERT(unload_add_on(image) == B_OK);
}
void EPUBTranslatorTest::OptionsTest() {
	BTranslatorRoster* roster = new BTranslatorRoster();
	CPPUNIT_ASSERT(roster != NULL);
	image_id image = -1;
	CPPUNIT_ASSERT(AddTranslatorFile(roster, kTranslatorPath, &image) == B_OK);
	std::string epub = BuildOptionsEPUB();
	BMallocIO input;
	Fill(input, epub);
	translator_info info;
	memset(&info, 0, sizeof(info));
	BMessage extension;
	extension.AddBool("epub:get_toc", true);
	CPPUNIT_ASSERT(roster->Identify(&input, &extension, &info) == B_OK);
	CPPUNIT_ASSERT(info.capability == 0.8f);
	CPPUNIT_ASSERT(MessageString(extension, "epub:title") == "Test & Book");
	CPPUNIT_ASSERT(MessageString(extension, "epub:author")
		== "Jane Doe, John Roe");
	CPPUNIT_ASSERT(MessageString(extension, "epub:description")
		== "A description");
	CPPUNIT_ASSERT(MessageString(extension, "epub:toc", 0)
		== "Chapter One");
	CPPUNIT_ASSERT(MessageString(extension, "epub:toc", 1)
		== "Chapter Two");
	int32 value = 0;
	CPPUNIT_ASSERT(extension.FindInt32("epub:toc_count", &value) == B_OK
		&& value == 2);
	CPPUNIT_ASSERT(extension.FindInt32("epub:chapter_count", &value) == B_OK
		&& value == 2);
	bool flag = true;
	CPPUNIT_ASSERT(extension.FindBool("epub:drm_protected", &flag) == B_OK
		&& !flag);
	CPPUNIT_ASSERT(extension.FindBool("epub:get_toc", &flag) == B_OK && flag);
	NextSubTest();

	// TOC keys are only added when requested.
	Fill(input, epub);
	memset(&info, 0, sizeof(info));
	BMessage noToc;
	CPPUNIT_ASSERT(roster->Identify(&input, &noToc, &info) == B_OK);
	const char* tocValue = NULL;
	CPPUNIT_ASSERT(noToc.FindString("epub:toc", &tocValue) != B_OK);
	int32 tocCount = 0;
	CPPUNIT_ASSERT(noToc.FindInt32("epub:toc_count", &tocCount) != B_OK);
	NextSubTest();

	// Defaults: inline footnotes, raw whitespace, both chapters.
	const std::string expected =
		"Contents\n\nChapter One\nChapter Two\n\nChapter One\n\n"
		"Sentence[1: Note text.].\n\na   b\t\tc\n\n\n\nd\n\n"
		"Chapter Two\n\nSecond chapter body.\n";
	BMessage defaults;
	Configure(defaults);
	std::string output;
	CPPUNIT_ASSERT(TranslateBook(roster, input, epub, &defaults,
		B_TRANSLATOR_TEXT, output) == B_OK);
	CPPUNIT_ASSERT(output == expected);
	CPPUNIT_ASSERT(defaults.FindInt32("epub:chapter_count", &value) == B_OK
		&& value == 2);
	NextSubTest();

	// Page break separator.
	BMessage pageBreak;
	Configure(pageBreak, 1, 0, false);
	CPPUNIT_ASSERT(TranslateBook(roster, input, epub, &pageBreak,
		B_TRANSLATOR_TEXT, output) == B_OK);
	CPPUNIT_ASSERT(output.find("\n\f\nChapter Two\n\nSecond")
		!= std::string::npos);
	NextSubTest();

	// Horizontal rule separator.
	BMessage rule;
	Configure(rule, 2, 0, false);
	CPPUNIT_ASSERT(TranslateBook(roster, input, epub, &rule,
		B_TRANSLATOR_TEXT, output) == B_OK);
	CPPUNIT_ASSERT(output.find("\n\n---\n\nChapter Two\n\nSecond")
		!= std::string::npos);
	NextSubTest();

	// Footnotes at the end of the chapter.
	BMessage endNotes;
	Configure(endNotes, 0, 1, false);
	CPPUNIT_ASSERT(TranslateBook(roster, input, epub, &endNotes,
		B_TRANSLATOR_TEXT, output) == B_OK);
	CPPUNIT_ASSERT(output.find("Sentence1.\n\na   b\t\tc\n\n\n\nd\n\nNotes\n\n"
		"1. Note text.\n\nChapter Two") != std::string::npos);
	NextSubTest();

	// Footnotes filtered out.
	BMessage filter;
	Configure(filter, 0, 2, false);
	CPPUNIT_ASSERT(TranslateBook(roster, input, epub, &filter,
		B_TRANSLATOR_TEXT, output) == B_OK);
	CPPUNIT_ASSERT(output.find("Sentence.\n\na   b") != std::string::npos);
	CPPUNIT_ASSERT(output.find("Note text") == std::string::npos);
	NextSubTest();

	// Whitespace normalization.
	BMessage normalize;
	Configure(normalize, 0, 0, true);
	CPPUNIT_ASSERT(TranslateBook(roster, input, epub, &normalize,
		B_TRANSLATOR_TEXT, output) == B_OK);
	CPPUNIT_ASSERT(output.find("Sentence[1: Note text.].\n\na b c\n\nd\n\n"
		"Chapter Two") != std::string::npos);
	NextSubTest();

	// Single chapter selection and invalid index.
	BMessage chapter;
	Configure(chapter);
	chapter.AddInt32("epub:chapter", 2);
	CPPUNIT_ASSERT(TranslateBook(roster, input, epub, &chapter,
		B_TRANSLATOR_TEXT, output) == B_OK);
	CPPUNIT_ASSERT(output == "Chapter Two\n\nSecond chapter body.\n");
	BMessage badChapter;
	Configure(badChapter);
	badChapter.AddInt32("epub:chapter", 3);
	CPPUNIT_ASSERT(TranslateBook(roster, input, epub, &badChapter,
		B_TRANSLATOR_TEXT, output) == B_BAD_INDEX);
	NextSubTest();

	// Standalone HTML output.
	BMessage htmlExt;
	Configure(htmlExt);
	CPPUNIT_ASSERT(TranslateBook(roster, input, epub, &htmlExt,
		kEpubHtmlFormat, output) == B_OK);
	CPPUNIT_ASSERT(output.find("<!DOCTYPE html>") == 0);
	CPPUNIT_ASSERT(output.find("<meta charset=\"utf-8\">")
		!= std::string::npos);
	CPPUNIT_ASSERT(output.find("<title>Test &amp; Book</title>")
		!= std::string::npos);
	CPPUNIT_ASSERT(output.find("<style>") != std::string::npos);
	CPPUNIT_ASSERT(output.find("<section class=\"chapter\">")
		!= std::string::npos);
	CPPUNIT_ASSERT(output.find(
		"<h1 class=\"chapter-title\">Chapter One</h1>") != std::string::npos);
	CPPUNIT_ASSERT(output.find("bad()") == std::string::npos
		&& output.find(".x{}") == std::string::npos);
	CPPUNIT_ASSERT(output.find("Sentence<a") != std::string::npos);
	BMessage htmlRule;
	Configure(htmlRule, 2, 0, false);
	CPPUNIT_ASSERT(TranslateBook(roster, input, epub, &htmlRule,
		kEpubHtmlFormat, output) == B_OK);
	CPPUNIT_ASSERT(output.find("<hr class=\"chapter-rule\">")
		!= std::string::npos);
	BMessage htmlChapter;
	Configure(htmlChapter, 0, 0, false);
	htmlChapter.AddInt32("epub:chapter", 2);
	CPPUNIT_ASSERT(TranslateBook(roster, input, epub, &htmlChapter,
		kEpubHtmlFormat, output) == B_OK);
	CPPUNIT_ASSERT(output.find("Second chapter body.") != std::string::npos
		&& output.find("Sentence") == std::string::npos);
	NextSubTest();

	// Bitmap output needs a cover image.
	BMessage bitmapExt;
	Configure(bitmapExt);
	CPPUNIT_ASSERT(TranslateBook(roster, input, BuildFeatureEPUB(), &bitmapExt,
		B_TRANSLATOR_BITMAP, output) == B_BAD_DATA);
	NextSubTest();

	// Charsets: declared Windows-1252, fallback, and UTF-8 BOM.
	const std::string cp1252Expected =
		"Caf\xc3\xa9 \xe2\x82\xac \xe2\x80\x9cquote\xe2\x80\x9d "
		"\xe2\x82\xac \xe2\x82\xac\n";
	std::string charsetBooks[3] = {
		BuildCharsetEPUB(true),
		BuildCharsetEPUB(false),
		BuildUTF8BomEPUB()
	};
	for (int i = 0; i < 3; i++) {
		BMessage charsetExt;
		Configure(charsetExt);
		CPPUNIT_ASSERT(TranslateBook(roster, input, charsetBooks[i],
			&charsetExt, B_TRANSLATOR_TEXT, output) == B_OK);
		if (i == 2)
			CPPUNIT_ASSERT(output == "Caf\xc3\xa9 \xe2\x82\xac\n");
		else
			CPPUNIT_ASSERT(output == cp1252Expected);
	}
	NextSubTest();

	// Font obfuscation is not DRM.
	std::string fontBook = BuildEncryptedEPUB(
		"<encryption xmlns=\"urn:oasis:names:tc:opendocument:xmlns:container\">"
		"<EncryptedData><EncryptionMethod"
		" Algorithm=\"http://www.idpf.org/2008/embedding\"/>"
		"</EncryptedData></encryption>");
	Fill(input, fontBook);
	memset(&info, 0, sizeof(info));
	BMessage fontExt;
	CPPUNIT_ASSERT(roster->Identify(&input, &fontExt, &info) == B_OK);
	CPPUNIT_ASSERT(info.capability == 0.8f);
	CPPUNIT_ASSERT(fontExt.FindBool("epub:drm_protected", &flag) == B_OK
		&& !flag);
	BMessage fontTranslate;
	Configure(fontTranslate);
	CPPUNIT_ASSERT(TranslateBook(roster, input, fontBook, &fontTranslate,
		B_TRANSLATOR_TEXT, output) == B_OK);
	NextSubTest();

	// Encrypted content is detected and rejected.
	std::string drmBook = BuildEncryptedEPUB(
		"<encryption><EncryptedData><EncryptionMethod"
		" Algorithm=\"http://www.w3.org/2001/04/xmlenc#aes256-cbc\"/>"
		"</EncryptedData></encryption>");
	Fill(input, drmBook);
	memset(&info, 0, sizeof(info));
	BMessage drmExt;
	CPPUNIT_ASSERT(roster->Identify(&input, &drmExt, &info) == B_OK);
	CPPUNIT_ASSERT(info.capability == 0.1f);
	CPPUNIT_ASSERT(drmExt.FindBool("epub:drm_protected", &flag) == B_OK
		&& flag);
	BMessage drmText;
	Configure(drmText);
	CPPUNIT_ASSERT(TranslateBook(roster, input, drmBook, &drmText,
		B_TRANSLATOR_TEXT, output) == B_NOT_ALLOWED);
	BMessage drmHtml;
	Configure(drmHtml);
	CPPUNIT_ASSERT(TranslateBook(roster, input, drmBook, &drmHtml,
		kEpubHtmlFormat, output) == B_NOT_ALLOWED);
	BMessage drmBitmap;
	Configure(drmBitmap);
	CPPUNIT_ASSERT(TranslateBook(roster, input, drmBook, &drmBitmap,
		B_TRANSLATOR_BITMAP, output) == B_NOT_ALLOWED);
	NextSubTest();

	// Missing algorithm is treated as DRM.
	std::string missingAlgorithm = BuildEncryptedEPUB(
		"<encryption><EncryptedData></EncryptedData></encryption>");
	Fill(input, missingAlgorithm);
	memset(&info, 0, sizeof(info));
	BMessage missingExt;
	CPPUNIT_ASSERT(roster->Identify(&input, &missingExt, &info) == B_OK);
	CPPUNIT_ASSERT(missingExt.FindBool("epub:drm_protected", &flag) == B_OK
		&& flag);

	delete roster;
	CPPUNIT_ASSERT(unload_add_on(image) == B_OK);
}
static const translation_format kInputFormats[] = {
	{ kEpubFormat, B_TRANSLATOR_TEXT, 0.8f, 0.8f, "application/epub+zip", "EPUB e-book" }
};
static const translation_format kOutputFormats[] = {
	{ B_STYLED_TEXT_FORMAT, B_TRANSLATOR_TEXT, 0.8f, 0.8f,
		"text/x-vnd.Be-stxt", "Be styled text file" },
	{ B_TRANSLATOR_TEXT, B_TRANSLATOR_TEXT, 0.8f, 0.8f,
		"text/plain", "Plain text file" },
	{ kEpubHtmlFormat, B_TRANSLATOR_TEXT, 0.8f, 0.8f,
		"text/html", "HTML document" },
	{ B_TRANSLATOR_BITMAP, B_TRANSLATOR_BITMAP, 0.8f, 0.8f,
		"image/x-be-bitmap", "Be bitmap (cover image)" }
};
void EPUBTranslatorTest::LoadAddOnTest() {
	TranslatorLoadAddOnTest(kTranslatorPath, this,
		kInputFormats, sizeof(kInputFormats) / sizeof(translation_format),
		kOutputFormats, sizeof(kOutputFormats) / sizeof(translation_format),
		B_TRANSLATION_MAKE_VERSION(0, 2, 0));
}
