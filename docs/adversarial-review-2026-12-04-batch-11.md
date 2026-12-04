# Adversarial review, campaign batch 11 (2026-12-04)

Range: `691276356..5a770189a` on branch `campaign-b11`, nine commits porting upstream
`818a15400`..`4084e3afe` (see `docs/fork-sync.md`, "Batch 11"). One read-only review agent, briefed on the
code and nine areas, not on the porter's conclusions; told to try to disprove each finding before reporting,
to give severities and to list what it checked clean. It did not build or run tests.

## Verdict from the reviewer

All nine areas CLEAN, no finding. The report was thin: it described no refutation attempts, its line numbers
were approximate, area 8 (unused-code removal) was a spot-check of three symbols, and it did not grep the
simulator as asked. The porter therefore re-checked the areas the reviewer covered least, below.

## Found by the porter's follow-up, not the reviewer

**P-01, MEDIUM, FIXED (`6658bf6e3`).** The unused-code port (`adbcce438`, from upstream `82bd44e48`) removed
`addDialogCancelOk` from `src/components/UiAppHelpers.h`, but `src/components/UiSliderDialog.h:75` still
calls it. Every build passed because `UiSliderDialog.h` is included nowhere, so its template is never
instantiated; the first file to include it would fail to compile. Upstream's commit leaves the same dangling
call. Restored the helper.

**P-02, LOW, FIXED (`b0a1206c6`).** The same port removed the definitions of `FontCacheManager::logStats`,
`JpegToBmpConverter::jpegFileToBmpStreamWithSize` and `PngToBmpConverter::pngFileToBmpStreamWithSize`, but
their headers conflicted and were left alone, so the declarations stayed with nothing behind them. No caller
anywhere (firmware `src` `lib` `test` `tools`, and `../crosspoint-simulator`); a future caller would fail
only at link time. Declarations removed. The test stubs' own `logStats` (`test/font_cache_manager/stubs`)
belong to stub classes and stay.

## Checked and found clean

- **Area 5, BMP palette seek.** `file.seek(14 + biSize)` (`lib/GfxRenderer/Bitmap.cpp:141`) cannot meet a
  12-byte OS/2 header: `biSize < 40` is refused first (`:103`). BI_BITFIELDS is accepted only at 32 bpp (`:117`),
  whose pixels are read as BGRA and never through the palette, so mask bytes read as palette entries there
  change nothing. New case `BmpToBmpTest.AV5HeaderedPaletteIsReadAfterTheHeader` fails on the old code.
- **Area 7, cache release in `finalizeBuild`.** The background build runs `buildSomeMore` under a
  `RenderLock` (`src/activities/reader/EpubReaderActivity.cpp:435-436`), so no render is in flight when the
  caches drop; `startBuild` already released the same caches in the same contexts (`Section.cpp:600`). The
  cost is one re-warm of the page's glyphs after each finished chapter build (not measured on device).
- **Area 8, every other removed symbol.** `getSpineIndexForTocIndex`, `readAtMost`, `utf8TruncateChars`,
  `getCharacterSet`, `getLanguageEntries`, `getFamilyIndex`, `xorTransform` (the keyed overload; the fork's
  one-argument form stays), `Xtc::loadPageStreaming` (the parser's own, used by `test/xtc_parser`, stays),
  `isValidXtcFile`, `getStats`, `getImagePath`: no remaining caller in firmware, tests, tools or simulator.
- **Area 9, `rememberBookOnceRendered` in `onExit`.** Transitions run under `RenderLock`
  (`ActivityManager.cpp:120`), and Epub, Txt and Xtc `onExit` call the base before releasing the book
  (`EpubReaderActivity.cpp:220`, `TxtReaderActivity.cpp:76`, `XtcReaderActivity.cpp:48`). A book that never
  rendered a page is not remembered (`pageRendered` gate, `ReaderActivity.cpp:93`).
- Areas 1-4 and 6 as the reviewer reported: PROPFIND joins the other verbs' protected-path check; the
  OPF-sourced cover returns early when the thumb exists; heading depth resets on the matching close; the
  settings count and both string files; the version list leaves `picco-gh_release` on its literal.

## Limits

Device behavior for every area is UNCONFIRMED: covers rebuilt from the OPF, heading line breaks on a panel,
V4/V5 BMP palettes, WebDAV clients (PUT close failure, COPY over a book), the heap after a chapter build
(not measured), and the remembered-book path when leaving right after the first page draws.
