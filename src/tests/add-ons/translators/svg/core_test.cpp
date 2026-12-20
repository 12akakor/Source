/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

#include "SVGCore.h"

#include <stdio.h>
#include <string.h>

static int sFailures = 0;


static void
Check(bool condition, const char* what)
{
	if (condition)
		return;
	sFailures++;
	fprintf(stderr, "FAIL: %s\n", what);
}


static SVGCore::Status
Render(const char* svg, SVGCore::Image& image, bool headerOnly = false)
{
	return SVGCore::Render(svg, strlen(svg), &image, headerOnly);
}


static void
CheckPixel(const SVGCore::Image& image, uint32_t x, uint32_t y, uint8_t blue,
	uint8_t green, uint8_t red, uint8_t alpha, const char* what)
{
	if (image.pixels == NULL || x >= image.width || y >= image.height) {
		Check(false, what);
		return;
	}
	const uint8_t* pixel = image.pixels + y * image.stride + x * 4;
	if (pixel[0] == blue && pixel[1] == green && pixel[2] == red
		&& pixel[3] == alpha) {
		return;
	}
	sFailures++;
	fprintf(stderr,
		"FAIL: %s: expected %02x%02x%02x%02x, got %02x%02x%02x%02x\n",
		what, blue, green, red, alpha, pixel[0], pixel[1], pixel[2],
		pixel[3]);
}


static const char* kBasicSVG =
	"<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"4\" height=\"3\" "
	"viewBox=\"0 0 4 3\">"
	"<rect x=\"0\" y=\"0\" width=\"2\" height=\"3\" fill=\"#ff0000\"/>"
	"<rect x=\"2\" y=\"0\" width=\"2\" height=\"3\" fill=\"#00ff00\" "
	"fill-opacity=\"0.5\"/>"
	"</svg>";


static void
TestBasic()
{
	SVGCore::Image image;
	Check(Render(kBasicSVG, image) == SVGCore::kOk, "basic SVG renders");
	Check(image.width == 4 && image.height == 3 && image.stride == 16
		&& image.pixels != NULL, "basic dimensions");
	CheckPixel(image, 0, 0, 0x00, 0x00, 0xff, 0xff,
		"red pixel in B_RGBA32 byte order");
	CheckPixel(image, 2, 0, 0x00, 0xff, 0x00, 0x80,
		"half-transparent green keeps straight alpha");
}


static void
TestHeaderOnly()
{
	SVGCore::Image image;
	Check(Render(kBasicSVG, image, true) == SVGCore::kOk,
		"header-only render succeeds");
	Check(image.width == 4 && image.height == 3 && image.stride == 16
		&& image.pixels == NULL,
		"header-only reports dimensions without pixels");
}


static void
TestFractionalSize()
{
	const char* svg =
		"<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"2.5\" "
		"height=\"1.2\">"
		"<rect width=\"100%\" height=\"100%\" fill=\"#0000ff\"/>"
		"</svg>";
	SVGCore::Image image;
	Check(Render(svg, image) == SVGCore::kOk,
		"fractional SVG renders");
	Check(image.width == 3 && image.height == 2,
		"fractional dimensions round up");
	CheckPixel(image, 0, 0, 0xff, 0x00, 0x00, 0xff,
		"fractional SVG pixel");
}


static void
TestDocumentFeatures()
{
	const char* document =
		"<?xml version=\"1.0\"?>\n"
		"<!DOCTYPE svg PUBLIC \"-//W3C//DTD SVG 1.1//EN\" "
		"\"http://www.w3.org/Graphics/SVG/1.1/DTD/svg11.dtd\">\n"
		"<!-- a comment -->\n"
		"<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"5\" height=\"5\">"
		"<style>rect { fill: #800080; }</style>"
		"<rect width=\"5\" height=\"5\"/>"
		"</svg>";
	SVGCore::Image image;
	Check(Render(document, image) == SVGCore::kOk,
		"XML declaration, DOCTYPE and CSS render");
	Check(image.width == 5 && image.height == 5,
		"document dimensions");
	CheckPixel(image, 2, 2, 0x80, 0x00, 0x80, 0xff, "CSS fill is purple");

	const char* viewBox =
		"<svg xmlns=\"http://www.w3.org/2000/svg\" viewBox=\"0 0 10 20\">"
		"<rect width=\"10\" height=\"20\" fill=\"#ff0000\"/>"
		"</svg>";
	SVGCore::Image viewBoxImage;
	Check(Render(viewBox, viewBoxImage) == SVGCore::kOk,
		"viewBox-only SVG renders");
	Check(viewBoxImage.width == 10 && viewBoxImage.height == 20,
		"viewBox-only SVG uses its content bounds");
	CheckPixel(viewBoxImage, 5, 10, 0x00, 0x00, 0xff, 0xff,
		"viewBox-only SVG pixel");
}


