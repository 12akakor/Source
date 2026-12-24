/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

// Tests the EPUB add-on next to the one for styled text, which has the text
// files. The arguments are the paths of both add-ons, and of a book that
// epub_core_test wrote and that has no attributes yet. Writes a text file as
// StyledEdit does, and a book made of it, next to that book.

#include <stdio.h>
#include <string.h>

#include <Application.h>
#include <DataIO.h>
#include <File.h>
#include <Font.h>
#include <fs_attr.h>
#include <image.h>
#include <String.h>
#include <TextView.h>
#include <TranslationUtils.h>
#include <Translator.h>
#include <TranslatorFormats.h>
#include <TranslatorRoster.h>


static const uint32 kEPUBFormat = 'EPUB';
static const char* const kText = "Title\n\ncaf\xc3\xa9 bold\n\n\nEnd\n";

static int sFailures = 0;


static void
Check(bool condition, const char* what)
{
	if (!condition) {
		printf("FAIL %s\n", what);
		sFailures++;
	}
}


static status_t
AddTranslatorFile(BTranslatorRoster& roster, const char* path)
{
	image_id image = load_add_on(path);
	if (image < 0)
		return image;

	BTranslator* (*makeNthTranslator)(int32, image_id, uint32, ...);
	status_t status = get_image_symbol(image, "make_nth_translator",
		B_SYMBOL_TYPE_TEXT, (void**)&makeNthTranslator);
	BTranslator* translator = NULL;
	if (status == B_OK) {
		translator = makeNthTranslator(0, image, 0);
		if (translator == NULL)
			status = B_NO_MEMORY;
	}
	// The roster takes over the first reference.
	if (status == B_OK)
		status = roster.AddTranslator(translator);
	if (status != B_OK) {
		if (translator != NULL)
			translator->Release();
		unload_add_on(image);
	}
	return status;
}


static bool
IsEPUB(BTranslatorRoster& roster, BPositionIO& source, uint32 wantType)
{
	translator_info info;
	return roster.Identify(&source, NULL, &info, 0, NULL, wantType) == B_OK
		&& info.type == kEPUBFormat && info.group == B_TRANSLATOR_TEXT
		&& strcmp(info.MIME, "application/epub+zip") == 0;
}


static void
TestIdentify(BTranslatorRoster& roster, BFile& book)
{
	Check(IsEPUB(roster, book, 0), "identify a book");
	Check(IsEPUB(roster, book, B_TRANSLATOR_TEXT), "a book as text");
	Check(IsEPUB(roster, book, B_STYLED_TEXT_FORMAT), "a book as styled text");
	Check(!IsEPUB(roster, book, B_TRANSLATOR_BITMAP), "a book is no bitmap");

	BMemoryIO text("mimetypeapplication/epub+zip, in a text file", 44);
	Check(!IsEPUB(roster, text, 0), "a text file is no book");
	BMemoryIO empty("", (size_t)0);
	Check(!IsEPUB(roster, empty, 0), "an empty file is no book");
}


static void
TestTranslate(BTranslatorRoster& roster, BFile& book)
{
	BMallocIO text;
	Check(roster.Translate(&book, NULL, NULL, &text, B_TRANSLATOR_TEXT) == B_OK
		&& text.BufferLength() == strlen(kText)
		&& memcmp(text.Buffer(), kText, strlen(kText)) == 0, "plain text");

	// what StyledEdit does with a file
	BTextView view("text");
	view.SetStylable(true);
	Check(BTranslationUtils::GetStyledText(&book, &view, &roster) == B_OK
		&& strcmp(view.Text(), kText) == 0, "styled text");
	BFont title;
	BFont body;
	BFont bold;
	view.GetFontAndColor(0, &title);
	view.GetFontAndColor(strstr(kText, "caf") - kText, &body);
	view.GetFontAndColor(strstr(kText, "bold") - kText, &bold);
	Check(title.Size() > body.Size() && (title.Face() & B_BOLD_FACE) != 0,
		"the font of a heading");
	Check((body.Face() & B_BOLD_FACE) == 0 && body.Size() == bold.Size()
		&& (bold.Face() & B_BOLD_FACE) != 0, "the font of bold text");

	// the end of the archive is missing
	char start[200];
	ssize_t size = book.ReadAt(0, start, sizeof(start));
	BMemoryIO cut(start, size > 0 ? size : 0);
	BMallocIO nothing;
	Check(IsEPUB(roster, cut, 0), "identify a cut off book");
	Check(roster.Translate(&cut, NULL, NULL, &nothing, B_TRANSLATOR_TEXT)
		!= B_OK && nothing.BufferLength() == 0, "a cut off book is refused");
}


static void
TestAttributes(BTranslatorRoster& roster, BFile& book)
{
	BString value;
	Check(book.ReadAttrString("META:title", &value) == B_OK
		&& value == "The Caf\xc3\xa9", "the title attribute");
	Check(book.ReadAttrString("META:author", &value) == B_OK
		&& value == "A. One, B. Two", "the author attribute");
	attr_info info;
	Check(book.GetAttrInfo("EPUB:publisher", &info) == B_ENTRY_NOT_FOUND,
		"no attribute without a value");

	value = "Mine";
	Check(book.WriteAttrString("META:title", &value) == B_OK
		&& book.RemoveAttr("META:author") == B_OK, "change the attributes");
	BMallocIO text;
	roster.Translate(&book, NULL, NULL, &text, B_TRANSLATOR_TEXT);
	Check(book.ReadAttrString("META:title", &value) == B_OK && value == "Mine",
		"an edited title is kept");
	Check(book.ReadAttrString("META:author", &value) == B_OK
		&& value == "A. One, B. Two", "a missing author is added");
}


