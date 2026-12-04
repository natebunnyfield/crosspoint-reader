# Adversarial review, batch 12 (2026-12-04)

Range: `15979b052..ea9a1f6e7` on `campaign-b12`, 20 commits (17 batch ports, the two ruled ports
`072b6fc74` line spacing and `136c26553` license notices, and the rulings docs commit). One read-only
reviewer (Opus, told to refute first and to disprove each finding before reporting); it read code and
ran only `test/test_font_notices.py`. The porter then re-checked each finding against the source.

## Findings

| # | Severity | Finding | Re-check | Fix |
|---|---|---|---|---|
| 1 | Medium-low | `lastLineGlyphBottom()` (line spacing guard for rules, images, table rules) returned `yPos + lineFitExtentOf()`, which subtracts the cap-ink trim. The trim is room only at the page's bottom edge: the reader paints the whole page `capInkTrim` higher (`EpubReaderActivity.cpp:1901`, `paintMarginTop`), rules and images included, so after a line the trim is no room at all. On Libre Franklin 14 (ascender 29, descender 8, trim 7) the guard sat at `yPos+30` while `g`'s ink ends near `yPos+35`; an image with no top margin straight after a 0% line would overlap descenders by about 5 px. | Confirmed: the paint offset applies to every page element. | Fixed in `1adad697b`: guard uses the full ascender + descender + ruby. Section 91 -> 92 (`docs/file-formats.md` row). No host test: the existing rule case passes either way (the hr's default spacing covers it) and a zero-margin image case needs an image fixture; recorded as the gap. |
| 2 | Medium-low | `test/test_font_notices.py` treated a `from:` (synthesized) style as an empty source, so any family with one counted as neither downloadable nor local-only and escaped every check (seven families unchecked for a notice, four unchecked for being wrongly named). | Confirmed; also `zip:` sources (Junicode, InknutJunicode) were not counted as downloadable, and a mixed family (local regular + downloaded italic, one in the catalog) fell through. | Fixed in `1adad697b`: `from:` styles are skipped, `zip:` counts as downloadable, and the "must not be named" check now covers any family needing one local style. Every catalog family now lands in exactly one class. Shown catching a named mixed family. `licenses/fonts.txt` itself was already correct. |
| 3 | Low | Commit `b5ec22080` says `fontconvert.py` now matches the SD converter's GPOS handling. It matches on the overlay (GPOS replaces legacy kern pair for pair) but not inside GPOS: `fontconvert.py:794,817` still sums values across subtables and drops zero pairs, while `fontconvert_sdcard.py:292-324` keeps the first subtable's value and explicit zeros. | Confirmed by reading both. Matters only when a built-in font is regenerated; no committed header changes. | Not fixed (upstream's own behavior; a change would be a fork divergence in a generator). Recorded here so the claim is not repeated. |
| 4 | Low | Notes on the line spacing port: the commit body says the point size comes "from the .cpfont header" but `SdCardFontRegistry.cpp:153` parses it from the file name; line pitch ignores a family's `scale:` and `metrics:` leading (as upstream intends); stale "TIGHT / WIDE, three-slot" comment at `EpubReaderActivity.h:242`; the simulator's `ReadingChannel.h:50` comment and reading-log field `ls` now index a different ramp; the new test writes under `/tmp` instead of `ScopedTempDir`. | Confirmed. | Comment at `EpubReaderActivity.h` fixed. The rest recorded: the commit body is not rewritten; the simulator is read-only here (its comment is the next simulator change's to fix); the `ls` field is an alpha-era log with no compatibility promise. |

No critical or high finding.

## Verdict per area

1. Line spacing (`68b7d7a64`): passes, with finding 1 (fixed). Every reading face gets a point size: the
   six built-in sizes (`main.cpp`) and SD fonts (`SdCardFontManager.cpp`); hi-res companions share the
   font id; UI and editor fonts fall back to advanceY. `getReaderLineCompression` range-checks; the web
   API's enum path checks against seven labels; both `static_assert`s hold; section version and
   fingerprint word present. The page-bottom check is right and conservative.
2. ZipFile reuse (`078827495`): clean. No decryptor in the fork (upstream's exclusion), `~Impl()` closes
   under the storage lock, the guard clears on every return, nothing nests a lookup inside a stream
   callback, `buildBookBin` and CSS loading open their own archive after it closes.
3. Soft hyphens in TOC titles (`994fd17c7`): clean. U+00AD removed before NFC; book.bin 15.
4. POST /api/settings check (`d255a28d3`): clean, matches upstream (a non-string JSON value for a string
   key skips the pre-check there too).
5. fontconvert (`b5ec22080`, `936b5ed44`): right direction; finding 3.
6. License notices (`ea9a1f6e7`): passes, with finding 2 (fixed). The script's seven libraries exist in
   `.pio/libdeps`; the SDK's LICENSE, NOTICE and lucide LICENSE exist at pin `65c8bd8`; the gitlink equals
   the checked-out SDK; `gh_release` and `gh_release_rc` exist; PragmataPro and Nitti headers are
   gitignored so CI never builds them; no private or commercial face is named in `licenses/fonts.txt`.
7. The rest: truncated book.bin reads match the write format (`bookSize` uint32); sleep image selection
   is an exact port and `makeUniqueNoThrow<T[]>` zero-fills; sleep cache clear paths match the fork's
   folders; frontlight change only moves the call earlier; the DNS patch text occurs exactly once in
   framework 3.3.7; the BMP refactor matches upstream apart from the threshold argument; Spanish adds no
   key English lacks; the removed quick-return constant was unused.

## Checked and found clean

Everything in the verdicts above, plus: the `EpdFontFamily` reconstruction (only the hi-res companion
rebuilds it), the `HalFile`/SdFat destructor-close path in the reused archive, the DNS patch's text
parity.

## Not checked

Device behavior of anything (line pitch on the panel, tight-spacing pages, sleep images, frontlight
timing, DNS, EPUB open speed): UNCONFIRMED on device. The reviewer did not build or run tests; the porter
did (see `docs/fork-sync.md`, Batch 12).
