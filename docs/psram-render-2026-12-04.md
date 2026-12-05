# Faster page rendering with PSRAM (Picco only), ported from upstream `d22703897`

2026-12-04. Owner ruling the same day: TAKE as its own task, with before/after timing on the
Picco. Base: `origin/main` `f43e26edb`. Branch `psram-render`. Ported by hand: the fork's renderer
diverged from upstream's (per-plane glyph masks from `GlyphAaPlanes.h`, deferred anti-aliasing,
next-page prerender), so no hunk applied as-is.

**The speed gain is UNCONFIRMED.** Nothing here ran on a Picco. The steps to measure it are at the
end; the pixel identity and the fallbacks are proved on the host.

**On the owner's Picco only half of it can run** (found by the adversarial review, verified against
the SDK source). The gray-plane half lives inside `renderGrayOverlay`'s `if (tiledGrayscale)`
branch, and `tiledGrayscale` needs `renderer.supportsStripGrayscale()`. His Picco's panel is the
SE0400NQW47 on an **SSD2677** (`docs/picco-port-2026-11-05.md`), whose driver
(`freeink-sdk/libs/display/FreeInkDisplay/src/driver/Ssd2677Driver.h:33-36`) does not override
`supportsStripGrayscale()` (`PanelDriver.h:110`: false). So on that unit every gray pass takes the
non-tiled `storeBwBuffer` branch, `grayPlanes` is never allocated, the `Gray timing` line never
prints, and the text pages are not deferred either (`deferGray` needs `tiledGrayscale`). **This is
upstream's behavior too:** at `d22703897` upstream's SDK (`de19f154`) reports
`stripUploads = false` for the SSD2677 (`GrayscaleCapabilities`), and upstream's pair also sits
inside `if (tiledGrayscale)`. The gray pair runs on a strip-capable PSRAM board (the Picco's
SSD1677 panel variant, which the SDK auto-detects). **What runs on his Picco is the SD prewarm
batching**, and that is what the timing steps below measure. Making the SSD2677 strip-capable is an
SDK change: HELD, not attempted here (the display series is another agent's step). The cost of
the idle half on his unit: one null test per `drawPixel` and a few per glyph (flash +3.2 KB, below).

## What was ported

| upstream piece | fork file | fork shape |
|---|---|---|
| `HalMemory::allocatePsram` + `PsramBuffer` | `lib/hal/HalMemory.h` | header-only (the fork's HalMemory has no `.cpp`); `heap_caps_malloc(MALLOC_CAP_SPIRAM \| MALLOC_CAP_8BIT)`, freed by `heap_caps_free`. Never falls back to internal RAM. |
| SD prewarm read batching | `lib/EpdFont/SdCardFont.{h,cpp}` | as upstream: a 16 KiB PSRAM staging buffer; glyph bitmaps within 1 KiB of each other are read in one SD read and copied out. Freed by `releaseResidentCaches()`/`freeAll()`. |
| `glyphBitmap::drawGrayPair` | `lib/GfxRenderer/GlyphBitmap.h` | `drawPair(..., levels, secondLevels, ...)`: the fork passes BOTH planes' level masks (upstream derives the second from a fixed table, which would be wrong here: the fork's masks depend on AA strength and dark mode). |
| `beginGrayPairTarget`, MSB duplication in `drawPixel`/`fillRectImpl`/`clearScreen` | `lib/GfxRenderer/GfxRenderer.{h,cpp}` | same, plus: `renderCharImpl`'s per-pixel fallback (glyphs partly off the panel) runs once per plane through `forEachGrayPairPlane`, because it picks pixels by plane mask. Upstream's fallback is not plane-split. |
| PSRAM plane pair in the reader | `src/activities/reader/EpubReaderActivity.{h,cpp}` `renderGrayOverlay` | 2 x 48,000 B in PSRAM, allocated on the first gray pass, kept for the reader's lifetime. |

Not ported: upstream's clipping-highlight return value and its EEGO A4 exception (the fork has no
clippings and no EEGO board); `absoluteImageGrayscale` (not in the fork); the benchmark EPUB and the
two Python test edits (clipping tests).