static void
TestWrite(BTranslatorRoster& roster, const char* path)
{
	const char* text = "Intro\n\nOne\ncaf\xc3\xa9 bold\n\nTwo\nend\n";
	BTextView view("text");
	view.SetStylable(true);
	view.SetText(text);
	BFont font;
	view.GetFontAndColor(0, &font);
	float bodySize = font.Size();
	font.SetFace(B_BOLD_FACE);
	int32 bold = strstr(text, "bold") - text;
	view.SetFontAndColor(bold, bold + 4, &font);
	font.SetSize(bodySize * 2);
	int32 one = strstr(text, "One") - text;
	view.SetFontAndColor(one, one + 3, &font);
	int32 two = strstr(text, "Two") - text;
	view.SetFontAndColor(two, two + 3, &font);

	BString name(path);
	name << ".txt";
	BFile file(name, B_READ_WRITE | B_CREATE_FILE | B_ERASE_FILE);
	BString author("A & B");
	Check(BTranslationUtils::WriteStyledEditFile(&view, &file) == B_OK
		&& file.WriteAttrString("META:author", &author) == B_OK,
		"write a StyledEdit file");

	name << ".epub";
	BFile book(name, B_READ_WRITE | B_CREATE_FILE | B_ERASE_FILE);
	translator_info info;
	Check(roster.Identify(&file, NULL, &info, 0, NULL, kEPUBFormat) == B_OK
		&& info.type == B_TRANSLATOR_TEXT, "identify text for a book");
	Check(roster.Translate(&file, &info, NULL, &book, kEPUBFormat) == B_OK
		&& IsEPUB(roster, book, 0), "make a book");
	BString value;
	Check(book.ReadAttrString("META:title", &value) == B_OK && value == "One",
		"the title of the new book");
	Check(book.ReadAttrString("META:author", &value) == B_OK
		&& value == author, "the author of the new book");

	// from the file, and from styled text, which has no attributes
	BMallocIO styled;
	BMallocIO fromStyled;
	Check(roster.Translate(&file, NULL, NULL, &styled, B_STYLED_TEXT_FORMAT)
			== B_OK
		&& roster.Translate(&styled, NULL, NULL, &fromStyled, kEPUBFormat)
			== B_OK, "make a book of styled text");
	BPositionIO* books[] = { &book, &fromStyled };
	for (int i = 0; i < 2; i++) {
		BTextView result("result");
		result.SetStylable(true);
		Check(BTranslationUtils::GetStyledText(books[i], &result, &roster)
				== B_OK
			&& strcmp(result.Text(), "Intro\n\n\nOne\n\ncaf\xc3\xa9 bold\n\n\n"
				"Two\n\nend\n") == 0, "the text of the new book");
		BFont heading;
		result.GetFontAndColor(strstr(result.Text(), "One") - result.Text(),
			&heading);
		result.GetFontAndColor(strstr(result.Text(), "bold") - result.Text(),
			&font);
		Check(heading.Size() == bodySize * 2 && font.Size() == bodySize
			&& (font.Face() & B_BOLD_FACE) != 0, "the fonts of the new book");
	}

	// another program cut the text, but not the styles
	view.SetFontAndColor(0, 5, &font);
	BFile cut(name << ".cut", B_READ_WRITE | B_CREATE_FILE | B_ERASE_FILE);
	BMallocIO cutBook;
	BTextView cutView("cut");
	cutView.SetStylable(true);
	Check(BTranslationUtils::WriteStyledEditFile(&view, &cut) == B_OK
		&& cut.SetSize(3) == B_OK
		&& roster.Translate(&cut, NULL, NULL, &cutBook, kEPUBFormat) == B_OK
		&& BTranslationUtils::GetStyledText(&cutBook, &cutView, &roster)
			== B_OK, "make a book of a cut file");
	cutView.GetFontAndColor(0, &font);
	Check(font.Size() == bodySize, "the text of a cut file is no heading");

	// damaged styled text, and a binary file
	for (size_t i = 0; i < styled.BufferLength(); i++) {
		BMemoryIO cut(styled.Buffer(), i);
		BMallocIO nothing;
		roster.Translate(&cut, NULL, NULL, &nothing, kEPUBFormat);
	}
	Check(!IsEPUB(roster, book, kEPUBFormat), "no book of a book");
	BMemoryIO binary("a\0b", 3);
	Check(roster.Identify(&binary, NULL, &info, 0, NULL, kEPUBFormat) != B_OK,
		"no book of a binary file");
}


int
main(int argc, char** argv)
{
	if (argc != 4) {
		fprintf(stderr, "usage: %s <EPUBTranslator> <STXTTranslator> <book>\n",
			argv[0]);
		return 1;
	}

	BApplication app("application/x-vnd.Renku-epub_translator_test");
	BTranslatorRoster roster;
	BFile book(argv[3], B_READ_ONLY);
	if (AddTranslatorFile(roster, argv[1]) != B_OK
		|| AddTranslatorFile(roster, argv[2]) != B_OK
		|| book.InitCheck() != B_OK) {
		printf("FAIL cannot load the add-ons and the book\n");
		return 1;
	}

	TestIdentify(roster, book);
	TestTranslate(roster, book);
	TestAttributes(roster, book);
	TestWrite(roster, argv[3]);
	if (sFailures == 0)
		printf("epub_translator_test: all checks passed\n");
	return sFailures == 0 ? 0 : 1;
}
