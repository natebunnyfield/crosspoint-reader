# Smaller built-in font tables (upstream `7e1476442`), 2026-12-04

Owner ruling 2026-12-04: take it as its own task, and land it only if every render stays
pixel-identical. It is landed: every render compared below is identical, and the device image is
**404,888 bytes smaller** on `default` with RAM unchanged.

Ported by hand onto `fce17c064` (branch `font-tables`). Upstream's header files were not copied and
no committed header was regenerated: upstream's mechanism is a build-time transform of the
committed headers, and that is what was ported.

## What it does

`lib/EpdFont/scripts/share_builtin_tables.py`, a `pre:` script in `[base]` and `[env:simulator]`,
reads every face `lib/EpdFont/builtinFonts/all.h` includes and writes a packed copy of each, plus
`BuiltinFontTables.generated.h` and `BuiltinFontsShared.generated.h`, into
`.pio/builtin_fonts/<env>/`. Two transforms, both exact:

- **Shared tables.** A table (intervals, kern class maps, sparse kern rows, ligature pairs) whose
  element type and whole initializer match another face's is emitted once in
  `builtin_font_tables::` and the faces alias it. 78 tables are shared across all.h.
- **8-byte glyph records.** `EpdBuiltinGlyph` (8 B) replaces `EpdGlyph` (16 B) for a face whose
  every record fits (`left`/`top` in int8, `dataOffset` in uint16) AND whose `dataLength` equals the
  packed size `EpdFontData::glyphAt` recomputes; otherwise the face keeps its `EpdGlyph` table. So a
  decoded record is the original record field for field, by construction.

Packed: 102 of 120 faces; at 1x, 38 of the 40 faces the device carries. Left unpacked (the script's
own fit check, nothing to do): `notosans_12_regular/bold` (a `dataOffset` above 65535: Noto 12 is
uncompressed), the 2x/3x Libre Franklin UI cuts, and the four `librefranklin_reader_18_*_3x`
(`top` above 127).

The fork's licensed editor faces (PragmataPro, Nitti) are not in all.h; `main.cpp` includes them
straight from `builtinFonts/`, unpacked, as before. The iOS build (simulator repo CMake) does not
run the script and compiles the unpacked headers: the same code with `builtinGlyphs == nullptr`.

`src/main.cpp` includes `BuiltinFontsShared.generated.h` under `CROSSPOINT_PACKED_BUILTIN_FONTS`.
Upstream only `#warning`s when the script did not run; here a non-`SIMULATOR` build **`#error`s**,
so a device image cannot ship unpacked by accident (gate, not paragraph).

## Fork adaptation of the lookup API

The fork's API differs from upstream's (no family glyph fallback; a `GlyphSource` enum for the
notdef box; hi-res companions drawn in device space; SD fonts whose overflow ring is identified by
glyph pointer), so the API was ported, not copied:

- `EpdFont::getGlyph(cp, EpdGlyph& scratch, GlyphSource* = nullptr, uint32_t* index = nullptr)`
  and `getGlyphMetrics(...)` the same. A packed face decodes into `scratch`; any other face returns
  its own table entry or cache pointer, so SD pointer identity (`SdCardFont::isOverflowGlyph`) is
  untouched. The U+FFFD / `'?'` recursion carries `scratch` and `index` through.
- The solid-block synthesis is flagged by `index == GLYPH_INDEX_SOLID` (it used to be pointer
  identity with a caller's `solidFallback`, which a packed glyph in the same scratch would now
  share). Upstream's `GlyphBitmapSource` was not needed: the fork's family has no cross-face
  fallback, so the face is always `getData(style)`.
- `GfxRenderer::getGlyphBitmap(fontData, glyph, glyphIndex)`: compressed faces take the index from
  the lookup instead of `glyph - fontData->glyph`.
- `EpdFontFamily::getGlyph(cp, style)` returns `std::optional<EpdGlyph>` for the metric-only
  callers (space advance, combining marks, the hi-res presence checks, the calendar).
- `FontDecompressor` reads records through `glyphAt`.
- `EpdFontData` became a named struct with `builtinGlyphs` as a defaulted last member, so every
  positional initializer and every designated one in the tests keep their meaning.

**One divergence from upstream:** upstream writes into `$BUILD_DIR/builtin_fonts`. Here the first
`pio run -e simulator` after the `platformio.ini` edit failed with
`'BuiltinFontsShared.generated.h' file not found` (the define was set, so the script had run), and
the second run passed. **The cause is not established.** It is not the checksum clean, which the
adversarial review showed runs before any pre-script (`platformio/run/cli.py`, `clean_build_dir`);
this note first said it was, and that was wrong. The output was moved to
`$PROJECT_WORKSPACE_DIR/builtin_fonts/$PIOENV` (`.pio/builtin_fonts/<env>`), after which all three
envs built first time after a further ini edit. One clean pass is not proof the failure cannot
recur; if it does, the trail starts here.

## Pixel-identity gate

Two harnesses, each with a Now-vs-Now control first.

### 1. Every built-in face, glyph by glyph: `tools/font_tables_gate/`

`run.sh [BASE_REV]` extracts `fce17c064` with `git archive`, builds `gate.cpp` against it with its
committed headers, builds it again against this tree with the packed headers the script writes,
runs both at render scales 1, 2 and 3, and `cmp`s the reports. Through the real `GfxRenderer`,
`EpdFont`, `FontDecompressor`. Per face:

- **G**: every codepoint in its intervals: the record as the renderer sees it and an FNV-1a hash of
  the bitmap bytes `getGlyphBitmap` returns;
- **P**: the whole repertoire laid out in measured, wrapped lines, page by page, drawn in BW,
  GRAYSCALE_LSB and GRAYSCALE_MSB (on a 0x00-cleared buffer, as the firmware does), and BW again
  after `prewarmCache` (the page-buffer bitmap path): framebuffer hash and ink count;
- **V**: SUP and SUB (`renderCharScaled`), rotated CW and CCW, U+2588 and U+25A0 (solid synthesis
  where the face lacks them), U+E000 (replacement or notdef box).

At scale 1 every face is drawn as a face of its own, hi-res tiers included. At scales 2 and 3 each
1x face with a companion at that tier is registered with it (`registerHiResBuiltinFont`), so the
P/V pages exercise the device-space glyph path the simulator and iOS use.

| scale | faces | glyph records | pages | framebuffer draws | ink pixels | base vs port |
|---|---|---|---|---|---|---|
| 1 | 120 | 96,042 | 675 | 2,820 | 123,168,271 | identical (98,863 lines) |
| 2 | 38 pairs | — | 58 | 270 | 36,554,088 | identical |
| 3 | 38 pairs | — | 58 | 270 | 77,365,040 | identical |

Now-vs-Now (baseline binary run twice): identical at all three scales. Every one of the 2,820
scale-1 draws carries ink (none blank).

**Negative control:** with `renderCharImpl` passing `glyphIndex ^ 1` to `getGlyphBitmap`, the
scale-1 report differs on 2,524 lines (2,400 page draws, 96 variant pages, 27 glyph records). The
gate can fail.

### 2. Home, Settings, a reader page: the desktop simulator

`tools/font_tables_gate/sim_screens.sh BIN SD_TEMPLATE OUT` runs the simulator from a fresh copy of
an SD template (one EPUB, `recent.json` naming it, no `fonts/`, so the reader draws with the
built-in Libre Franklin reader face; the log confirms `0 families discovered`) with
`CROSSPOINT_SIM_GRAIN_SEED=7` and `CROSSPOINT_SIM_DEVICE_PIXELS=1`: the book opens at boot (reader
page at 6.0 s), BACK to Home (8.5 s), DOWN x3 + ENTER to Settings (13.5 s).
`sim_diff.py A B` counts differing pixels per screenshot.

| screen | size | Now-vs-Now (baseline) | Now-vs-Now (port) | baseline vs port |
|---|---|---|---|---|
| Home | 960x1600 | 0 | 0 | **0** |
| Settings | 960x1600 | 0 | 0 | **0** |
| Reader page | 960x1600 | 0 | 0 | **0** |

The port binary was confirmed packed: 40 `builtin_font_tables::` symbols in it, 0 in the baseline.
Simulator worktree: crosspoint-simulator `11a68d36` (campaign-b12).

## Sizes (vs `fce17c064`, same worktree, same toolchain)

| env | Flash before | Flash after | delta | firmware.bin delta | RAM before / after |
|---|---|---|---|---|---|
| `default` | 4,869,675 | 4,464,787 | **-404,888** | 4,882,560 -> 4,477,664 (-404,896) | 59,564 / 59,564 |
| `picco` | 4,676,350 | 4,271,622 | **-404,728** | 4,676,864 -> 4,272,128 (-404,736) | 71,960 / 71,960 |
| `simulator` | — | — | — | program 11,538,232 -> 11,110,440 (-427,792) | — |

RAM unchanged confirms the packed descriptors (`withBuiltinGlyphs({...}, glyphs)`, constexpr) are
constant-initialised into flash, not built at startup in DRAM. Upstream measured about 370 KB; the
fork saves more because it carries more 1x faces.

## Tests

- `test/font_decompressor/` (ported, adapted to the fork's family): compressed packed glyphs use the
  lookup's index on the hot-group and page-buffer paths; a compact record decodes every field for
  1-bit and 2-bit; a solid block is flagged by index, not pointer.
- `test/test_builtin_font_tables.py` (upstream's, unchanged): every alias names a table of the same
  type and value; a record out of range keeps the face full-width.
- Updated for the API: `differential_rounding` (adds the solid-index assertion), `malformed_font`,
  `sd_kern_measure/SpacedSignGapTest`, `renderer_bounds`.
- Host suite: 1,089 of 1,089 pass. `python3 test/test_builtin_font_tables.py`: 2 pass.
- Not ported: upstream's `SdCardFontTest.FullWidthRecordsKeep...` (it exercises upstream's SD
  fixture helpers, which differ here); the fork's SD path is untouched by construction (non-packed
  faces return their own pointers) and covered by the existing SD suites.

## Not affected / not needed

- No translation unit added or removed in the firmware, so the simulator's iOS source list does not
  need regenerating.
- No cache version bump: glyph metrics and bitmaps are identical, so no layout changes.

## Re-run

```bash
tools/font_tables_gate/run.sh fce17c064           # glyph gate, scales 1-3
tools/font_tables_gate/sim_screens.sh BASE_BIN TEMPLATE out/base
tools/font_tables_gate/sim_screens.sh PORT_BIN TEMPLATE out/port
python3 tools/font_tables_gate/sim_diff.py out/base out/port
```

Limits: the glyph gate draws each face as a single-style family at a fixed width; the simulator
screens are three screens of one book in one theme, not every activity.
