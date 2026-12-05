# SDK display series, 2026-12-04

Owner ruling 2026-12-04: **TAKE the SDK display series carried by upstream firmware `5058eb436` /
`6e7caa222`, one Picco display commit at a time** (fork-sync "Rulings": "SDK display series").
Firmware branch `sdk-display` from `origin/main` `f43e26edb` (rebased onto `c4aaf195c` before the push); SDK branch `sdk-display` from the fork
SDK's `main` `f4c385a`.

## The range

Upstream firmware moved its SDK pin twice:

- `5058eb436` (2026-11-13, "epd display enhancements for all panels"): `6a208c0` -> `a8acebf`
- `6e7caa222` (2026-11-18, "full-tone rendering for images ... eego & picco"): `77ae8c7` -> `634a3f8`

The fork SDK is not on that line: it branched from upstream at `76e61c4` and carries its own Picco
port (`c580f8a`..`1dbea3f`, 2026-11-05) plus the "Stay powered" ruling (`666ec93`, `119f3ed`,
2026-11-27) and the dark-background re-drive (`c7fc361`). So the fork SDK lacks every upstream display
commit between `76e61c4` and `6a208c0` it did not pick, including the grayscale machinery the
series is written against: mode-bound absolute grayscale with `beginGrayscale` / `GrayscaleMode`
(`3080ca2`, `70102f0`, `a3db714`, `3c6e110`; the fork does have an older absolute 4-level path,
`displayGray(..., factoryMode)`),
Direct grayscale (`5916724`), the Sticky SSD2677 (`cf9c63c`, `252e9bb`, `b53dc34`), display PM locks
(`e558af3`..`3a6c0b1`), `daa11e8` (AA black on Picco SSD2677) and `684ea60` (Picco image waveform).

