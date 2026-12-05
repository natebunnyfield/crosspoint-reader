# Option popup scrolling (ported from upstream 20c086117), 2026-12-04

**Owner ruling 2026-12-04:** "Add scrolling to the fork's popup." Keep the fork's
popup look (drawn by its theme, `BaseTheme::drawOptionPopup`, not the SDK's
`fui::optionDialog`), and make long option lists scroll so every option is
reachable, as upstream's does. Same day: "make good choices for picco x3 x4";
the choices are listed below with the option not taken.

Why the SDK dialog is not used: `docs/fork-sync.md`, "2026-12-04 — SDK step",
the HELD `20c086117` paragraph (option B is what was built).

## What changed

| File | Change |
|------|--------|
| `src/components/OptionPopupWindow.h` (new) | Pure arithmetic: `visibleRows` (rows that fit, 1..count), `firstRowFor` (least move that keeps the selection in view, clamped so the window is always full), `maxListSpace` (screen less the hint band and the side margin, top and bottom). |
| `src/components/themes/BaseTheme.cpp` | `drawOptionPopup` takes `firstVisible` (default 0), draws only the window, and draws the list scroll bar beside it when the list is windowed. A popup that fits draws exactly as before. |
| `src/components/themes/BaseTheme.h` | The new parameter. |
| `src/components/OptionPopup.h` | Keeps `firstVisible`; moves it on every selection change (`syncWindow`); the cached touch layout holds one rect per SHOWN row, and slot `i` maps to option `firstVisible + i`; a windowed popup pages on a vertical swipe (boards that report swipes). |
| `test/option_popup_window/` (new) | 8 host cases. |

The theme and the popup both take the window from the one header, with the
same inputs, so the drawn rows and the touch rects cannot disagree; a source
gate in the test fails if either stops doing so.

## Choices made (owner: "make good choices for picco x3 x4")

