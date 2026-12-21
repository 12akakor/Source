/*
 * Copyright 2026, The RenkuOS authors.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef EPUB_TRANSLATOR_TEST_H
#define EPUB_TRANSLATOR_TEST_H
#include <TestCase.h>
namespace CppUnit { class Test; }
class EPUBTranslatorTest : public BTestCase {
public:
	static CppUnit::Test* Suite();
	void IdentifyTest();
	void TranslateTest();
	void LoadAddOnTest();
	void OptionsTest();
};
#endif	// EPUB_TRANSLATOR_TEST_H
