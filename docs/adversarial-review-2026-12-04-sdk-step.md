# Adversarial review, 2026-12-04: the SDK step

One read-only agent (did not write the code) over firmware `fce17c064..098c34d8d` (branch `sdk-step`),
SDK `65c8bd8..f4c385a` (`b7bdefa` 523122e, `d5c45e4` 8bff3d2, `f4c385a` 74a36ef) and simulator `aa37a2fc`.
Brief: refute before reporting, report a clean list. It ran no `pio` build (shared framework package);
it built and ran the SDK BatteryMonitor (4554/28/54178 checks, 0 failures) and Picco touch suites in /tmp.

## Findings

1. **Latent: the heap gate no longer protects internal RAM on the Picco.**
   `src/activities/reader/EpubReaderActivity.cpp` `buildTickHeapGate` (098c34d8d). The Picco core is
   `CONFIG_SPIRAM_USE_MALLOC=y`, `SPIRAM_MALLOC_ALWAYSINTERNAL=4096`, `SPIRAM_MALLOC_RESERVE_INTERNAL=0`
   (`framework-arduinoespressif32-libs/esp32s3/sdkconfig:2259-2262`; the fork's `custom_sdkconfig` does not
   override them), so `MALLOC_CAP_DEFAULT` counts ~8 MB PSRAM and the 32 KB / 16 KB floors
   (`EpubReaderActivity.h:157,163`) practically never trip. Small (<=4096 B) build allocations take
   internal RAM first and can now drive it near zero. Against a crash: `new` then falls back to PSRAM,
   and the SD DMA buffer is allocated once at mount (`SdmmcBlockDevice.cpp:74`). For a cost: paths that
   still judge internal RAM by `ESP.getFreeHeap()` (idle prewarm near `EpubReaderActivity.cpp:370`,
   `planeBufFits`) back off while a build runs (slower turns, not a crash); internal-only allocations
   (task stacks, DMA bounce buffers) lose their margin. No concrete internal-only allocation during
   reading was found, so no crash was produced. **Not changed**: this is what upstream ships and what was
   ruled TAKE. A narrower variant (default heap for the largest block, plus a lower internal-RAM floor)
   is a design choice for the owner. Device check: a long chapter build on the Picco, watching for
   slower page turns or a stall. X4/X3: `ESP.getFreeHeap()` reads `MALLOC_CAP_INTERNAL`; the C3 default
   heap is believed equal (inferred, no IDF source here to confirm).
2. **Cosmetic:** fork-sync said `551db00` matches `a666c92` bar the `DisplayPmLock`; it also omits
   upstream's `test_picco.cpp` and `pro_stubs/Arduino.h` test additions. Fixed in the doc.

## Checked and clean

- option-dialog window (b7bdefa): arithmetic equal to upstream; `optionCount == 0` guarded; a
  `firstOption` past the end clamps to `optionCount - shown`; horizontal path has `first == 0` and no
  scroll bar, so the fork's loop body is unchanged; interactions carry action/value, not position;
  no fork caller of `optionDialog`.
- touch wake (d5c45e4): block identical to upstream `8bff3d2`; `buf[128]` in scope; unsigned timing;
  a stuck-low IRQ is bounded by 500 ms plus `delay(1)` (worst case ~500 ms per boot/wake); runs after a
  bootloader launch as upstream; a startup touch report is dropped (asserted); `Logging.h` resolves to
  `lib/Logging` and is compiled only in the Picco env; the simulator does not build the SDK InputManager.
- AW32001 (f4c385a): `activeCharger()` identical to upstream (no `I2cBusLock`, which the fork has
  nowhere); first call is `configureCharger()` from `HalPowerManager::begin` on one task after
  `ensureWire()`; a transient NAK on an SGM41562 unit cannot switch it (needs chip ID 0x49 at 0x49); a
  transient failure on an AW32001 unit stays at 0x03 until reboot, the old behavior; no direct
  `chargerAddr` reads remain; BQ25896 and no-charger boards unchanged; the fork's `readStatus` reads
  REG08 via `chargerStatusReg()`.
- simulator `src/HalMemory.h`: uses existing simheap functions; the simulator ignores the firmware's
  `lib/hal`, so no header clash.
- submodule pointers advance `b7bdefa -> d5c45e4 -> f4c385a`.
- fork-sync claims verified: `0ca892a`/`a666c92` are in as `edd96d8`/`551db00` and `HalDisplay.cpp`
  calls `powerOffBetweenFrames`; the fork's OptionPopup draws through `GUI.drawOptionPopup` and nothing
  calls `optionDialog`; no `reserveFullRecord` in the fork SDK, `118c672`/`813a3c8` not ancestors,
  `HttpDownloader.cpp:88` drives `SecureHttpClient` directly; `handleFetch` absent.
