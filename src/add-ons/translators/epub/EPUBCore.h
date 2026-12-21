/*
 * Copyright 2026, The RenkuOS authors.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef EPUB_CORE_H
#define EPUB_CORE_H
#include <stddef.h>
#include <stdint.h>
#include <string>
namespace EPUBCore {
bool IsEPUB(const uint8_t* data, size_t size);
bool ExtractText(const uint8_t* data, size_t size, std::string& text);
}	// namespace EPUBCore
#endif	// EPUB_CORE_H
