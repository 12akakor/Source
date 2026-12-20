<!-- SPDX-License-Identifier: MIT -->

# ThorVG 1.1.4 (minimal subset)

Vendored from <https://github.com/thorvg/thorvg> at tag `v1.1.4` for the SVG
data translator. Only the common code, the CPU renderer, the raw loader, and
the SVG loader are included. Threads, SIMD, file I/O, extra image loaders, and
the font loaders are disabled, so external image and font files are ignored
and `<text>` does not render. See `LICENSE` for the MIT license.

Local changes relative to upstream:

- `config.h` is a hand-written replacement for the configuration that upstream
  generates with Meson.
- SPDX identifiers were added to the vendored source files.
- `src/renderer/tvgInitializer.cpp` defines `operator new` and `operator new[]`
  to throw `std::bad_alloc` on allocation failure and to return non-NULL for
  zero-sized allocations.
- `noexcept` was removed from the ThorVG API and implementation (except
  `operator delete`) so allocation failures propagate as `std::bad_alloc` to
  the caller instead of terminating the process. `SVGCore::Render` catches it
  and reports `B_NO_MEMORY`.
