# Adversarial review: smaller built-in font tables (upstream `7e1476442`), 2026-12-04

One read-only agent, briefed to refute, over the uncommitted port on `fce17c064` (branch
`font-tables`), before the commit. Method and results of the port itself:
`docs/font-tables-2026-12-04.md`.

## Findings

1. **`share_builtin_tables.py` comment gave the wrong cause** (cosmetic). It said PlatformIO's
   checksum clean empties the build dirs after pre-scripts run. It does not: `clean_build_dir` runs
   in `platformio/run/cli.py` before any environment's SCons starts (read and confirmed). **Fixed**:
   the comment and the doc now say the first-build failure was observed and its cause is not
   established; moving the output out of `$BUILD_DIR` stays.
2. **`test/renderer_bounds/RendererBoundsTest.cpp`** (latent, test only): compared two glyph
   pointers from two lookups, which holds only for an unpacked face. **Fixed**: compares fields.
3. **`test/system_font/SystemFontTest.cpp:90`** (latent, test only): `ASSERT_NE(data->glyph,
   nullptr)` would be false for a packed face. Not changed: the host tests compile the committed,
   unpacked headers, where it is true. Would need revisiting only if the tests ever built packed.

No finding that would ship a visible bug or silent wrong output.

## Checked and found clean

- **Scratch lifetime:** every caller of `getGlyph` / `getGlyphMetrics` / `glyphAt` in `lib/` and
  `src/`: the five draw and measure loops, `renderCharImpl`, `renderCharScaled`, `drawnBoxOf`,
  `getTextInkBounds`, `EpdFont::getTextBounds`, the calendar sleep screen. Each does one lookup into
  its own stack scratch and copies what it needs before the next. The hi-res and combining-mark
  checks use the by-value overload, so they cannot clobber the base glyph. `getGlyphMetrics` reads
  the 'M' advance into a local before overwriting scratch. `FontDecompressor::prewarmCache` consumes
  each `decoded` within the same loop pass; `getAlignedOffset` has its own.
- **Index correctness:** no caller still derives an index from a pointer (`glyph - ` searched). Both
  renderers in 1x and device space, `drawnBoxOf` and the decompressor take the index from the lookup
  that found the glyph; the U+FFFD and `'?'` recursion passes it through; the SD miss path sets 0,
  harmless because SD faces have no compressed groups.
- **Solid detection:** the index starts at 0 and is set to `GLYPH_INDEX_SOLID` only in the
  synthesis path; a null glyph is never solid; device-space paths never request it.
- **Direct table reads:** none outside `glyphAt` in `lib/`, `src/`, `freeink-sdk/`. SD faces keep
  their own pointers, so `isOverflowGlyph` still works; packed built-ins have no SD miss context.
  The decompressor's per-face cache key is the descriptor address, and descriptors are never shared.
- **Generator:** descriptor field 8 is `is2Bit` (struct and a real header); range checks match the
  8-byte record's types; the dataLength rule uses the same `is2Bit` as `glyphAt`; a malformed row
  stops the build rather than packing wrongly; shared-table keys include the element type; comment
  and whitespace stripping is safe for comma-separated numbers. all.h's `#if` tier guards survive the
  manifest rewrite.
- **Constant initialization:** with the device's riscv32-esp-elf g++ at -O0 and -Os, the packed
  descriptors land in `.rodata` with no startup initializer (host clang matches; RAM measured
  unchanged on `default` and `picco`).
- **Name clashes:** PragmataPro and Nitti headers use their own prefixes and the `builtinFonts/`
  path; no collision with or shadowing by generated files.
- **Build integration:** every device env gets the script via `[base]` (picco via
  `${base.extra_scripts}`); every simulator env inherits it from `[env:simulator]`; the iOS CMake
  defines `SIMULATOR`, so the `#error` does not fire there; only `main.cpp` includes the font
  headers; stale generated faces are never included because the manifest is rewritten every run.
- **Pixel gate:** the baseline really is `git archive fce17c064` with its own renderer and headers,
  and the port side really includes the generated faces (quoted include, generated dir first), so
  "identical" compares different code. Covers records and bitmap hashes, BW and both gray passes,
  prewarm, SUP/SUB, both rotations, solid blocks, a missing glyph, hi-res at 2x and 3x. Not covered
  by the gate: `drawnBoxOf`, `getTextInkBounds`, SD faces; the first two were read by hand, the
  third does not change.

## Disproved candidates

- Miss-path index 0 reaching the decompressor: SD font data never has compressed groups.
- Hi-res `getGlyph` truthiness changed: old and new fall back identically.
- `withBuiltinGlyphs` moving descriptors to RAM: disproved with the device compiler.
- SD font data carrying a junk compact-table pointer: both SD descriptors are value-initialized and
  the new member defaults to null.