static void
TestImages()
{
	const char* external =
		"<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"10\" height=\"10\">"
		"<rect width=\"10\" height=\"10\" fill=\"#ff0000\"/>"
		"<image href=\"/etc/passwd\" width=\"10\" height=\"10\"/>"
		"</svg>";
	SVGCore::Image image;
	Check(Render(external, image) == SVGCore::kOk,
		"external image reference is ignored");
	CheckPixel(image, 5, 5, 0x00, 0x00, 0xff, 0xff,
		"external image does not change pixels");

	const char* embedded =
		"<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"10\" height=\"10\">"
		"<image width=\"10\" height=\"10\" "
		"href=\"data:image/svg+xml;base64,"
		"PHN2ZyB4bWxucz0iaHR0cDovL3d3dy53My5vcmcvMjAwMC9zdmciIHdpZHRoPSIxMCIg"
		"aGVpZ2h0PSIxMCI+PHJlY3Qgd2lkdGg9IjEwIiBoZWlnaHQ9IjEwIiBmaWxsPSJi"
		"bHVlIi8+PC9zdmc+\"/>"
		"</svg>";
	SVGCore::Image embeddedImage;
	Check(Render(embedded, embeddedImage) == SVGCore::kOk,
		"embedded SVG image renders");
	CheckPixel(embeddedImage, 5, 5, 0xff, 0x00, 0x00, 0xff,
		"embedded SVG image is blue");

	const char* text =
		"<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"50\" height=\"20\">"
		"<text x=\"1\" y=\"15\" font-size=\"14\" fill=\"black\">Hello</text>"
		"</svg>";
	SVGCore::Image textImage;
	Check(Render(text, textImage) == SVGCore::kOk,
		"text-only SVG renders without fonts");
	CheckPixel(textImage, 5, 5, 0x00, 0x00, 0x00, 0x00,
		"text is skipped without a font loader");
}


static void
TestInvalid()
{
	SVGCore::Image image;
	Check(SVGCore::Render(NULL, 0, &image) == SVGCore::kInvalidData,
		"null input is rejected");
	Check(SVGCore::Render(kBasicSVG, 0, &image) == SVGCore::kInvalidData,
		"empty input is rejected");
	Check(Render("hello world", image) == SVGCore::kInvalidData,
		"garbage is rejected");
	Check(Render("<html><body/></html>", image) == SVGCore::kInvalidData,
		"non-SVG XML is rejected");
	Check(Render("<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"0\" "
		"height=\"10\"><rect width=\"10\" height=\"10\" fill=\"red\"/>"
		"</svg>", image) == SVGCore::kInvalidData,
		"zero width is rejected");
	Check(Render("<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"-10\" "
		"height=\"-20\"><rect width=\"10\" height=\"20\" fill=\"red\"/>"
		"</svg>", image) == SVGCore::kInvalidData,
		"negative dimensions are rejected");
	Check(Render("<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"nan\" "
		"height=\"inf\"><rect width=\"10\" height=\"20\" fill=\"red\"/>"
		"</svg>", image) == SVGCore::kInvalidData,
		"non-finite dimensions are rejected");
	Check(Render("<svg xmlns=\"http://www.w3.org/2000/svg\" "
		"width=\"100000000\" height=\"100000000\">"
		"<rect width=\"100000000\" height=\"100000000\" fill=\"red\"/>"
		"</svg>", image) == SVGCore::kTooLarge,
		"huge dimensions are rejected");
	Check(Render("<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"65537\" "
		"height=\"1\"><rect width=\"65537\" height=\"1\" fill=\"red\"/>"
		"</svg>", image) == SVGCore::kTooLarge,
		"a side above the limit is rejected");
	Check(Render("<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"8192\" "
		"height=\"8193\"><rect width=\"8192\" height=\"8193\" fill=\"red\"/>"
		"</svg>", image) == SVGCore::kTooLarge,
		"a pixel count above the limit is rejected");
	Check(SVGCore::Render(kBasicSVG,
		static_cast<size_t>(SVGCore::kMaxInputSize) + 1, &image)
		== SVGCore::kTooLarge, "an input above the size limit is rejected");
}


int
main()
{
	TestBasic();
	TestHeaderOnly();
	TestFractionalSize();
	TestDocumentFeatures();
	TestImages();
	TestInvalid();

	if (sFailures == 0) {
		printf("core_test: all checks passed\n");
		return 0;
	}

	fprintf(stderr, "core_test: %d check(s) failed\n", sFailures);
	return 1;
}
