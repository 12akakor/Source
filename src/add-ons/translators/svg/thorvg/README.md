<!-- SPDX-License-Identifier: MIT -->

# ThorVG 1.1.4 (minimal subset)

Vendored from <https://github.com/thorvg/thorvg> at tag `v1.1.4` for the SVG
data translator. `config.h` is the configuration that upstream generates with
Meson.

Only the common code, the CPU renderer, the raw loader, and the SVG loader are
included. Threads, SIMD, file I/O, extra image loaders, and the font loaders
are disabled, so external image and font files are ignored and `<text>` does
not render. See `LICENSE` for the MIT license.

Local changes relative to upstream:

- SPDX identifiers were added to the source files.
- `src/modules/svg`: `svgNodeBudget` limits how many nodes a document can
  expand to. Without it, a document of 2 kB can use up all memory.
- `src/renderer/cpu_engine`: points are clamped to 524288 pixels from the origin,
  as the fixed point math overflowed beyond that, and a path is drawn with at most 100,000 dashes. A long
  path with short dashes used up all memory or never ended.
- `src/common/tvgStr.cpp` no longer reads INF and NAN and clamps numbers to
  1e9, and `src/common/tvgMath.cpp` measures curves with a relative error.
  The renderer did not end on such values, or overflowed the stack.
- `src/common/tvgCompressor.cpp` indexes the base64 table with an unsigned
  value. Bytes above 127 read outside the table.
- `src/common/tvgAllocator.h` throws `std::bad_alloc` when an allocation
  fails. Upstream returns null, which its callers do not check.
- `noexcept` was removed from the API and its implementation, so that the
  exception reaches `SVGCore::Render()` instead of ending the process.
