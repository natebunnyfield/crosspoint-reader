# Adversarial review, campaign batch 9 (2026-12-03)

Range: `715ef442d..1e33360c3` on branch `campaign-b9`, eleven commits porting upstream
`b912e0009`..`31dc683f9` (see `docs/fork-sync.md`, "Batch 9"). One read-only review agent, briefed on the
code and the eleven areas, not on the porter's conclusions; told to try to disprove each finding before
reporting, to give severities and to list what it checked clean. It did not build or run tests (host tests
1058/1058 and all three device builds were already green).

## Findings

**R-01, reported HIGH, REFUTED (by design, matches upstream).** `backgroundBuildFailedSpine`
(`src/activities/reader/EpubReaderActivity.cpp:448`) is never reset when a new `Section` is created
(`:1290`), so after a failed background build a later visit to the same chapter in the same session gets no
background prebuilding. Checked against the code: the failure path itself calls `section.reset()` right after
setting the flag (`:449-450`), so the next render creates a fresh section for the same spine at once.
Resetting the flag there, as the finding proposes, would re-arm the build that just failed and retry it on
every tick, which is the loop the flag exists to stop. The comment at `:446-447` states the intent ("from now
on this spine is built only as far as the reader goes"), and upstream `develop` behaves identically
(`backgroundBuildFailedSpine` set at its `:480`, never reset). The effect is that chapter's remaining pages are
built when reached, as before this batch. No change.

No other finding survived.

## Checked and found CLEAN (as reported)

- Area 1, compact style storage (`232fca7d6`): `styleSlots_` indexing bounds `styleId < MAX_STYLES`;
  duplicate ids refused.
- Area 6, exact glyph data length (`0f9e8633f`): zero-size glyphs need 0 bytes, so spaces and empty glyphs
  still pass.
- Area 7, justification (`d1cece445`): `gapStretches` guards `continues[k + 1]`.
- Area 8, shared interval tables (`4f2289182`): refs start at 1, decrement on release, the entry is cleared
  when the last reference drops; no double free found.
- Areas 9 and 11, ruby spacing and RTL focus (`7e1b2b3cb`, `1e33360c3`): layout and draw agree; `n >= 2`
  whenever the spread path runs, so no divide by zero; the `string_view` into `rubyTexts` lives as long as the
  block's render.
- Area 10, `/upload?overwrite=1` (`edac8b93d`): a failed close blocks the swap; if the rename fails after the
  remove, the `.part` copy is kept, so no upload loses both copies.

## Limits

The report gave no explicit verdict on areas 3 (CJK two-pass offsets), 4 (advance-table early exit) and 5
(test only); treat them as unreviewed by this pass. Those two code changes are covered by host tests
(`test/korean_line_breaking`, `test/sd_card_font` `AFullAdvanceTableSkipsTheScanWithoutAllocating`, which
fails on the old code). Device behavior for every area is UNCONFIRMED.