Method:
`git log --reverse --no-merges 6a208c0..a8acebf` and `77ae8c7..634a3f8` in `freeink-sdk`, each
commit's `--stat`, filtered to the Picco display path: `Ssd2677Driver`, `Ssd2677Luts.h`,
`Ssd1677Driver` (the Picco's three SSD1677 panels, YRD0426 / DEPG0397 / OPM040B3, run there),
`Ssd1677Luts.h`, the `FreeInkDisplay` facade, `PanelDriver.h`, `test_picco.cpp`, and Picco
`BoardConfig`.

## The Picco display commits, in upstream order

| # | SDK | What it does |
|---|-----|--------------|
| 1 | `ea37de4` | DEPG0397 FAST holds its drive 9 frames; SE0400 FAST switched to stock mode 3; border parking moved into displayGray; power-on before the SSD2677 gray upload |
| 2 | `855d7c9` | Grayscale overlay (`displayRetainedGrayscaleOverlay`) and reader refresh mode (`setReaderRefresh`); Picco moved to BOOX 2959 waveforms, separate UI and reader modes; large SSD1677 Picco rewrite |
| 3 | `e020bd5` | X4 Pro one-pass text AA; on the SSD2677 a UI black top-up and HALF/FULL as cleans; SE0400 split-table timing |
| 4 | `b5f9f17` | Deletes LUT tables made unused by #2/#3 |
| 5 | `d72d5e1` | X4 Pro AA LUT indexing fix; test_picco adjustments |
| 6 | `d210ec2` | Reader waveform kept for the first refresh after a book page (SSD1677 + SSD2677) |
| 7 | `40789ed` | test only: UI frame erase at reading depth |
| 8 | `bde5bc5` | X4 Classic direct AA (SSD1677, X4 only) |
| 9 | `5c40622` | SSD2677 night mode: no UI top-up on dark background; clean to white before a clean into a dark frame |
| 10 | `abe6281` | test only: SSD2677 night mode |
| 11 | `f84a123` | Facade framebuffer in PSRAM on every PSRAM board (Picco included) |
| 12 | `99809a0` | Grayscale overlay allowed in inverted (dark) mode |
| 13 | `f8bd091` | DEPG custom FAST with Sticky voltages; dark-background re-drive on DEPG; Sticky AA follows the caller's power policy |
| 14 | `0820e97` | DEPG FAST split 8 + rest + 9; SSD2677 clean over unknown glass after cold start |
| 15 | `9326cb6` | DEPG gray LUT: VSH1 in the idle phase |
| 16 | `1fae54b` | SSD2677: drops the UI black top-up |
| 17 | `dee6b37` | SSD2677: unknown glass treated as black, real old plane in every mode, redraw detection (>1/8 changed) picks mode 2 vs mode 3, dark black re-drive |
| 18 | `9080821` | SSD2677: black re-drive also on light-mode UI redraws, changed pixels only |
| 19 | `3b3fc7e` | SSD2677: removes the pre-clean before dark/cold cleans |
| 20 | `d73c852` | test only: no two-pass first paint |
| 21 | `7ca5f5c` | Picco SSD1677: stock 105-byte gray LUTs no longer loaded (no voltages) |
| 22 | `fcadb76` | Power pins driven before the deep-sleep hold is released (keep-alive latch, SD rail) |
| 23 | `5793627` | ...limited to the Picco |
| 24 | `634a3f8` | Panel name query (`getPanelName`), grayscale overlay on SSD1677/SSD2677 |

Not in the series (other panels or not display): `a26faa7`, `a2c9dcb`, `91a5c2d`, `513b9fe`,
`07bcb25`, `a151950` (EEGO A4 UC8279c), `e60a34d` (X4 Pro), `977d136`, `e88ebd5`, `1132622`
(UI / EEGO layout), `55cd23c`, `d2600e9`, `c9bba53` (network), `d2e6f09` (font), `56b4ee1` (EEGO
touch).

## Outcomes

| # | SDK | Outcome | Fork SDK | Firmware |
|---|-----|---------|----------|----------|
| 1 | `ea37de4` | **TAKEN, in part**, by hand: DEPG0397 9-frame FAST (`lut_picco_depg_fast_9`), border parking moved from `setCustomLut` into `displayGray` (B/W custom LUTs no longer park it), SE0400 mode-3 table added unused. **Left out:** SE0400 FAST -> mode 3 for every frame (upstream's next commit splits reader pages back to mode 2; held with the SSD2677 block below) and the power-on before the SSD2677 gray MSB upload (the fork powers off and runs LUT, power-on, refresh in `displayGray`, `119f3ed`, under "Stay powered"; powering on first would be undone by that power-off). Sticky SSD2677 probe hunk: the fork has no Sticky SSD2677. `test_picco` DEPG case follows the new table. | `7385509` | `c1eacec7b` |
| 2 | `855d7c9` | **HELD-needs-design-choice** (block A below) | | |
| 3 | `e020bd5` | **HELD** (block A; its X4 Pro half is not the Picco and needs the X4 Pro AA machinery the fork lacks) | | |
| 4 | `b5f9f17` | **ALREADY** (nothing to delete): the four tables it removes (`lut_picco_depg_fast_slot2`, `lut_picco_depg_gray`, `lut_picco_depg_image`, `lut_picco_se0400_split`) were never in the fork SDK (`grep -rl` over `libs/`, empty) | | |
| 5 | `d72d5e1` | **HELD** (block A): X4 Pro AA table fix plus test_picco changes for block A behavior | | |
| 6 | `d210ec2` | **HELD** (block A): needs `setReaderRefresh` from `855d7c9` | | |
| 7 | `40789ed` | **HELD** (block A): test only, asserts block A behavior | | |
| 8 | `bde5bc5` | **SKIP, not the Picco**: X4 Classic direct AA, needs the Direct grayscale mode (`5916724`) the fork does not have | | |
| 9 | `5c40622` | **HELD** (block A): edits the `_readerRefresh` / `_afterReader` display path from `855d7c9`/`d210ec2` | | |
| 10 | `abe6281` | **HELD** (block A): test only | | |
| 11 | `f84a123` | **HELD-needs-design-choice** (block B below) | | |
| 12 | `99809a0` | **HELD** (block A): grayscale overlay while inverted, on `855d7c9`'s overlay | | |
| 13 | `f8bd091` | **HELD** (block A): rewrites `855d7c9`'s DEPG `piccoStockConfig` | | |
| 14 | `0820e97` | **HELD** (block A) | | |
| 15 | `9326cb6` | **HELD** (block A) | | |
| 16 | `1fae54b` | **HELD** (block A) | | |
| 17 | `dee6b37` | **HELD** (block A) | | |
| 18 | `9080821` | **HELD** (block A) | | |
| 19 | `3b3fc7e` | **HELD** (block A) | | |
| 20 | `d73c852` | **HELD** (block A): test only | | |
| 21 | `7ca5f5c` | **HELD** (block A): edits `piccoStockGrayscale`/`factoryGrayLut`, both from `855d7c9` | | |
| 22 | `fcadb76` | **TAKEN**, conflict by hand: the fork's `holdPowerRails` has no charger-enable block (`PowerConfig::chargeEnable` is not in this fork), so that hunk had nothing to land on; latch pins and `releaseSdRail` take `driveReleasingHold` | `6599c76` | `dcb20e5fd` |
| 23 | `5793627` | **TAKEN**, clean: the drive-then-release order only on the Picco | `b82d670`, `39c0d1b` (test stub) | `296522493` |
| 24 | `634a3f8` | **HELD** (block A) for the overlay and first-paint halves; the `getPanelName()` half has no caller here (the About row it serves was recorded N/A in batch 11, no About screen in this fork), so it is not taken on its own | | |

Nothing in this series was a plain "undoes a ruling" SKIP as a whole commit, but block A carries
one change that would: see option (A2).

### Block A, HELD: upstream's Picco display rewrite (`855d7c9` and the 17 that build on it)

`855d7c9` is not a tweak: it moves both Picco drivers onto upstream's grayscale architecture
(`beginGrayscale` / `GrayscaleMode`, absolute gray input, `displayRetainedGrayscaleOverlay`,
`setReaderRefresh`, BOOX 2959 waveforms, a `piccoStockConfig` for the SSD1677 panels), and every
later Picco display commit in the range edits code it adds. The fork SDK has none of the
foundations: no mode-bound absolute grayscale (`beginGrayscale`/`GrayscaleMode`), no Direct grayscale, no Sticky SSD2677, no display PM
locks (`DisplayPmLock`), no `cancelGrayscalePass`/`_shadowValid`. Cherry-picking it is not a
conflict resolution but a rewrite of `Ssd2677Driver`, the Picco half of `Ssd1677Driver` and parts of
the facade.

It also changes power: upstream's end state (`dee6b37`) powers the SE0400 off after every reader
page and every redraw (more than 1/8 of the frame changed), keeping the rails up only for small UI
updates, and Picco AA passes power off. The fork's "Stay powered" ruling (2026-11-27) keeps the
rails up across every refresh with `turnOff=false` and powers off after 2 s idle.

The firmware half needs work in files another session owns today: `5058eb436` edits
`lib/GfxRenderer` and `EpubReaderActivity` (`setReaderRefresh`, overlay), `6e7caa222` edits
`EpubReaderActivity` (`setOverlayFullTone`).

Options:
- **(A1)** Pick the prerequisite chain first (`3080ca2`, `70102f0`, `a3db714`, `3c6e110`,
  `5916724`, `daa11e8`, `684ea60`, the Sticky SSD2677 commits, PM locks), then the series as written.
  Closest to upstream, so later upstream display fixes apply; but it is a large unruled SDK step that
  also changes the X3/X4 (shared `Ssd1677Driver`, facade), and the X4 is the main device.
- **(A2)** As A1, but keep "Stay powered" by hand on every pick (never power off on reader pages or
  redraws). Same cost as A1 plus a standing divergence in the most-edited function of the series.
- **(A3)** Port upstream's end state (`634a3f8`) of the Picco display behavior by hand onto the
  fork's driver API as one commit: redraw detection picks mode 2 / mode 3, the gray-mask correction
  of the next B/W frame, the night-mode re-drive, DEPG custom FAST with rest frame, DEPG gray VSH1,
  and no reader/overlay API until the firmware asks for it. Smallest diff on the device, keeps
  "Stay powered"; not one-commit-at-a-time, and later upstream fixes will not apply cleanly.
- **(A4)** Leave the Picco display as it is.

Every one of these changes what the panel does, so each needs the owner's eyes on a Picco.

### Block B, HELD: facade framebuffer in PSRAM (`f84a123`)

On the Picco it moves the facade's framebuffer from internal DRAM to PSRAM. It is a one-line
`BoardConfig.h` change, but it is the same question the PSRAM page-rendering port (`d22703897`,
landed the same day as `c4aaf195c`, `docs/psram-render-2026-12-04.md`) works around (where the
Picco's framebuffer and page buffers live), and that port's Picco timing is still unmeasured, so it
is held to be decided with that measurement rather than ahead of it. Options: **(B1)** take it (moves the 48,000-byte
800x480 framebuffer out of internal RAM on the Picco; every framebuffer read and write then goes to
PSRAM, unmeasured here);
**(B2)** leave the framebuffer in DRAM.

## Builds and tests

Sizes (main image; base `f43e26edb`): picco RAM 72,112 B at every step; flash 4,690,482 ->
4,690,482 (`ea37de4`) -> 4,690,474 (`fcadb76`) -> 4,690,490 (`5793627`, from a clean
`.pio/build/picco`). default RAM 59,716 B at every step; flash 4,884,717 -> 4,884,713 -> 4,884,727 ->
4,884,713. `nm` on the final picco ELF shows `lut_picco_depg_fast_9` and
`BoardConfig::driveReleasingHold`. `pio run -e simulator` passes (no simulator change: its
`BoardConfig.h` keeps a no-op `holdPowerRails`, and no TU was added, so no iOS source-list regen).

Host tests: `ctest -j4` 1089/1089 pass. SDK suites at `39c0d1b`: `run_picco.py` (five Picco panel
variants), `run_uc8253_power.py`, `run_uc8279.py`, FrontlightManager, `run_picco_touch.sh` (after the
`gpio_set_level` stub, `39c0d1b`; `fcadb76` broke its compile), BatteryMonitor 4554/28/54178 checks 0
failures, FreeInkUI 2676 checks with the same 3 failures as at `f4c385a`. `run_picco.sh` (InputManager)
fails to compile on a missing `Logging.h` at `f4c385a` too, so not caused here.

Two picco builds died in the framework stage while the `font-tables` worktree built at the same time
(see fork-sync "SDK display series" build note); a clean `.pio/build/picco` rebuild alone passed.

**Device-only, UNCONFIRMED:** the DEPG0397 9-frame FAST and the border parking run only on Picco
units with an SSD1677 DEPG0397 panel (the owner's unit is SE0400NQW47 on an SSD2677, which does not
run that code); the hold-release order should stop the Picco's keep-alive latch dipping on a wake
from deep sleep. Nothing here was run on a device.