### Where the time goes, and why the fork gains more than upstream's diff suggests

On the Picco a text page in light mode defers its gray pass (plan 2.2,
`docs/lag-reduction-plan-2026-11-07.md`). That pass runs with `overlapRefresh=false`, so before
this port it always took the strip-scratch tier: the page is re-rendered once per 80-row band per
plane, 6 bands x 2 planes = **12 page renders** (culled per band, so each is cheaper than a full
render). With the PSRAM planes, every gray pass takes the buffered tier with one whole-height band,
and a text-only page renders both planes **in one pass** (one glyph decode paints both planes).
That is the mechanism; the Picco number is not measured.

The SD batching changes the prewarm (font scan) step: fewer SD reads per page when the page needs
glyphs not yet cached (the host test measures at least 90 fewer reads for a 100-glyph page).

## Guards (C3 and allocation failure)

- **C3 (X4/X3)**: everything new sits under `GFX_GRAY_PAIR` (`BOARD_HAS_PSRAM` or the host-only
  `CROSSPOINT_FORCE_PSRAM_RENDER`) or `BOARD_HAS_PSRAM`. The C3 envs define neither. Outside the
  guards: `glyphBitmap::draw` became a wrapper over `drawImpl<false>` (an always-inline lambda for
  the paint), and `renderGrayOverlay`'s internal plane buffers became raw pointers over the same
  `makeUniqueNoThrow` owners. Size delta below.
- **Gray planes**: `allocatePsram(2 * planeBytes)`; null leaves `grayPlanes` empty and the pass
  takes the pre-port tiers (internal plane buffers gated by `planeBufFits()`, else the strip
  scratch). The failure logs `LOG_ERR` once per reader (LOG_ERR feeds the RTC crash ring, so not
  once per page) and is retried on the next gray pass.
- **SD staging**: null leaves the glyph-by-glyph read; `LOG_ERR` on the failure. A glyph larger than
  16 KiB takes the per-glyph read inside a batched prewarm.
- **Image pages**: images pick their pixels by render mode (`drawBitmap`, `DirectPixelWriter`), so
  a page with images renders its two planes separately (into the PSRAM buffers, whole height). Only
  text-only pages use the one-pass pair.
- **Heap gates**: `buildTickHeapGate()` reads `HalMemory::getDefaultHeap()`, which on the Picco
  counts PSRAM. The port keeps about 112 KB resident in PSRAM (96,000 B planes + 16 KiB staging)
  out of 8 MB; `ESP.getFreeHeap()`/`getMaxAllocHeap()` (`planeBufFits()`, internal RAM) are not
  touched by PSRAM allocations.
- **sticky env**: its board JSON also defines `BOARD_HAS_PSRAM`; with PSRAM not initialized there,
  `allocatePsram` returns null and the pre-port paths run.

## Pixel gate

Simulator (`crosspoint-simulator` `campaign-b12` `aa37a2fc`, in a scratch worktree), grain seed
pinned (`CROSSPOINT_SIM_GRAIN_SEED=7`, `CROSSPOINT_SIM_DEVICE_PIXELS=1`), Alice's Adventures in
Wonderland (Standard Ebooks) opened at boot: reader page 1 (title page with an image), page 2 (an
image page), page 4 (text only), then Home. Each run from a fresh copy of the SD template.

| comparison | Home | reader 1 | reader 2 | reader 3 |
|---|---|---|---|---|
| Now vs Now (`f43e26edb` twice) | 0 | 0 | 0 | 0 |
| Now vs port (simulator, no PSRAM: guards compiled out) | 0 | 0 | 0 | 0 |
| Now vs port with `CROSSPOINT_FORCE_PSRAM_RENDER` (PSRAM path on, malloc-backed) | 0 | 0 | 0 | 0 |
| forced vs forced (twice) | 0 | 0 | 0 | 0 |
| **negative control**: forced, `drawPair` given the LSB mask for the MSB plane | 0 | 0 | 0 | **25,236** |

