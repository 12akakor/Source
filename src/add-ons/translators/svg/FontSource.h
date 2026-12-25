/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

#ifndef FONT_SOURCE_H
#define FONT_SOURCE_H

#include "SVGCore.h"

#include <Font.h>
#include <String.h>


// The installed fonts. Needs a BApplication, for its link to the app_server.
class SystemFontSource : public SVGCore::FontSource {
public:
	virtual	void				GetHeight(const Font& font, float* ascent,
									float* descent);
	virtual	bool				GetGlyph(const Font& font, uint32_t code,
									SVGCore::Glyph* glyph);

private:
			BFont				_Find(const Font& font) const;
			bool				_FindFallback(const char* text,
									BFont* font);

			BString				fFallback;
				// the family that had the last missing character
};


#endif	// FONT_SOURCE_H
