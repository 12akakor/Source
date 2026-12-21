/*
 * Copyright 2026, The RenkuOS authors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#include "ConfigView.h"
#include <Catalog.h>
#include <CheckBox.h>
#include <Font.h>
#include <LayoutBuilder.h>
#include <MenuField.h>
#include <MenuItem.h>
#include <Message.h>
#include <PopUpMenu.h>
#include <StringView.h>
#include <stdio.h>
#include "EPUBTranslator.h"
#include "TranslatorSettings.h"
#undef B_TRANSLATION_CONTEXT
#define B_TRANSLATION_CONTEXT "ConfigView"
namespace {
const uint32 kMsgChapterSeparator = 'epcs';
const uint32 kMsgFootnotes = 'epfn';
const uint32 kMsgNormalize = 'epnm';
void AddOption(BPopUpMenu* menu, uint32 what, const char* label, int32 value,
	int32 current) {
	BMessage* message = new BMessage(what);
	message->AddInt32("value", value);
	BMenuItem* item = new BMenuItem(label, message);
	if (value == current) item->SetMarked(true);
	menu->AddItem(item);
}
}	// namespace
ConfigView::ConfigView(TranslatorSettings* settings)
	:
	BGroupView(B_TRANSLATE("EPUBTranslator Settings"), B_VERTICAL),
	fSettings(settings)
{
	SetViewUIColor(B_PANEL_BACKGROUND_COLOR);
	BStringView* title = new BStringView("title",
		B_TRANSLATE("EPUB e-book translator"));
	title->SetFont(be_bold_font);
	char version[128];
	snprintf(version, sizeof(version), B_TRANSLATE("Version %d.%d.%d"),
		int(B_TRANSLATION_MAJOR_VERSION(EPUB_TRANSLATOR_VERSION)),
		int(B_TRANSLATION_MINOR_VERSION(EPUB_TRANSLATOR_VERSION)),
		int(B_TRANSLATION_REVISION_VERSION(EPUB_TRANSLATOR_VERSION)));
	BStringView* versionView = new BStringView("version", version);
	fChapterSeparatorMenu = new BPopUpMenu(B_TRANSLATE("Chapter separator"));
	int32 chapterSeparator = fSettings->SetGetInt32(
		EPUB_SETTING_CHAPTER_SEPARATOR);
	AddOption(fChapterSeparatorMenu, kMsgChapterSeparator,
		B_TRANSLATE("Blank line"), 0, chapterSeparator);
	AddOption(fChapterSeparatorMenu, kMsgChapterSeparator,
		B_TRANSLATE("Page break (form feed)"), 1, chapterSeparator);
	AddOption(fChapterSeparatorMenu, kMsgChapterSeparator,
		B_TRANSLATE("Horizontal rule (---)"), 2, chapterSeparator);
	BMenuField* chapterField = new BMenuField(
		B_TRANSLATE("Between chapters:"), fChapterSeparatorMenu);
	fFootnotesMenu = new BPopUpMenu(B_TRANSLATE("Footnotes"));
	int32 footnotes = fSettings->SetGetInt32(EPUB_SETTING_FOOTNOTES);
	AddOption(fFootnotesMenu, kMsgFootnotes, B_TRANSLATE("Inline"), 0,
		footnotes);
	AddOption(fFootnotesMenu, kMsgFootnotes,
		B_TRANSLATE("At the end of each chapter"), 1, footnotes);
	AddOption(fFootnotesMenu, kMsgFootnotes, B_TRANSLATE("Filter out"), 2,
		footnotes);
	BMenuField* footnotesField = new BMenuField(
		B_TRANSLATE("Footnotes and endnotes:"), fFootnotesMenu);
	fNormalizeWhitespace = new BCheckBox(
		B_TRANSLATE("Normalize whitespace and blank lines"),
		new BMessage(kMsgNormalize));
	if (fSettings->SetGetBool(EPUB_SETTING_NORMALIZE_WHITESPACE))
		fNormalizeWhitespace->SetValue(B_CONTROL_ON);
	BLayoutBuilder::Group<>(this, B_VERTICAL)
		.SetInsets(B_USE_DEFAULT_SPACING)
		.Add(title)
		.Add(versionView)
		.Add(chapterField)
		.Add(footnotesField)
		.Add(fNormalizeWhitespace)
		.AddGlue();
}
ConfigView::~ConfigView() {
	fSettings->Release();
}
void ConfigView::AttachedToWindow() {
	BGroupView::AttachedToWindow();
	fChapterSeparatorMenu->SetTargetForItems(this);
	fFootnotesMenu->SetTargetForItems(this);
	fNormalizeWhitespace->SetTarget(this);
}
void ConfigView::MessageReceived(BMessage* message) {
	const char* setting = NULL;
	TranSettingType type = TRAN_SETTING_INT32;
	if (message->what == kMsgChapterSeparator)
		setting = EPUB_SETTING_CHAPTER_SEPARATOR;
	else if (message->what == kMsgFootnotes)
		setting = EPUB_SETTING_FOOTNOTES;
	else if (message->what == kMsgNormalize) {
		setting = EPUB_SETTING_NORMALIZE_WHITESPACE;
		type = TRAN_SETTING_BOOL;
	}
	if (setting == NULL) {
		BGroupView::MessageReceived(message);
		return;
	}
	int32 value;
	if (message->FindInt32("value", &value) != B_OK
		&& message->FindInt32("be:value", &value) != B_OK)
		return;
	if (type == TRAN_SETTING_BOOL) {
		bool boolValue = value != 0;
		fSettings->SetGetBool(setting, &boolValue);
	} else {
		if (value < 0 || value > 2) return;
		fSettings->SetGetInt32(setting, &value);
	}
	fSettings->SaveSettings();
}