The forced run's log shows the paths taken: `planes=psram` on the image pages and
`planes=psram-pair` on the text pages; the last pair render is the one reader 3 captures, which is
why the negative control moves only that screen. The simulator renders the gray pass immediately
(not deferred), through the same `renderGrayOverlay`.

The forced build needs `HalMemory::PsramBuffer`/`allocatePsram` in the simulator's own
`src/HalMemory.h` stand-in; that was added in the scratch worktree only (malloc/free), not
committed to the simulator. A forced simulator build is therefore not reproducible from the
committed simulator without that six-line addition.

## Host tests

- `test/glyph_bitmap/GlyphBitmapTest`: `drawPair` equals two `draw()` calls for every orientation,
  rotation, 1/2-bit, all 16 first-plane masks x two second-plane masks, clear/set, and the band and
  clip cases.
- `test/glyph_bitmap/GlyphGrayPairTest` (new binary, real `GfxRenderer` built with
  `CROSSPOINT_FORCE_PSRAM_RENDER`): 864 cases, one pair render equals the LSB and MSB plane renders
  byte for byte (three AA strengths, dark-mode AA on/off, three fonts including 1-bit, three
  rotations, both inks, positions half off the panel so the per-pixel fallback runs, fast path on
  and off, SUP text, a fill and a line); the BW framebuffer is untouched. The fast-path suite runs
  in the same binary and still passes.
- `test/sd_card_font/SdCardFontPsramTest` (upstream's, the fork's fixtures): same pixels with the
  staging buffer and with every PSRAM allocation failing; batched reads at least 90 fewer; sparse
  pages; a batch crossing the 16 KiB boundary; after `releaseResidentCaches()`.
- Full host suite (`cmake -S test`, scratch build dir): **1,112 of 1,112 pass** (11 disabled or
  skipped by their own design).

## Sizes

ELF sections, `*-elf-size -A`, against `f43e26edb` built in the same worktree and toolchain:

| env | flash.text | flash.rodata | iram0.text | dram0.data + bss | firmware.bin |
|---|---|---|---|---|---|
| `default` (C3) | 2,225,662 -> 2,225,658 (**-4**) | 2,133,080 (0) | 87,518 (0) | 20,865 + 38,704 (0) | 4,480,016 -> 4,480,000 (-16) |
| `picco` | 1,999,436 -> 2,002,268 (**+2,832**) | 2,141,960 -> 2,142,376 (+416) | 100,923 (0) | 29,679 + 42,288 (0) | -- |

C3: no RAM change; the 4 bytes of code come from `renderGrayOverlay`'s buffer refactor or the
`draw()` wrapper inlining slightly differently (both outside the guards); the `.bin` moves 16 bytes
with padding. Picco: no internal-RAM change (the planes and staging are heap, PSRAM, at run time).
`pio run -e default`, `-e picco` and `-e simulator` build with no new warnings. The simulator was
built in scratch worktrees against simulator `campaign-b12` (`aa37a2fc`): the simulator checkout
the worktrees symlink to (`~/src/crosspoint-simulator` on `main`, `6619e5dd`) has no `HalMemory.h`
stand-in, so `pio run -e simulator` fails there for `f43e26edb` itself, before this port.

## Before/after timing on the Picco (owner steps)

No new log line is needed for his unit: the `picco` env builds at `LOG_LEVEL=2`, and both builds
already print, at DBG:

- `Idle prewarm: page N in Xms` (`EpubReaderActivity.cpp`, idle prewarm of the next page while the
  current one rests): the SD glyph read for each page. **This is the comparison number** for the
  SD batching, the half that runs on his panel.
