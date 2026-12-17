/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

// Test images only: translates a file to a Be bitmap three times, in full,
// with B_TRANSLATOR_EXT_HEADER_ONLY and with B_TRANSLATOR_EXT_DATA_ONLY, and
// writes each result to a file.
// Usage: translator-ext-test <input> <full> <header-only> <data-only>


#include <stdio.h>
#include <string.h>

#include <Application.h>
#include <DataIO.h>
#include <File.h>
#include <TranslatorFormats.h>
#include <TranslatorRoster.h>


static status_t
translate(BFile& input, const char* extension, const char* path)
{
	BMessage ioExtension;
	if (extension != NULL)
		ioExtension.AddBool(extension, true);

	BMallocIO output;
	input.Seek(0, SEEK_SET);
	status_t status = BTranslatorRoster::Default()->Translate(&input, NULL,
		&ioExtension, &output, B_TRANSLATOR_BITMAP);
	if (status != B_OK)
		return status;

	BFile file(path, B_WRITE_ONLY | B_CREATE_FILE | B_ERASE_FILE);
	ssize_t length = output.BufferLength();
	if (file.Write(output.Buffer(), length) != length)
		return B_ERROR;
	return B_OK;
}


int
main(int argc, char** argv)
{
	if (argc != 5) {
		fprintf(stderr, "usage: %s <input> <full> <header-only> <data-only>\n",
			argv[0]);
		return 2;
	}

	BApplication app("application/x-vnd.RenkuOS-translator-ext-test");
	BFile input(argv[1], B_READ_ONLY);
	if (input.InitCheck() != B_OK)
		return 1;

	const char* extensions[] = { NULL, B_TRANSLATOR_EXT_HEADER_ONLY,
		B_TRANSLATOR_EXT_DATA_ONLY };
	for (int i = 0; i < 3; i++) {
		status_t status = translate(input, extensions[i], argv[2 + i]);
		if (status != B_OK) {
			fprintf(stderr, "%s: %s\n",
				extensions[i] != NULL ? extensions[i] : "full", strerror(status));
			return 1;
		}
	}
	return 0;
}
