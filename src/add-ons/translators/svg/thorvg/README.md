<!-- SPDX-License-Identifier: MIT -->

# ThorVG 1.1.4 (minimal subset)

Vendored from <https://github.com/thorvg/thorvg> at tag `v1.1.4` for the SVG
data translator. `config.h` is the configuration that upstream generates with
Meson.

Only the common code, the CPU renderer, the raw loader, and the SVG loader are
included. Threads, SIMD, file I/O, extra image loaders, and the font loaders
are disabled, so external image and font files are ignored. `<text>` is drawn
with the fonts of the system, see `SVGText.cpp`.

ThorVG is under the MIT license, see `LICENSE`. `tvgSwRle.cpp` also contains
code of the FreeType Project under the FreeType License (FTL), which that file
quotes in full. It asks for a credit, which the settings view gives.

Local changes relative to upstream:

- SPDX identifiers were added to the source files.
- `src/modules/svg`: `svgNodeBudget` limits how many nodes a document can
  expand to. Without it, a document of 2 kB can use up all memory. Lookups by
  id count as well.
- `src/modules/svg`: `SvgDepth` limits nesting to 100 levels. Nodes are handled
  recursively, and Tracker renders thumbnails in a thread with a stack of
  256 kB.
- `src/modules/svg`: an arc with a radius of more than 10,000 times its length
  is a line, clip paths and masks have to be of that type, and broken documents
  no longer append text to a node of another type or use a missing root.
- `src/renderer/cpu_engine`: points are clamped to 524288 pixels from the
  origin, as the fixed point math overflowed beyond that, and strokes with
  points that are not finite are skipped. A path is drawn with at most 100,000
  dashes. A long path with short dashes used up all memory or never ended.
- `src/renderer/tvgLoaderMgr.cpp`: `svgFontLoader` makes the loader of a font by
  its name, in which the SVG loader puts the weight and style as well.
- `src/modules/svg`: `font-size`, `font-family`, `font-style`, and `font` are
  properties like all others, so they work in CSS, `style`, and groups. The runs
  of a text are placed together: `text-anchor` is that of the whole line, and
  spaces between runs stay. Bold text has a font of its own instead of an
  outline, and text can have a stroke. Characters can be given by their number.
- `src/common/tvgStr.cpp`: copying a part of a string took the length of all that
  follows it, which was slow for documents with many texts.
- `src/renderer/cpu_engine/tvgSwRenderer.cpp`: the size of a layer is calculated
  in 64 bits. All layers together take at most 1 GiB, and a document draws at
  most 8 Gi pixels, where an effect counts eight times. Beyond that it throws
  `std::length_error`. The surface of the canvas is remembered, as an exception
  can leave a layer as the active one, which was then freed twice.
- `src/common/tvgStr.cpp` no longer reads INF and NAN and clamps numbers to
  1e9, and `src/common/tvgMath.cpp` measures curves with a relative error.
  The renderer did not end on such values, or overflowed the stack.
- `src/common/tvgCompressor.cpp` indexes the base64 table with an unsigned
  value. Bytes above 127 read outside the table.
- `src/common/tvgAllocator.h` throws `std::bad_alloc` when an allocation
  fails. Upstream returns null, which its callers do not check.
- `noexcept` was removed from the API and its implementation, so that the
  exception reaches `SVGCore::Render()` instead of ending the process.