- `Page render: prewarm=..ms bw_render=..ms display=..ms total=..ms`: each turn; `prewarm` is near
  zero on a turn onto a page the idle prewarm already loaded, and carries the SD reads on the
  first page after opening a book.

The new build also adds `Gray timing: planes=psram-pair gray_render=Nms total=Nms` (INF) on every
buffered gray pass. On his SSD2677 Picco it will not appear (see the top of this file); on a
strip-capable PSRAM board it says which path ran (`psram-pair`, `psram`, or `internal` when the
PSRAM allocation failed).

1. Build and flash the BEFORE firmware from a clean worktree (see
   `docs/contributing/device-build-from-a-clean-tree.md` if the build complains):
   ```bash
   cd ~/src/crosspoint-reader
   git fetch origin
   git worktree add ../cp-before f43e26edb
   cd ../cp-before && git submodule update --init
   pio run -e picco -t upload
   ```
2. Capture serial while reading. Open the monitor, then on the Picco open one book (same book,
   SD reading font, size and settings for both runs), go to the same starting page, and turn 20
   pages forward, resting about 2 s on each page so the idle prewarm runs:
   ```bash
   pio device monitor -e picco --rts 0 --dtr 0 | tee ~/picco-before.log
   ```
   (`--rts 0 --dtr 0`: opening the port otherwise resets the chip, per
   `docs/picco-port-2026-11-05.md`.) Ctrl-C when done.
3. Flash the AFTER firmware (the `psram-render` commit on `main`) the same way, in
   `../cp-after`, and capture `~/picco-after.log` with the same book, page and steps.
4. Compare medians:
   ```bash
   for f in ~/picco-before.log ~/picco-after.log; do
     printf '%s ' "$f"
     grep -o 'Idle prewarm: page [0-9]* in [0-9]*ms' "$f" | grep -o '[0-9]*ms$' | tr -d ms | sort -n |
       awk '{a[NR]=$1} END {print "prewarms=" NR, "median_ms=" a[int((NR+1)/2)]}'
   done
   grep -c 'PSRAM read staging unavailable' ~/picco-after.log   # must be 0: else the old path ran
   grep -c 'planes=psram' ~/picco-after.log   # 0 on the SSD2677 Picco, as explained above
   ```
   The built-in reader face is in flash, not on the SD card: the batching only touches `.cpfont`
   SD fonts, so read with an SD font selected.
5. Remove the worktrees: `git worktree remove ../cp-before ../cp-after`.

Record the two medians in this file under a "Measured" heading.

## Adversarial review

`docs/adversarial-review-2026-12-04-psram-render.md`.

## Re-run

```bash
# host
cmake -S test -B /tmp/cp-host && cmake --build /tmp/cp-host -j6 && (cd /tmp/cp-host && ctest -j6)
# simulator pixel gate: build f43e26edb and this commit for env simulator (plus a third with
# PLATFORMIO_BUILD_FLAGS=-DCROSSPOINT_FORCE_PSRAM_RENDER and the simulator HalMemory addition),
# run each from a fresh SD copy holding one EPUB + .crosspoint/recent.json with
# CROSSPOINT_SIM_GRAIN_SEED=7 CROSSPOINT_SIM_DEVICE_PIXELS=1
# CROSSPOINT_SIM_INPUT_SCRIPT="7500:RIGHT:250;11000:RIGHT:250;11600:RIGHT:250;15000:BACK:250;19000:QUIT"
# CROSSPOINT_SIM_SCREENSHOTS="7000:reader1.bmp;10500:reader2.bmp;14500:reader3.bmp;18000:home.bmp"
python3 tools/font_tables_gate/sim_diff.py BASE_DIR PORT_DIR
```

Limits: one book, one theme, scale 1; the simulator's gray pass is the immediate one, not the
deferred one (same function, different caller); the simulator models no PSRAM speed.
