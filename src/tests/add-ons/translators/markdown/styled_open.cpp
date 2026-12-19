/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 *
 * Test images only: opens a file the way StyledEdit does
 * (BTranslationUtils::GetStyledText() with the system roster and no hint)
 * and says whether the text view got the file's bytes unchanged.
 */

#include <Application.h>
#include <File.h>
#include <TextView.h>
#include <TranslationUtils.h>

#include <stdio.h>
#include <string.h>

#include <string>


int
main(int argc, char** argv)
{
	if (argc != 2) {
		fprintf(stderr, "usage: markdown_styled_open <file>\n");
		return 2;
	}
	BApplication application("application/x-vnd.RenkuOS-markdown-styled-open");

	BFile file(argv[1], B_READ_ONLY);
	off_t size;
	if (file.InitCheck() != B_OK || file.GetSize(&size) != B_OK)
		return 2;
	std::string bytes(size, '\0');
	if (file.ReadAt(0, &bytes[0], size) != size)
		return 2;

	BTextView* view = new BTextView(BRect(0, 0, 300, 200), "view",
		BRect(0, 0, 300, 200), B_FOLLOW_NONE);
	status_t status = BTranslationUtils::GetStyledText(&file, view, NULL, NULL);
	std::string text(view->Text(), view->TextLength());
	delete view;
	if (status != B_OK) {
		printf("%s: GetStyledText failed: %s\n", argv[1], strerror(status));
		return 1;
	}
	if (text == bytes) {
		printf("%s: opened unchanged\n", argv[1]);
		return 0;
	}
	printf("%s: opened CHANGED (%zu bytes in the file, %zu in the view)\n",
		argv[1], bytes.size(), text.size());
	return 1;
}
