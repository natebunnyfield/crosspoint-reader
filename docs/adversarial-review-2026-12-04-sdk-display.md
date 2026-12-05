# Adversarial review, SDK display series, 2026-12-04

One read-only agent (Sonnet, refute-first brief per skill `adversarial-review`) over SDK
`f4c385a..39c0d1b` (`7385509` DEPG0397 FAST / border parking, part of upstream `ea37de4`; `6599c76`
`fcadb76`; `b82d670` `5793627`; `39c0d1b` test stub) and firmware `c1eacec7b`, `dcb20e5fd`,
`296522493` (pointer moves), plus `docs/sdk-display-series-2026-12-04.md`. It read git objects only;
no builds, nothing on a device.

## Findings

1. **Latent, Picco only: the Picco SSD1677 border is now state-dependent.** At `7385509`,
   `Ssd1677Driver::setCustomLut` no longer writes `borderWaveformGray` (0x80 on the Picco panels);
   only `displayGray` does. The Picco configs set no `borderWaveformFast/Full/Half`, and the FAST path
   skips a zero border write, so the border stays at its init value (0x01 YRD/DEPG, 0x03 OPM) until the
   first gray pass, then stays 0x80 for the session. Before the pick, every custom-LUT load wrote 0x80.
   The code comment "the next normal refresh restores the per-mode border via the seqOverride path"
   is not true for the Picco. Upstream's `ea37de4` has the same `piccoConfig` and the same behavior.
   **Not changed** (it is upstream's own state, and whether it shows on glass needs a Picco):
   UNCONFIRMED; on a Picco with an SSD1677 panel, watch the screen border on a FAST page turn before
   and after the first anti-aliased page. (The owner's unit is SE0400NQW47 on an SSD2677, which does
   not run this code.)
2. **Cosmetic:** `lut_picco_depg_fast` (17 frames) is now unreferenced (an unused `inline const`
   costs no flash); the Picco header comment's "FAST is stock mode 3 (slot 2)" is upstream's text and
   only approximately true for DEPG (slot 2 with byte 50 at 9 frames). Left as upstream wrote it.
3. **Doc, fixed:** the series doc said the fork had "no absolute grayscale". It has an older absolute
   4-level path (`displayGray(..., factoryMode)`); what it lacks is the mode-bound
   `beginGrayscale`/`GrayscaleMode` machinery. Reworded.

## Checked and clean

- Border move on the X4/X3: X4's `borderWaveformGray` is 0xC0, the same as its Fast/Full/Half
  borders, so the wire state is unchanged; the X3 runs the UC8253 driver. Nothing in the firmware
  calls `setCustomLUT`.
- Sticky: FAST and FULL write their own borders via `seqOverride`; unaffected.
- `lut_picco_depg_fast_9` and `lut_picco_se0400_mode3`: byte-identical to upstream; 110 bytes as
  declared; `piccoConfig` uses the new table as `fastLut`, `halfLut`/`fullLut` unchanged; `fastSeq`
  0xCC and `grayPowerUpFirst` do not depend on the frame count.
- `driveReleasingHold`: defined before its users, `releaseSdRail` forward-declared,
  `<driver/gpio.h>` included; arduino-esp32 3.3.7 `pinMode` (`esp32-hal-gpio.c:105-163`) only runs
  `gpio_config` and the periman registration, so set-level, pinMode, digitalWrite, hold-release works
  as intended; the `pin < 0` guard replaces the old `powerEnable >= 0` check; non-Picco boards keep
  the old order.
- `FREEINK_DEVICE_PICCO` is a per-env flag; the C3 X4/X3 build does not set it. The firmware has no
  copy of the hold logic; the simulator's `BoardConfig.h` has a no-op `holdPowerRails`.
- Test stubs: Frontlight and XteinkDetect stubs already compile; the Metalio stub does not build
  `BoardConfig.h` with the Picco on.
- The parts of `ea37de4` left out (SSD2677 FAST to mode 3; power-on before the SSD2677 MSB upload)
  leave no inconsistency with the fork's `displayGray` order or the "Stay powered" ruling.
- Doc facts: `b5f9f17`'s four tables are absent in the fork and present at `b5f9f17~1`;
  `DisplayPmLock`, `setReaderRefresh`, `displayRetainedGrayscaleOverlay` and an `isSticky()` in
  `Ssd2677Driver` are all absent in the fork.

Not checked by the reviewer: the block A/B option wording beyond those facts, and the upstream
commit table's row contents.

## Second pass: block B and the block A/B record (same evening)

One more read-only agent (Sonnet, refute-first) over SDK `3c87fbc` (`f84a123`), firmware `e4804b699`
and `383f351ca` (docs), with the instruction to look hard at X4/X3 regressions and at "Stay powered".
Block A's groundwork was not shipped (stopped after one pick, branch `sdk-display-blockA`), so there
was no groundwork to review.

Findings:
1. **Latent:** the Sticky also gets the PSRAM framebuffer (its board JSON adds `-DBOARD_HAS_PSRAM`),
   against the `[env:sticky]` comment "PSRAM is intentionally left off". Safe (falls back to
   `malloc`; `free()` is right for either), recorded in the series doc, not changed.
2. **Cosmetic, fixed:** the docs called `sdk-display-blockA` unpushed; it was pushed as a branch
   (not to `main`) right after. Reworded.

Checked and clean: no C3 env (default, gh_release, gh_release_rc, slim) defines `BOARD_HAS_PSRAM`, so
the X4/X3 keep `FREEINK_FB_PSRAM 0` (default flash unchanged); the simulator uses its own
`BoardConfig.h`; the macro is read only at `FreeInkDisplay.cpp:10` and `:395`; `_asyncShadow` and
`frameBuffer0` are freed with `free()`, right for either allocator; the display bus sends with
`SPI.writeBytes` (CPU FIFO, no DMA) and the only display ISR, `epdBusyIsr`, never touches the
framebuffer; `Ssd2677Driver`'s framebuffer copy runs in task context; the heap gate counts
`MALLOC_CAP_DEFAULT` (already PSRAM-inclusive) and `allocatePsram` never reads the framebuffer's
address; the `MALLOC_CAP_INTERNAL` reads (`BleHidHost`, `main.cpp:1458`) can only see more internal
RAM; "Stay powered" holds: `git diff 119f3ed 3c87fbc -- libs/display` leaves `Ssd2677Driver.cpp`
unchanged and `HalDisplay::powerOffIdlePanel` still calls `powerOffBetweenFrames`. Doc counts
103/24/79 reproduce; the ~48 and 18 were only partly recomputed.
