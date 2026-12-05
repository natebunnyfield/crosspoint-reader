# Adversarial review: PSRAM page rendering port (upstream `d22703897`), 2026-12-04

One read-only agent, brief per skill `adversarial-review`, over `git diff origin/main` of branch
`psram-render` (base `f43e26edb`) before commit. It edited nothing, ran no `pio run`, no probes:
its findings are from reading source. Each was then checked by the porting agent as noted.

## Findings

### 1. The gray-plane half is unreachable on the owner's Picco (silent; not a wrong-output bug)

`src/activities/reader/EpubReaderActivity.cpp`: the PSRAM planes live inside
`if (tiledGrayscale)`, and `tiledGrayscale = needsAnyGrayscale && renderer.supportsStripGrayscale()`.
The owner's Picco has the SE0400NQW47 on an SSD2677 (`docs/picco-port-2026-11-05.md`), whose
driver (`freeink-sdk/.../driver/Ssd2677Driver.h:33-36`, "no strip uploads") keeps
`PanelDriver::supportsStripGrayscale()` false (`PanelDriver.h:110`). So every gray pass there takes
the non-tiled `storeBwBuffer` branch; `grayPlanes` is never allocated; the `Gray timing` line never
prints; `deferGray` (which needs `tiledGrayscale`) never fires either. Only the SD prewarm batching
runs on that unit.

**Verified** by the porting agent: grep over the submodule (`supportsStripGrayscale` is overridden
only by the IT8951, LGFX and UC8279 drivers; `FreeInkDisplay.cpp:888-889`). **Upstream behaves the
same:** its SDK at `d22703897` (`de19f154`) returns `stripUploads = false` for the SSD2677, and its
pair code is inside the same `if (tiledGrayscale)`. Not a porting error.

**Action:** kept (faithful to upstream; live on a strip-capable PSRAM panel such as the Picco's
SSD1677 variant). The timing steps in `docs/psram-render-2026-12-04.md` were rewritten to measure
the half that runs (`Idle prewarm: page N in Xms`). Making the SSD2677 strip-capable is an SDK
change: HELD and recorded, not attempted. Residual cost on the SSD2677 unit: one null test per
`drawPixel` and per glyph, flash +3.2 KB.

## Clean list (checked, nothing found)

- **SdCardFont batched/per-glyph switching** (`SdCardFont.cpp` prewarm bitmap loop): reads sorted
  by offset; a glyph over 16 KiB always ends a batch's extension (`end > batchStart + 16K`), so the
  file position after a batch equals `lastBitmapEnd = batchEnd` and the per-glyph seek test stays
  right. Duplicate offsets, zero-length glyphs, the first glyph (batch 0,0) and the retry recursion
  are fine. A batch never reads past its last included glyph (no end-of-file over-read). Error paths
  match the originals. `releaseResidentCaches` is called only from
  `FontCacheManager::releaseSdFontCaches` (WiFi/web start) and `freeAll` only on load error or
  destruction: no per-page alloc/free churn.
- **Plane writers in a gray pass:** every path from `Page::render`/`TextBlock` reaches the planes
  through `drawText` -> `renderCharImpl`/`renderCharScaled` -> `drawPixel` or `drawGlyphBitmap`,
  plus `drawLine` -> `drawPixel`; all pair-aware. Direct framebuffer writers (`drawImage`, the XOR
  in `preserveImagePolarity`) are BW-only or text-only-gated. `fillGlyphRect`, notdef boxes and
  missing solid-block glyphs are BW-only. `drawPixelDevice` is `drawPixel`'s body.
- **`renderMode` checks:** only `drawBitmap`, `DirectPixelWriter` (image paths, excluded from the
  pair by `hasImages()`), `TextAntiAliasing.cpp` and `SleepActivity` (never use the pair target).
- **Glyph fast path:** early return correct when the LSB mask is 0 and the MSB mask is not; 1-bit
  glyphs get 0x02 in both planes; dark-mode `clearBits` equal in both; the fallback lambda wraps a
  block that never returned early.
- **`fillRectImpl` / `clearScreen` / `endStripTarget`:** recursion with the pair cleared; both
  planes cleared; `_grayPairMsb` reset.
- **Whole-height bands:** `glyphIntersectsStrip`, `DirectPixelWriter` origin/rows, `markDirty` and
  `writeGrayscalePlaneStrip(..., 0, gh)` unchanged in meaning; the internal buffered tier already
  wrote whole planes (480 x 100 = 48,000 B fits the SSD1677 `uint16` length).
- **Deferred-pass order:** its BW refresh was blocking, so rendering before `waitRefreshComplete`
  is harmless; cleanup still re-syncs controller RAM.
- **C3 identity:** the `lsbPlaneBuf`/`msbPlaneBuf` refactor allocates under the same conditions,
  order and lifetime; `drawImpl<false>` equals the old `draw`; `HalMemory.h` additions are inline
  and unused; `drawGlyphBitmap`'s signature is unchanged when `GFX_GRAY_PAIR` is 0. (The reviewer
  did not compile; the porting agent's C3 build compiled clean, flash.text -4 B, RAM 0.)
- **Heap gates and PSRAM neighbors:** about 112 KB of 8 MB; neither `buildTickHeapGate`'s floors
  nor `sleepFrame` (`main.cpp`) nor `prerenderBuf` can be starved.
- **Allocation failure and capacity:** a failed allocation leaves `grayPlanes` null, which is
  exactly the old tiers; the capacity check reallocates on growth; orientation is fixed portrait.
- **sticky env** (board JSON defines `BOARD_HAS_PSRAM`): with PSRAM uninitialized,
  `heap_caps_malloc(SPIRAM)` returns null and the old paths run.
- **Simulator:** `heap_caps_malloc`/`heap_caps_free` exist in the simulator's `esp_heap_caps.h`.

## Not covered by this pass

No device run. The reviewer did not look at the SDK display series (another agent's step) or at
whether the SSD2677 could do strip uploads.