| Choice | Taken | Not taken, and why |
|--------|-------|--------------------|
| How the window follows the selection | Least move (upstream's `listTopIndexFor` behavior): the window scrolls one row when the selection steps past an edge; a wrap jumps it to the top or bottom. | Paging like the fork's settings lists (`selected / pageItems`): the last page would show blank rows inside a dialog sized for a full window, and a popup has no page indicator to explain them. |
| Navigation at the ends | Wraps, unchanged (the popup's Left/Right always wrapped). | Clamping: a behavior change nobody asked for. |
| Scroll indicator | The fork's own list scroll bar (`LyraTheme::drawList`: a hairline track and a solid thumb, `metrics.scrollBarWidth` / `scrollBarRightOffset`), rows narrowed by its width as the lists' are. No new visual. | Upstream's dithered-gray track beside SDK buttons: a different visual from the rest of the fork. |
| How tall a windowed popup may be | Screen height less, top and bottom, the front-hint band (`getScreenSafeArea(..., true)`) and the theme's popup side margin (20 px). The popup draws its hints, so a centered dialog now clears them. | Upstream's safe area alone, not mirrored: the fork centers on the whole page, so a dialog sized to the safe area would still cover half the hint band. |
| Touch | Picco: taps on a shown row pick it (row `firstVisible + i`); hidden rows are reached with the Picco's own gestures (swipe left/right step the selection as Right/Left), so no new gesture. X4 Pro-style touch boards: a vertical swipe pages a windowed popup by a window (`ButtonNavigator::nextPageIndex`, as `UiListActivity` does); a popup that fits ignores swipes as before. | Upstream's swipe scrolls the view without moving the selection: the fork's lists move the selection, so the popup does too. |
| Where the window lives | `OptionPopup::firstVisible`, moved on the input side; `drawOptionPopup` applies the same `firstRowFor` to what it is given, so a frame drawn before the input side catches up still shows the selection. | Upstream's atomics and render-side viewport: the fork's popup already shares `selectedIndex` the same way. |

## Which popups overflow, on which device

Measured in the simulator, Lyra Six, light page. Before the change a popup taller
than the screen was centered on it, so its title and its first and last rows
were cut off and the button hints were covered (screenshots below, "before").

| Device (sim env) | Screen | Rows shown | Overflowing popups found |
|------------------|--------|-----------:|--------------------------|
| X4 (`simulator`) | 480x800 | 10 | Sleep Screen (13 options) |
| X3 (`simulator_x3`) | 528x792 | 10 | Sleep Screen (13) |
| Picco (`simulator_picco`) | 480x800, no front hints | 11 | Sleep Screen (13) |

The other popups were counted from their call sites: confirmations (1-2
options), Language (2: EN, ES), File Transfer mode (2), Manage Files' entry menu
(at most 7), and the settings enums (Tube 8, Images 4, Keyboard 3, Refresh 2,
Slide Switch 2; Reader Font and Font Size are as long as the card's installed
families and sizes, so a card with more than ten installed families windows
too). Only Sleep Screen overflows on a stock card.

## Proof (simulator, headless)

PNGs in `/private/tmp/claude-501/-Users-natebunnyfield-src/2f7ddd19-354b-4b40-85d2-4aff02275054/scratchpad/popup-scroll/`
(scratch, not in the repo). `_0` open (selection Dark, top), `_1` after ten
steps (School calendar, middle of the scroll), `_2` one more (the last option,
end), `_3` one more (wraps to None, top):

- X4: `x4-sleep-before_{0..3}.png`, `x4-sleep-after_{0..3}.png`
- Picco: `picco-sleep-before_{0..3}.png`, `picco-sleep-after_{0..3}.png`
- X3 (after only): `x3-sleep-after_{0..3}.png`
- Picco touch: `picco-tap-after_{0..2}.png`: scrolled to the end (window from
  option 2), a tap on the first shown row picks Light (option 2, not option 0).

The log line `[POPUP] N of M options shown from F` (LOG_DBG, only when windowed)
read 10/13 from 0,1,2,3,0 on X4 and X3 and 11/13 from 0,1,2,0 on the Picco.

**Short popups are pixel-identical.** Images (4 options), open and after one
step, before vs after binaries, same card, `CROSSPOINT_SIM_GRAIN_SEED=1`:
`ImageChops.difference(...).getbbox()` is `None` for all four pairs (X4 and Picco).

## Tests

`OptionPopupWindowTest`: 8 cases. Against the pre-port `BaseTheme.cpp` and
`OptionPopup.h` (`git show origin/main:...`), `ThemeAndPopupShareTheWindow` fails
and the 7 pure cases pass (they test a header that did not exist).

## Device-only, UNCONFIRMED

Nothing here was run on a device. On the Picco, check that Sleep Screen's
popup opens with its title on screen and that stepping past the tenth option
moves the list; on an X4, that the hints under the popup are no longer covered.

## Gates (2026-12-04)

`pio run -e picco`, `-e default`, `-e simulator`, `-e simulator_picco` all SUCCESS, popup commit and
again with the heap-gate commit on top (`-e simulator_x3` built for the X3 proof). Firmware images:
picco 4,277,552 B, default 4,481,152 B (popup) and 4,481,168 B (with the heap commit; the X4 code path
is unchanged and the 16 B are the moved `__LINE__`s of the edited file). Host: `ctest` 1114/1114 pass
(1112 before + `OptionPopupWindowTest` + `BuildHeapGateTest`).

## Adversarial review (read-only agent, 2026-12-04)

Covered this commit and the Picco heap-gate fix that follows it on the branch
(`fix: heap check counts internal RAM only on the Picco`). **No finding survived refutation.** Its one
candidate (touch rects going stale after `setInfoLines()`) it disproved itself: `setInfoLines()` clears
`layoutValid`, and `syncWindow()` re-reads the layout before any hit test.

Checked and CLEAN:
- Drawn rows vs touch rects: `chromeHeight`, `hintBand`, `visibleCount`, first row y and the scroll-bar
  narrowing are computed from the same inputs in `BaseTheme::drawOptionPopup` and
  `OptionPopup::getLayout`; row i is drawn and hit-tested at the same y.
- Short popups: with every row fitting, `scrollBarSpace` is 0 and the list height is the old one, so the
  dialog is unchanged (and measured pixel-identical, above).
- Heap gate condition `FREEINK_DEVICE_PICCO && !defined(SIMULATOR)` across picco, default, sticky and
  simulator_picco; the test checks the caps and the gate's wiring.

Checked by the author after the review (its report did not cover them):
- `selectedIndex` out of range (-1, >= count): `firstRowFor` clamps to 0..count-visible; nothing indexes
  `options` by the selection; the thumb's division by `count - visible` runs only when windowed (> 0).
- A frame drawn between `show()` and the first `handleInput()`: `drawOptionPopup` applies `firstRowFor`
  itself, so the selection is shown; `syncWindow()` then computes the same value.

Proposal, not done: `sticky` is also an ESP32-S3 with 8 MB PSRAM (`esp32-s3-devkitc1-n16r8`) and keeps
the default-heap gate; the owner's heap ruling named the Picco only.
