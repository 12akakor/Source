/*
 * Copyright 2026, The RenkuOS authors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef EPUB_CONFIG_VIEW_H
#define EPUB_CONFIG_VIEW_H
#include <GroupView.h>
class BCheckBox;
class BPopUpMenu;
class TranslatorSettings;
class ConfigView : public BGroupView {
public:
	ConfigView(TranslatorSettings* settings);
	virtual ~ConfigView();
	virtual void AttachedToWindow();
	virtual void MessageReceived(BMessage* message);
private:
	TranslatorSettings* fSettings;
	BPopUpMenu* fChapterSeparatorMenu;
	BPopUpMenu* fFootnotesMenu;
	BCheckBox* fNormalizeWhitespace;
};
#endif	// EPUB_CONFIG_VIEW_H
