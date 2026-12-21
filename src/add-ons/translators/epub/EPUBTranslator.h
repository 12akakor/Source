/*
 * Copyright 2026, The RenkuOS authors.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 *
 * EPUB e-book translator for Haiku/RenkuOS
 */
#ifndef EPUB_TRANSLATOR_H
#define EPUB_TRANSLATOR_H
#include "BaseTranslator.h"
#define EPUB_TRANSLATOR_VERSION B_TRANSLATION_MAKE_VERSION(0, 1, 0)
#define EPUB_FILE_FORMAT 'EPUB'
class EPUBTranslator : public BaseTranslator {
public:
								EPUBTranslator();
	virtual						~EPUBTranslator();
	virtual status_t			DerivedIdentify(BPositionIO* source,
									const translation_format* inFormat, BMessage* ioExtension,
									translator_info* info, uint32 outType);
	virtual status_t			DerivedTranslate(BPositionIO* source,
									const translator_info* info, BMessage* ioExtension,
									uint32 outType, BPositionIO* target, int32 baseType);
};
#endif	// EPUB_TRANSLATOR_H
