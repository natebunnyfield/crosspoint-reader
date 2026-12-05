# Keeping this fork in sync

`natebunnyfield/crosspoint-reader` is a **selectively divergent** fork, not a
tracking mirror. As of 2026-08-03 the fork's branch was 91 commits ahead of
`upstream/develop` and 2 behind. The gap is permanent and intentional, so the
usual advice — "just merge upstream regularly" — is actively wrong here.

**The fork's branch is `main`; upstream's is `develop`.** Renamed 2026-08-04 as
an owner convention — the fork has never had a `develop`/`main` pair, so there
is exactly one branch and `main` is it. The asymmetry is the thing to watch:
`upstream/develop` below is NOT a typo and must not be "corrected" to
`upstream/main`, which does not exist. Upstream also has a `master`, which is
what `.github/workflows/ci.yml` still triggers its push job on — inherited, and
it has never fired on this fork.

Run `scripts/repo-status.sh` to see where everything stands. It only reports;
it never merges.


## Where the backlog count lives now

**Campaign state, 2026-12-04:** batches 1-12 cover upstream through `68d2bc00c`, which was
`upstream/develop`'s head when re-fetched that day, so the per-commit campaign is current (branches
`campaign-b8`..`campaign-b12` not yet pushed). Still HELD for the owner: batch 12's nine (`7e1476442`,
`5c4e609c0`, `0527d0eab`, `a6be7fd06`, `d22703897`, `1fc308cb6`, `3393b179f`, `6e1b657e3`, `ee5e25ea8`); the
SDK step ran 2026-12-04 (section "2026-12-04 — SDK step": `37138937b` ALREADY, `523122e` `8bff3d2` `74a36ef`
picked, `a71161f31` heap gate ported, `20c086117` and `a6be7fd06` HELD with options); the display series,
one commit at a time, ran 2026-12-04 (section "2026-12-04 — SDK display series": 3 taken, 2 HELD blocks).
Later on 2026-12-04 (section "four more owner rulings"): `20c086117` ported (popup scrolling), `a6be7fd06`
RULED N/A, the Picco heap gate counts internal RAM only, SSD2677 strip grayscale RULED LEAVE IT.
New upstream commits after `68d2bc00c` start batch 13.

**B-002 was closed on 2026-08-19** and its content moved here, which is where it
should always have been: an unmerged upstream backlog is a standing cost of a
deliberately divergent fork, not a defect, and a bug entry that can never close
only makes the open count lie.

Measured 2026-08-19: **540 ahead / 66 behind** `upstream/develop`. It grows at
roughly a commit a day, so any number written down is wrong within the week —
re-measure with:

```
git fetch upstream && git rev-list --left-right --count main...upstream/develop
```

Both commits B-002 named are resolved. `9c48609f` (bookmarks survive
re-pagination) needs `lib/KOReaderSync/`, deleted here with bookmarks;
`0f747b82` (content-based sync positions) is superseded by this fork's own
`section.bin` v35 word-anchor LUT, which gives the same guarantee by recording
source byte positions rather than counting visible characters.

Two cautions, both learned the hard way:

* `scripts/repo-status.sh` **overstates** the backlog — a commit already applied
  by hand still counts as unmerged (6 of 45 on the last pass).
* Never probe applicability with `git cherry-pick -X ours`. It reports conflicts
  as clean.


## Intentional divergences from upstream's scope

These are deliberate. They are listed here so a future sync does not "fix" them
back, and so nobody sends them upstream as a PR.

| What | Upstream says | Why it is here |
|---|---|---|
| `src/notes/` note editor (Create Note) | Out-of-scope: *Interactive Apps*, *Writing / Authoring Tools* | Built on purpose; ships in every device binary |
| `src/notes/ClaudeChat.cpp` | Out-of-scope: as above, plus the connectivity freeze | On-demand only — the owner starts it, it asks one question, it stops |
| Reading of the connectivity rule | Three upstream passages disagree: §3 "temporary freeze", Out-of-Scope "RSS/news/browsers", ROADMAP "active connectivity features" | This fork takes the narrow one: no always-on radio, no feed readers; owner-initiated Wi-Fi is fine |

`SCOPE.md` and `ROADMAP.md` carry upstream's text verbatim with a fork banner at
the top, rather than edits threaded through the body. That is deliberate: a
banner conflicts once and obviously, whereas rewritten bullets conflict on every
upstream change to that section and quietly misrepresent upstream's policy in
the meantime.

## Never blind-merge upstream

This fork has **deleted whole subsystems** that upstream still develops:

| Removed | Removal commit |
| --- | --- |
| KOReader sync, Calibre, the status bar | `08d5bdee` |
| Bookmarks, auto page turn | `e0509aef` |
| The reader menu | `9494d88e` |
| The tabbed Text Settings editor | `9fdd7dfe` |

`git merge upstream/develop` resurrects them. Attempted 2026-08-03: **18
conflicted files**, six of them `modify/delete` — git reinstating
`lib/KOReaderSync/`, `src/util/BookmarkFile.cpp`, `src/BookmarkEntry.h`,
`EpubReaderBookmarksActivity.cpp`, `KOReaderSyncActivity.cpp` and
`TextSettingsPreview.cpp` because upstream edited files this fork removed.
Resolving that by taking "theirs" silently undoes four deliberate refactors.

So: merge upstream **by hand, per commit**, or not at all.

## How to actually take an upstream change

1. `scripts/repo-status.sh` lists each unmerged upstream commit as `N/A` or
   `REVIEW`. `N/A` touches only removed subsystems — skip it and move on.

   **The count is an upper bound, not the real backlog.** It counts by
   ancestry, so anything applied without recording the merge still shows as
   unmerged. Measured 2026-08-15: six of the reported 45 produced an *empty*
   cherry-pick. Check before working a commit —

   ```bash
   git cherry origin/main upstream/develop            # patch-id; '-' = present
   git cherry-pick --no-commit <sha> && git diff --cached --stat   # empty = present
   ```

   The two disagree (each caught cases the other missed), so run both.
   **Never probe with `git cherry-pick -X ours`** — it resolves conflicts by
   discarding upstream's side and exits 0, so conflicting commits report clean.
   That mistake once turned 9 genuinely-clean commits into a map claiming 28.
2. `REVIEW` means the commit straddles live and removed code. Read it before
   doing anything: `git show <sha> --stat`.
3. Take only the live hunks. `git cherry-pick -n <sha>` then unstage the
   removed paths, or apply the specific files with `git checkout <sha> -- <path>`.
4. Build and, where the change touches layout or caching, bump the cache
   format version — see `docs/file-formats.md`.

### Standing rulings — N/A by decision, not by subsystem

`repo-status.sh` classifies by which files a commit touches, so a commit that
is live code but unwanted keeps reappearing as `REVIEW` forever. Those are
recorded here instead.

- `fc2de152c` NotoSerif moved to an optional SD font — **SKIP, owner ruling
  2026-12-03** ("Skip"), with its follow-ups: NotoSerif stays built in. Held in
  batch 8 (it frees flash but takes the `getReaderFontId` fallback, the
  calendar sleep screen and the System font choice off the firmware). Batch 9
  carried no follow-up.

- `fecee610c` + `d5b6c74db` Bluetooth page turner — **SKIP, owner ruling
  2026-12-03** ("Skip"), with every follow-up commit that only serves it. Held
  in batch 8 (a new BLE library, a patch script, an SDK pointer move and a
  second owner of the radio beside `src/notes/BleHidHost.cpp`). In batch 9,
  `0727f9f03` (Bluetooth quick toggle) also serves it and is SKIP on this
  ruling as well as the quick-panel one.

- `b64d797c0` static GIF images in EPUBs — **SKIP, owner ruling 2026-12-03**
  ("Skip"), with any follow-up commit that only serves it. Held in batch 8 (a
  new AnimatedGIF dependency, a patch script and decoder RAM); recorded with
  batch 9. Batch 9 (`b912e0009`..`10709120e`) carried no GIF follow-up.

- **Sleep overlay decoupled from the sleep mode (`51089beb2`) — RULED TAKE, owner 2026-12-03** ("take it
  without showing me"). Ported in batch 10 (fork `1ef451c3b`). Upstream's landed code adds a sleep-screen
  VALUE, Cover + Transparent (upstream 8), not a separate overlay toggle as the batch 8/9 notes assumed; the
  fork appends it as 15, so no saved value moves and nothing resets. Later upstream commits that build on it
  are TAKEN normally.

- **Smaller SD font registry (`70b3b1a3e`) — RULED SKIP, owner 2026-12-03**, with its follow-ups. The
  registry keeps a path string per file.

- **Black & White images in EPUBs (`5d1142c18`) — RULED TAKE, owner 2026-12-03.** Ported in batch 10 (fork
  `284ecfc41`); it brings the Images row back (System) with Display and Black & White.

- **Custom sleep images scaled to the screen (`60d3c8bbd`) — RULED TAKE, scaling half only, owner
  2026-12-03.** Ported in batch 10 (fork `48b4e832d`). Not the touch-board long-press half, which needs SDK
  `a5d5332e8`.

- **Line spacing as a percentage of font size (`072b6fc74`) — RULED TAKE, owner 2026-12-04** ("only keep
  line spacing"). Ported in batch 12 with upstream's guard that keeps rules and boxes below the last line's
  glyphs at tight spacing and a section cache bump. It changes how every book looks. Renders, mapping and
  conflicts: `docs/upstream-rendering-parts-2026-12-03.md`.

- **Improve epub rendering (`0305aaa67`) — RULED SKIP, every part, owner 2026-12-04** ("only keep line
  spacing"): drop caps, small caps, heading sizes, borders, table sizing, richer selectors, page-break CSS and
  the rest, with every follow-up commit that only serves it. Renders: `docs/upstream-rendering-parts-2026-12-03.md`.

- **License notices (`136c26553`) — RULED TAKE, owner 2026-12-04**, with the license list rewritten for the
  fonts this fork actually ships, not upstream's list. The private families (the owner's own typefaces) are
  never named or included. Ported in batch 12.

- **Picco panel power-off (`37138937b`) — RULED TAKE, owner 2026-12-04, as SDK cherry-picks `0ca892a` +
  `a666c92`.** Done in a separate SDK step, not in a campaign batch (a batch never moves the SDK pointer).
  **SDK step 2026-12-04: ALREADY** -- both were picked by the 2026-11-05 Picco port as SDK `edd96d8` and
  `551db00` (in pin `65c8bd8`), and the fork's firmware already calls `powerOffBetweenFrames`
  (`lib/hal/HalDisplay.cpp` `powerOffIdlePanel`). The earlier "not in the pin" note was wrong. See "SDK step".

- **Scrolling option popups (`20c086117`) — RULED TAKE, owner 2026-12-04, after SDK `523122e` is picked.**
  SDK `523122e` picked 2026-12-04; the firmware port is **HELD** (design choice, options under "SDK step").

- **SDK display series (`5058eb436` / `6e7caa222`) — RULED TAKE, owner 2026-12-04, one Picco display commit
  at a time** (each its own SDK step with a device check).
  **Run 2026-12-04** (section "2026-12-04 — SDK display series", detail in
  `docs/sdk-display-series-2026-12-04.md`): `ea37de4` taken in part, `fcadb76` + `5793627` taken,
  `b5f9f17` ALREADY, `bde5bc5` SKIP (X4 only); `855d7c9` and the 17 commits built on it **HELD** (block A,
  needs a design choice), `f84a123` PSRAM framebuffer **HELD** (block B).
  **Owner rulings later 2026-12-04:** block A **TAKE** one commit at a time, including the X4 grayscale
  groundwork, keeping "Stay powered" (no reader-page power-off, no SSD2677 power-on before the gray
  upload); block B **TAKE**; and *"make good choices for picco x3 x4"*: where a pick has two defensible
  designs, choose the one best for the Picco, X3 and X4 and record it, instead of holding it. Block B
  taken; block A stopped after its first pick (about 66 picks measured; see the section).

- **Japanese CJK font (`f8db833f1`) and Indic shaping (`472021cb7`) — RULED SKIP, owner 2026-12-04**, both,
  with every follow-up commit that only serves them.

- **Batch 12 held items, ruled by the owner 2026-12-04:**
  - TLS and download-range fix (`a6be7fd06`): TAKE, with SDK `e49d6b8` in the SDK step. **HELD 2026-12-04**
    (needs two unruled SDK prerequisites and a fork caller; options under "SDK step").
  - Smaller built-in font tables (`7e1476442`): TAKE as its own task, gated on pixel-identical renders.
    Ported 2026-12-04 on branch `font-tables` in the commit `perf: shrink built-in font tables (ported from
    upstream 7e1476442)`: every render identical (all 120 faces glyph by glyph at scales 1-3; Home, Settings
    and a reader page in the simulator, 0 differing pixels), `default` flash -404,888 B and `picco` -404,728 B,
    RAM unchanged. Fork adaptation: the lookup API (index sentinel for solid blocks, no `GlyphBitmapSource`),
    a device-build `#error` instead of upstream's `#warning`, output in `.pio/builtin_fonts/<env>`.
    `docs/font-tables-2026-12-04.md`, review `docs/adversarial-review-2026-12-04-font-tables.md`.
  - PSRAM page rendering on the Picco (`d22703897`): TAKE as its own task, with before/after timing on the Picco.
    Ported 2026-12-04 (see "PSRAM render port"); device timing UNCONFIRMED.
  - Serial tap/key hooks (`1fc308cb6`, `3393b179f`): SKIP.
  - Picco SDK touchscreen wake (`8bff3d2`) and AW32001 charger (`74a36ef`): TAKE, one at a time in the SDK step.
    Picked 2026-12-04 (see "SDK step").
  - Picco heap check (`a71161f31`): TAKE, with the SDK step. Ported 2026-12-04 (see "SDK step").
  - SDK pointer bumps (`6e1b657e3`, `ee5e25ea8`): not taken as bumps; the wanted SDK commits are picked one at a
    time instead.
  - Custom UI font setting (`5c4e609c0`): RULED SKIP, owner 2026-12-04 (System font stays the only
    menu-font choice).
  - UI font hinting (`0527d0eab`): RULED TAKE, owner 2026-12-04 after renders; ported in the commit
    `feat: autohint the UI fonts (ported from upstream 0527d0eab)` (`--force-autohint` on all UI cuts, 1x and
    2x/3x; SemiBold/ExtraBold weights, 1-bit threshold and TAB glyph not ported).

- `b1d53ba81` "add orangutan translation (#2992)" — **N/A, owner ruling
  2026-08-15.** This fork ships two languages deliberately; a novelty third is
  out of scope. Declined on scope, not on risk: the commit is mechanically
  safe, since `_order: 34` appends and no persisted `language` index shifts.

- **TeX Gyre Heros' tight `at` — accept, owner ruling 2026-08-24.** He reported
  it ("treatment has `t`s that are very close"), it was measured, and the fit
  is the face's own: 35/1000 em at that junction against Libre Franklin's 107,
  plus a `t` whose 16 px bitmap eats its own right sidebearing. Nothing in this
  pipeline is implicated — the ASCII kern shortcut is exact across 79,524
  pairs. Offered loosening pairs and dropping the family; he chose neither.
  Heros ships unmodified and this does not reopen.
  Full measurements: `docs/heros-letterfit-2026-08-24.md`.

- **SD plugin system — RULED SKIP, owner 2026-11-27.** Asked "take it or skip
  it?", the owner answered "skip". It covers `2600a79ea` (117 files) and every
  commit built on it: `5b1f0605f`, `f331030f3`, `eced576be` (batch 6), and later
  every upstream commit that only serves plugins (catalogs, Plugin Hub, plugin
  events, the plugin job queue, `/api/relay`, `/api/crypto`, `/api/fetch`,
  `/api/plugin-fs`, the Plugins web page). Skip those without asking. Reasons
  given to the owner: it hosts what the fork deleted or ruled out (OPDS,
  KOReader sync, catalogs); its `sleep.enter` event brings Wi-Fi up on the way
  into sleep, against the fork's owner-initiated-Wi-Fi-only reading; about
  10,700 lines plus about 29 follow-ups already in the backlog; new relay and
  plugin-file endpoints on the web server.

- **Redaction blocks — RULED TAKE, owner 2026-11-28.** Asked "take it or skip it?" about `7394e40fa`
  (solid rectangles for U+2588 and U+25A0 when the reading font lacks them), the owner answered "take".
  Taken in batch 7 (fork `587d26f5d`).

- **Image viewer for JPEG and a confirm before Set sleep cover — RULED TAKE, owner 2026-11-28.** The questions as asked: he was given this list, "Image viewer: open JPEGs and confirm before Set sleep cover; Clip and highlight text; Restyled device web pages; Swipe to delete in lists; Settings checkboxes and upstream's keyboard; The Library view from batch 5", and answered "yes to image viewer and sleep cover set, no to rest". Taken as `15503ac34`
  and `6d649b66f` (branch `campaign-b7b`, see the Batch 7 section).

- **Six features — RULED SKIP, owner 2026-11-28, "no to rest"** (same question and answer as above). For each, later
  upstream commits that only serve it are skipped on this ruling:
  - Clip and highlight text (`d7fcc7cec`).
  - The device web UI restyle (`5789260cd`).
  - Swipe to delete in lists (`ba39565ce`).
  - The settings checkbox look (`d1509d073`).
  - Upstream's keyboard layout and look (`b145c1431`, `8e30a699a`, the keyboard hunk of `ce9f5c28e`, and batch 4's
    held `d5d2d67a5` and `b0b844fcc`, which the question grouped with it).
  - The Library view (batch 5 question 1: the remainder of `652ae0d83`, `bac8f73c2`, `6c83eddbf`, `10d0aa1ec`; and
    batch 6's `4a6283db9` and `28132052f` behind it).

- **Links in the reader — RULED SKIP, owner 2026-11-27.** Asked "Keep the
  fork's footnote list, or adopt upstream's selectable links?", the owner
  answered "list". The fork keeps its footnote list and non-interactive links.
  Covers `b88b653a7` (better footnotes navigation), `e6af0c951` (footnote
  selection with power button), `664528b28` ("Links and footnotes" label),
  `099e89bcb` (reopen on the viewed page after following a link), and settles
  batch 4's held `7bcc3a692` (tap a link to follow it) as SKIP. Later upstream
  commits that only serve on-page link selection or the link stack are skipped
  on this ruling.

- **TXT and Markdown through the EPUB pipeline — RULED SKIP, owner 2026-11-27.**
  Asked "keep the fork's plain-text reader, or adopt upstream's EPUB-style
  rendering for `.txt` and `.md`?", the owner answered "plaintext". The fork
  keeps `TxtReaderActivity` and its wider plain-text types (json, log, csv,
  xml, yaml). Covers `9c103c87f` (23 files; it deletes `TxtReaderActivity`).
  Later upstream commits that only serve TXT or Markdown in the EPUB pipeline
  are skipped on this ruling; a fix to shared layout code that happens to
  mention Markdown is still judged on its own.

- **Paragraph Indentation setting — RULED SKIP, owner 2026-11-27.** Asked "add
  the Paragraph Indentation setting, or leave indents to the book?", the owner
  answered "leave". Paragraph indents stay with the book's own CSS; no setting
  overrides `text-indent`. Covers `458be7ed2` (Off, 1-5 spaces; a page-format
  change). Later upstream commits that only serve that setting are skipped on
  this ruling.

### The two currently outstanding (2026-08-03)

Both are `REVIEW`, both are genuinely mixed, and neither is a drive-by:

- `9c48609f` "Make bookmarks survive re-pagination" — live parts touch
  `Section.cpp/.h`, `Page.h`, `ChapterHtmlSlimParser.cpp`,
  `EpubReaderActivity`; the rest is bookmark/KOReader code this fork deleted.
- `0f747b82` "make EPUB sync positions content-based (#2805)" — live parts
  touch `ParsedText`, `Section`, `ChapterHtmlSlimParser`, `EpubReaderUtils.h`
  and three docs; the rest is KOReader sync.

Both land in the Epub layout engine, which this fork has already changed (the
per-page word-anchor LUT, `section.bin` v35). Treat them as real work, not
housekeeping.

## Sync of 2026-11-07/08 — what was taken, what was not, and the backlog

Owner: *"commit, push, pull in all upstream work"*. Measured before starting:
**949 ahead / 466 behind** `upstream/develop`; the merge base is `1a7f5a9e3`
(2026-07-31), so everything since has come over by cherry-pick only. `git
cherry` put **459** commits genuinely absent (7 already present by patch id).

**Triage (scratch script, reproducible from the commands below).** 4 touch only
the removed prefixes (`repo-status.sh`'s list); 63 name an out-of-scope subject
(themes, KOReader, PDF, CI/docs churn — reviewed by subject, not taken); 392 were
candidates. A sequential `cherry-pick --no-commit` probe of all 392, in upstream
order, on a throwaway worktree off `origin/main`, with `freeink-sdk` pointer
moves dropped (the SDK is a fork branch here): **42 apply clean, 350 conflict**.

**Taken: 36 of the 42** (39 picked, 3 reverted below), each with `-x`, on branch `upstream-sync-2026-11-07`
(fixes, perf, build pins, bidi/keyboard UTF-8, XTC cover grayscale, progressive
JPEG patch, font interval dedupe, `USE_SPI_ARRAY_TRANSFER=1` for ~3x SD reads,
web upload niceties, docs/templates/license).

**Held for the owner (applies clean, but a user-visible choice):**
- `99c2f09d1` vector font (.ttf/.otf) upload in the web server — **RULED
  2026-11-08: SKIP, together with the renderer it needs, `aaf683798` ("Add
  TrueType fonts on PSRAM boards", 43 files, +2,161).** The campaign has not
  reached `aaf683798`; when it does, skip it on this ruling. Facts the owner
  ruled on: upstream compiles the TTF path out without PSRAM
  (`lib/EpdFont/VectorFontSupport.h`, `BOARD_HAS_PSRAM`), so it would be
  Picco-only; it needs FreeInkFont (FreeType) from `freeink-sdk/libs/font`,
  which the fork's pinned SDK `1dc07f67` lacks; the gain is skipping the
  builder (whole font, any size, drop-in), the cost is on-device outline
  rasterizing (speed unmeasured), losing the `.cpfont` tuning (synthetic
  styles, `baseline_shift_em`, ramps), a Picco-only look, ~110 KB flash.
  Owner chose "Skip both".
- `965722cf8` Libron in Manage Fonts downloads — **RULED 2026-11-08: SKIP.**
  Owner, after seeing the same page of *Anne of Green Gables* set in Libron, Edgar,
  TeX Gyre Schola and LibrisADF by the firmware's renderer: *"libron is too
  ugly"*. Do not re-offer Libron. Proof page (tailnet):
  `soup.taild108cf.ts.net/proofs/2026-11-08-libron/`.
- `bde0809a4` build release candidates from `develop` — a branch this fork does
  not use.

**Applied clean but reverted on this branch — they need code from conflicting
upstream commits:**
- `2a8c1ec55` cache-clear warning inside the dialog: calls
  `OptionPopup::showMessage`, which arrives in a conflicting commit.
- `0a9077722` X3 BQ27220 design capacity: needs `RenderLock::Mode::Try` and
  `BatteryMonitor::loadDesignCapacity`, likewise.
- `e31dcbb08` "don't recompile Arduino IDF libs": **REJECTED, do not retake
  without a ruling.** Its `scripts/patch_pioarduino_cache.py` REWRITES the
  shared pioarduino builder (`~/.platformio/platforms/espressif32/builder/
  frameworks/arduino.py`) for every checkout on the machine, and writes the
  `sdkconfig.defaults` reuse marker per chip family — the exact Picco/Sticky
  build trap in `docs/picco-port-2026-11-05.md` (both are esp32s3). It also
  broke the clean X4 build (`.dummy/sketch.cpp: Arduino.h`). The builder text
  was restored by hand and its `sdkconfig.crosspoint` removed the same night.

**The backlog that remains (as of `818a15400`, 2026-11-07):** the 350
conflicting firmware commits, the three held above; **simulator** upstream: 39
absent by patch id, 10 clean (mostly stubs for upstream firmware features this
fork does not have — SD plugins, clippings, `HalMemory`), 29 conflicting;
**freeink-sdk** upstream (`Free-Ink/freeink-sdk`, the fork's parent): 335 absent
by patch id against the pinned `1dc07f6`, many for boards this fork does not
build. Taking the conflicting set is a per-commit, by-hand campaign under the
rules above.

**Owner ruling 2026-11-08: "All of them".** Every applicable upstream commit is
taken, by hand, in upstream order, in batches, each batch built (X4, Picco,
simulator), gated (`tools/latency/gate.sh`, host tests) and pushed before the
next. "Applicable" still means the standing rules: hunks in removed subsystems
are dropped, scope rulings above stand (the three held commits stay held until
asked), and every skip is recorded below with its reason. Progress is logged
per batch under "Campaign log".

**Owner ruling 2026-11-08, FUI lists: "Adopt FUI".** Upstream `9e3cea2e5`
("convert all lists and tabs to FUI", 89 files) is taken: every list and tab
screen moves onto FreeInkUI's `UiListActivity` / `UiTabListActivity` /
`UiAppHost`. It is ported by hand as its own work item, and the fork's rules are
then re-applied on top of it, not dropped: cursor moves fire on PRESS with hold
paging (`docs/ui-conventions.md`, 2026-11-07), the press-vs-release Confirm
inventory, `OptionPopup` as the one modal, the Lyra Six list metrics, and the
lag work (windowed presents, no duplicate renders). The 27 later upstream
commits built on it are then taken normally.

### Campaign log

**Driver, from 2026-11-08 10:30:** the session "Planck play button mouse
clicks" (worktree `.claude/worktrees/campaign-b3`, branch `campaign-b3`) is
taking, in this order: the `a757b9d10` reader-base port (ruled "Adopt, keep
fork behavior") with `63fcbab02`, then batch 3 onward from `62e84a16f`. Batches 3-5 are pushed; batch 6 (after `fca8f55f5`) is next, same driver.
**Owner questions (owner, 2026-11-08: "just coordinate everything with the other
chat directly"):** the session "Picco serial watcher and hello world boot" asks
the owner every held decision and records the ruling here; the driver does not
ask, and re-reads this file for rulings before each batch. The
`81e192709` light-sleep revert is left to whoever gets the owner's answer. A
second session starting a batch or the reader port should fetch `main`, read
this line, and take something else (or nothing) to avoid porting the same
commits twice.

**Taken EARLY, outside the batches (2026-11-08, owner: "yes to any bug fixes",
fork survey §0).** The campaign driver should mark these ALREADY when its batch
reaches them, not port them again:

- `149dd53299` chunked zip size lookup for huge spines -> "fix(epub): chunk the
  zip size lookup so huge spines do not abort".
- `10cb2c3b29` try-lock for the reader's idle work -> its `RenderLock::Mode::Try`
  half only, in "fix(reader): loop() reads section only under a tried render
  lock…". The `main.cpp` hunk (loop skips a frame while the lock is busy) was
  NOT taken.
- `f8936ba67c` -> the early-stop half only ("fix(reader): a press stops the
  background chapter build…"); the deque and finish-in-idle halves were NOT
  taken.
- SDK `69349ec` ("Remove dark background hint feature", taken from upstream
  earlier) is REVERTED in the fork's SDK (`c7fc361`) and the hint is public;
  an upstream SDK move that deletes it again must not be taken blind.
- Not upstream commits, recorded here because the SDK pointer moved:
  `freeink-sdk` now points at `e05bb17` (Picco frontlight table, Picco battery,
  TMA525C track-id guard and its two-finger latch, UC8279 0x03/0x67, the dark
  re-drive), on top of the `picco-a-sdk` pin `1dc07f6`. A later SDK bump must
  carry these six.


**Taken EARLY, 2026-11-27 (batch 6 clean picks, owner-approved; 7 commits from the backlog probe).**
Each was read against the fork's code before it was kept. Worktree branch `campaign-b6`:

- `93e98bb78` pin pioarduino in release.yml -> ALREADY, not taken: `release.yml:101-112` already holds the step (fork `8fbac2827`, `f4f8494de`); the pick applies clean but would duplicate it.
- `87f9c34c6` zip central directory, one read per entry -> TAKEN (fork `860011b28`), plus a new host suite `test/zip_file`. Adapted: its CMake dropped `lib/hal/HalMemory.cpp` and the hal include dir (the fork has no HalMemory unit, same as `test/inflate_stream`).
- `6251054be` merge the two sleep image directory pools -> TAKEN as fork `26c927c9d`, as is. USER_GUIDE.md said the second directory was "a fallback"; corrected.
- `d663dcc6f` show every sleep image once, shuffled, before repeats -> TAKEN as fork `9b4eb9dff`, as is. `state.json` drops `recentSleepImages` and friends and gains four `*LcgCount/*LcgState` keys; old keys are ignored and the shuffle simply restarts (no compat, owner rule). No cache is involved. Nothing else in the fork read the removed fields (grep).
- `a4f64a3b6` XTC bit depth from its pages -> TAKEN as fork `63a999222`, plus host suite `test/xtc_parser`. Nothing caches by bit depth (a mismatched file failed at its first page before), so no cache bump.
- `209cb53a7` blocked activity time is not idle -> TAKEN as fork `468af6bde`. Also adds each pass's `activityManager.loop()` time to `lastActivityTime`, so ordinary loop work makes the idle timer run slightly slow; upstream accepts this. The fork's Picco USB-power branch and light-sleep idle test read the same variable and are unchanged.
- `bb7b65399` web rename keeps the extension -> TAKEN as fork `5b5bb4d05` (HTML only).

No `freeink-sdk` pointer move in any of them. No translation unit added, deleted or renamed (the two new tests are host-only). No section, book.bin or CSS cache bump.

Gates: `pio run -e default` (X4) SUCCESS, RAM 59,628 B (18.2%), Flash 4,881,821 B (74.5%). `pio run -e picco` SUCCESS, RAM 72,104 B (22.0%), Flash 4,688,686 B (31.0%). Host tests (`cmake -S test -B build/test`, `ctest -j4`): 993 of 993 run pass (17 of them the two new suites; 9 disabled or skipped by their own gates). `pio run -e simulator` SUCCESS and `tools/latency/gate.sh` OK (14 turns, 2 Home entries, 2 Settings moves). Both first failed at `src/network/WebDAVHandler.cpp:129` (`String` has no `toLowerCase`) because `~/src/crosspoint-simulator` on this Mac was 37 commits behind its `origin/main`; they passed once that checkout was fast-forwarded to `d4e448b0`. Device behavior (zip speed, shuffle order across real sleeps, XTC files with mismatched headers, idle timeout) is UNCONFIRMED on device.


| batch | upstream range | taken | partial | skipped (why) | pushed as |
|---|---|---|---|---|---|
| 1 | `0f747b82a`..`9e3cea2e5` (25) | 6 (`046827fc3` `1582e70ef` `596f0d3f7` `e4aae7bae` `2cac59714` `86eb1cbde`) | 3 (`5eec70de3` IPA except the two `reading`-set recipes; `d4733bfc6` CI split only, release.yml and sticky envs dropped per B-004; `7f8b005ae` AGENTS.md symlink only) | ALREADY 10 (incl. `d720891b2` dark mode = fork's whole-UI `c2d26ae29`; `4e6190357` X3 display/battery/crypto); SKIP 5 (`0f747b82a` superseded by word anchors, `9c48609f8` + `0423276d2` bookmarks/KOSync deleted, `fecb9eb3a` + `e9c3a166f` dictionary deleted in `1d37cb851`); FLAG 1 `9e3cea2e5` FUI -> ruled "Adopt FUI", ported separately | (this push) |
| FUI | `9e3cea2e5` (1, owner ruling "Adopt FUI") | | 1, by hand + 5 fork-rule commits (see "FUI port" below) | | (this push) |
| reader base | `a757b9d10` (1, owner ruling "Adopt, keep fork behavior") + `63fcbab02` | `a757b9d10` by hand as `69f7430aa` | | SKIP `63fcbab02` (TXT `skipPages()` end sentinel: the fork has no skipPages, chapter skip retired 2026-09-01) | `71dc70df5` |
| 2 | `e970abae8`..`57c692fe8` (40) | 10 (`e970abae8` `25cf99b21` `99724aa79` `618608e84` `6a501bba5` `c6fe67d48` `27f964b3e` `eef205044` `a4a03c6b4` `7e42d0707`) | 9 (`268c27f7d` Transparent sleep screen, appended as value 14; `48e39eb0e` reposition clearing on the fork's three-stage anchors; `4970ef1f6` PNG overlays + PNG viewer; `33f07db71` post-delete nav lock only; `bbca4886c` X3-UC8279 edge-button fix only; `d3b3b5669` dimension guard/8 MP/decode yield, not the image-margin clamp or single-base image refresh; `8eea7f865` Wi-Fi only; `a0daab994` font layer only; `93d572fcb` arabic preset only) | ALREADY 4 (`70faa29da` = `816011c42`; `e715532f9`; `080b1d719` = `ca1850a91`; `28377310d` fork has Wider/Widest); SKIP 15 (deleted subsystems: dictionary x2, status bar, Ubuntu UI face x2, font download; `b1d53ba81` ruling; `4d764de9c` press/release ruling; `413a1bd9d`+`151414d8c` revert pair; `81fd32237` would drop `.claude/skills`; `63fcbab02` needs `a757b9d10`; `b3d1e79d0` fixed-height Lyra rows; `75c079fe7` SDK-only; `da3d50c24` fork's own table columns); FLAG 2 (`a757b9d10` reader consolidation, `81e192709` light-sleep revert). Caches: section 67 -> 70 (renumbered when rebased over page-space v67, `docs/page-space-2026-11-08.md`), book.bin 11 -> 12 | (this push) |
| 3 | `62e84a16f`..`25bbfae76` (40) | 5 (`5182d27e2` `b6746c1df` `c484dc72b` `8141d7b9c`+`820d0b96a`) | 5 (`cdbe2a779` en/es only; `8bc1603e8` no SDK bump; `86976ab23` log only, fix ALREADY; `790a0817e` guard restores the prior mode; `52444a0c9` block-close insets, `!important` ALREADY) | ALREADY 6 (empty picks); REJECTED 1 (`e31dcbb08`); SKIP 16 (deleted subsystems, other boards, Swedish, fork Settings/list chrome; see "Batch 3" below); HELD 4 (frontlight panel x4, X4 Classic... see below) + RULED: wake rule x2 SKIP ("go with rec"), USB MSC BUILD for the Picco ("build"). Caches: section 70 -> 71, CSS stays 11 | (this push) |
| 4 | `84fcff848`..`e33e3cf39` (50) | 11 (`309923156` `ce6c6cbce` `5fcd26330` `93b6fe111` `b5fb406f5` `03c484778` `6eda8f0b7` `3e60e1302` `c33a8b0e8` `c80c537f2` `0475e6938`) | 7 (`badfa95ff` `365618e47` `9d2f234e1` `54337e6d7` `b7bceb56c` `f437bb506` `2b2ba72f0`; see "Batch 4" below) | ALREADY 7; SKIP 18 (deleted subsystems, other languages, fork-curated font ids); HELD 7 (keyboard layouts, link tapping, language fonts, pioarduino bump, grayscale SDK series x2, X4 Classic CI). Plus a fork fix from `da3d50c24` (skipped-subtree close guard). Caches: section 71 -> 77, book.bin 12 -> 13, CSS 11 -> 12 | (this push) |
| 5 | `123f3760e`..`fca8f55f5` (50) | 6 (`f64ba736a` `3555ff556` `3f874f847` `f4b4ff06c` `8e10f51df` `04ca1d53c`) | 3 (`652ae0d83` OPF metadata fix only; `92ef5707a` grey bins only; `3f70f5dfc` MEM gate only) | ALREADY 8; SKIP 18; RULED SKIP 1 (`aaf683798`); HELD 14 (9 owner questions). Plus six fixes from the adversarial review. Caches: section 77 -> 78, book.bin 13 -> 14 | (this push) |
| 6 | `0f01106ad`..`8e30a699a` (50) | 8 (`f03d7f4db` `1d61100f9` `a70ade72e` `794ac97f4` `637ad4a5e` `457f64c69` `e2dfdeaf9` `fc4feed7e`) | 7 (`6410894cd` Spanish key only; `a09460975` list captures; `10cb2c3b2` predicate only; `56c677f68` probe loan; `f1d0af1af` 4 of 5 bugs; `ce9f5c28e` already; `e9245489f` patch 0001 already) | ALREADY 12; SKIP 8; RULED SKIP 8 (plugins x4, links x4); HELD 6 questions, not yet asked. Caches: section 79 -> 80 | (this push) |
| 7 | `50823ffa1`..`83f9cc058` (50) | 5 (`bb855ef93` `0a9077722` `aad48b40d` `d5693c321` `9dfa92ba2`; plus `7394e40fa` RULED TAKE 2026-11-28, and a read-aloud fix from the adversarial review) | 0 | ALREADY 5 (incl. `93a14afd9`, found already in the SDK pin); SKIP 31 (incl. `bbb45c39a`, dropped after review F1); NOT PORTED 2 (`fdf5f76c0`+`28971493d`, needs a heap measurement and the `unloadAll` fix; `9610da702`, needs a human look and a heap soak); the four HELD questions ruled 2026-11-28: `15503ac34` + `6d649b66f` TAKE (branch `campaign-b7b`), `d7fcc7cec` `5789260cd` `ba39565ce` SKIP. SDK pointer 119f3ed -> 65c8bd8 (one cherry-pick, branch `campaign-b7`, unpushed). Caches: section 80 -> 83 | (this push) |
| 8 | `f2120a3f8`..`ddadc36f0` (50) | 11 (`7365c1acd` `75c1c8343` `089e7ae5f` `696fcc5c0` `cac12269c` `1bd323ddb` `130560437` `19985520b` `2a8c1ec55` `30ca03df6` `ddadc36f0`) | 2 (`e852510ff` save path only; `e78f09fd1` en/es only) | ALREADY 5; SKIP 26 (incl. upstream Picco `261726f61` `49b84fdc1`, candidates listed); HELD 6 (BLE page turner x2 (ruled SKIP 2026-12-03), NotoSerif to SD (ruled SKIP 2026-12-03), static GIF (ruled SKIP 2026-12-03), sleep overlay, epub rendering). Caches: section 83 -> 86, CSS 12 -> 13 | (not pushed) |
| 9 | `b912e0009`..`10709120e` (50) | 9 (`b912e0009` `f8936ba67` `3e2af4878` `c6a2e3113` `8b2ba5e9f` `4663d1774` `9c3fbdd15` `daf0c1774` `31dc683f9`) | 2 (`83df537d1` kern-safe early exit only; `c1d99e569` exact-length check only) | ALREADY 5; SKIP 30 (incl. upstream Picco `fb2a8a8f1` `8f4d035cb`, candidates listed); HELD 4 (font registry paths, B/W images, line spacing percent, scaled sleep images). Caches: section 86 -> 88 | (not pushed) |
| 10 | `6b863e485`..`1d3536f06` (50) + 3 ruled ports | 4 (`4042e4548` `ad53eb645` `91e9efc37` `1d3536f06`; plus ruled `51089beb2` `5d1142c18` `60d3c8bbd` (scaling half)) | 3 (`057e16a45` minify only; `42d58daaa` Spanish only; `2ec01c966` no plugin-job pool) | ALREADY 4; SKIP 37 (incl. plugins x13); HELD 2 (`37138937b` SDK bump, `136c26553` license notices). Simulator stubs on its `campaign-b10`. Caches: section 88 -> 89 | (not pushed) |
| 11 | `818a15400`..`4084e3afe` (50) | 4 (`4da7bb900` `4b6fdece1` `3a5bfac37` `57bdfb85e`) | 5 (`9d76fc7b9` PROPFIND 403 only; `3c42dfdef` live hunks; `82e2ab0c1` finalizeBuild release only; `82bd44e48` clean files only; `9ac347573` onExit only) | ALREADY 5; SKIP 31; follow-ups `6658bf6e3` `b0a1206c6` (review); HELD 5 (`f8db833f1` CJK font, `20c086117` OptionPopup scroll needs SDK, `5058eb436` `6e7caa222` SDK display series, `472021cb7` Indic shaping). Caches: section 89 -> 90 | (not pushed) |
| 12 | `fdac1f9f9`..`68d2bc00c` (61) + 2 ruled ports | 12 (`fdac1f9f9` `3331d1896` `c92ee9ebc` `b824acb78` `cf27f9e3c` `1a9fdc10d` `cdd0f3316` `f7e5e655d` `68c22f144` `5b0c7c65f` `4a5b7ce9e` `68d2bc00c`; plus ruled `072b6fc74` `136c26553`) | 5 (`9d8b021f3` ScopedTempDir; `08d9d68de` truncated book.bin; `a2b0d48b0` Spanish only; `4c36e7cc0` selection only; `d4bc48688` settings string check) | ALREADY 4; SKIP 31 (incl. CJK follow-ups `352877f1a` `47a4e9e5d` by ruling); HELD 9 (`7e1476442` font tables, `5c4e609c0` UI font, `0527d0eab` UI hinting, `a6be7fd06` TLS needs SDK, `d22703897` PSRAM render, `1fc308cb6` `3393b179f` serial hooks, SDK bumps `6e1b657e3` `ee5e25ea8`); review fix `1adad697b`. iOS source list on simulator `campaign-b12`. Caches: section 90 -> 92, book.bin 14 -> 15. Current to upstream head | (not pushed) |


### FUI port (`9e3cea2e5`), 2026-11-08

Upstream's "convert all lists and tabs to FUI" taken by hand, then the fork's
rules re-applied as separate commits (press-fired list moves, the Confirm
press/release inventory, Lyra Six painting the rows, a lag-gate check, the
Picco's input rules). Each commit message carries the detail; the shape:

- **On the base (`UiListActivity`):** Settings (flat, so not
  `UiTabListActivity`), Typography, the time zone list, Browse Files, Recent
  Books, both chapter lists, footnotes.
- **Fork adaptation of the base:** rows are described one at a time
  (`describeRow`) and only one page is described per render (`drawRows`),
  instead of upstream's prebuilt `ListItem` vectors; the rows are painted by
  `GUI.drawList` (Lyra Six) with one FUI hit rect per row, so the look and the
  paged layout are unchanged; `activePopup()` hosts `OptionPopup`.
- **Not converted (each on its own loop, with the reason in the port
  commit):** Wi-Fi selection, Manage Files, the interval slider, the font
  pickers, the colophon. `Activity::handleListTouch` and the list hit-test
  helpers stay for the first two.
- **Dropped from the commit:** OptionPopup's FUI rewrite and the FUI
  `drawHeader` (both change the Lyra Six look), BoardConfig viewable insets
  (same values; would pull BoardConfig into host tests), the edge-swipe
  refactor, every hunk for deleted subsystems, the reader's latched page turn
  (not list work; unevaluated against the fork's own turn path).
- **Evidence:** simulator screenshots of Home (both pages), Recent Books,
  Browse Files, Settings, the Reader Font picker and a chapter list are
  ink-identical to `origin/main`; a scripted session gives the same refresh
  count, frame hashes and present windows. `tools/latency/gate.sh` now also
  fails a Settings row move that is not a windowed present.
- **Open:** three new translation units (`UiListActivity.cpp`,
  `UiTabListActivity.cpp`, `UiAppHost.cpp`) make the simulator's iOS source
  list stale: regenerate `crosspoint-simulator/cmake/CrossPointSources.cmake`
  (CLAUDE.md, "Adding or deleting a translation unit"). Device builds (X4,
  Picco) were not run for this item.


### Batch 2 gates (2026-11-08, after rebasing onto `3487265ff`)

**Pushed as `ad6f614ce`** (21 batch commits rebased onto main, plus the gate
record). The branch `upstream-campaign` (worktree `.claude/worktrees/upstream-sync`)
still points at the PRE-rebase copies, head `ec1fd5f00`, whose section bumps
read 67-69. Do not push it or rebase it: point it at `origin/main` first. Batch
3 starts at upstream `62e84a16f` (392 non-merge commits after `57c692fe8`
remained on 2026-11-08). Both owner decisions are ruled (2026-11-08, below): `a757b9d10` "Adopt, keep
fork behavior"; `81e192709` "Keep, guard USB".

Run by a second session once the campaign session had stopped with batch 2
committed but unbuilt and unpushed. On the rebased tree: `pio run -e default`
(X4) SUCCESS, `pio run -e picco` SUCCESS, `pio run -e simulator` SUCCESS,
`tools/latency/gate.sh` OK (14 turns, 2 Home entries, 2 Settings moves), host
tests 786 of 787 pass. The one failure is `ActivityInputTest` NOT BUILT, and it
is not batch 2's: `src/network/SavedWifiJoin.h` gained `WiFi.mode/begin/
disconnect/setScanMethod/setSortMethod` calls in `d1f0f33cc` (2026-10-20) that
`test/activity_input/stubs/WiFi.h` (last changed `024f1a30f`, 2026-09-06) never
stubbed, so that suite has not compiled since 2026-10-20. Open, not fixed here.
The first X4 attempt died on `sdkconfig.h: No such file or directory`, the
fresh-worktree scaffold fault in `docs/contributing/device-build-from-a-clean-tree.md`
(fault 1); clearing it as that doc says fixed it.

### Batch 2 (2026-11-08): held for the owner, and what the SDK still lacks

Report: the campaign scratchpad `batch-02-report.md`; each commit message
carries its own detail. Recorded here because each is a decision, not a
port:

- **RULED 2026-11-08 — `a757b9d10` reader consolidation: "Adopt, keep fork
  behavior".** Taken, ported by hand like FUI, and the fork's reader behavior
  re-applied on top and proved unchanged: press-fired page turns, the
  side-button chords, Find, the fork's end-of-book screen, no reader menu or
  status bar, deferred anti-aliasing, the next-page prerender, the idle
  prewarm and its touch gating. `63fcbab02` then follows. (Original flag
  below.)
- **FLAG `a757b9d10` "consolidate reader activities"**: turns
  `ReaderActivity` into an abstract base the Epub/Xtc/Txt readers derive from
  (shared loop, refresh cadence, end-of-book options, back navigation). The
  fork's readers diverge heavily there (press-fired overlapped turns, chords,
  Find, its own end screen, no reader menu), so it is an architecture
  decision. `63fcbab02` (TXT `skipPages` end sentinel) waits on it.
- **RULED 2026-11-08 — `81e192709` light-sleep revert: "Keep, guard USB".**
  Not taken. Upstream's reasons, from PR #3077's discussion (not its commit
  message): devices freezing when USB was plugged in, a user who could not run
  without USB connected, and an unreproduced ~40 mA idle report; the revert put
  an X3 back at 9.79 mA idle. The fork keeps light sleep (upstream's own X3
  figure: idle 9.68 -> 2.78 mA) and the work built on it, and guards the
  plug-in path instead: the X3/Picco power check polls every 200 ms (was 1 s),
  light sleep stays off for 3 s after USB was last seen by either signal, and
  both nap paths (`HalPowerManager::lightSleep`, the e-ink BUSY slice) use
  `HalGPIO::isUsbSleepGuardActive()`. The SOF heartbeat stays in the guard: on
  an X3 with a full battery the BQ27220 charge-current check reads "no USB",
  and the heartbeat is the only signal. UNCONFIRMED on device; if a device ever
  hangs on plug-in, this path is the first suspect. (Original flag below.)
- **FLAG `81e192709` "revert light sleep code but keep battery drain fix"**:
  upstream withdrew #2525; this fork kept it (`816011c42`, [T-017]) and built
  on it (Picco slices `f09e426e2`, the lag plan). The part upstream kept is
  already here (`EpubReaderActivity.h` `skipLoopDelay`).
- **Held from `bbca4886c` (X4 Pro / PaperMono)**: the two board targets and
  their CI/release jobs, and the frontlight quick panel with its top-edge
  swipe, which would also reach the Picco (it has a frontlight). Only the
  X3-UC8279 edge-button fix was taken.
- **Held from `d3b3b5669`**: upstream's single base refresh for image pages
  in place of the double FAST; the fork's image path is the lag-plan F7
  shape and wants a device comparison first.
- **Not taken, no ruling needed:** `66a7ae10e`/`d72ae2ac8` restyle the
  Ubuntu UI face this fork no longer ships (Libre Franklin is pinned).
- **freeink-sdk commits upstream's pointer moves reach that the pin lacks**
  (`git cherry` against `1dc07f6`), worth a look on the SDK fork:
  `43b621e` (drop a redundant `exists()` in `openFileForRead`, a saved SD
  call per open), `5c01a9c` + `a4976be` (perceptual gamma for the
  frontlight; `HalFrontlight` drives `FrontlightManager` (Picco only, per its fork note), so this likely moves
  the Picco's brightness curve). The rest are touch, list-layout (`fui::list`,
  unused here) and other boards.

Commands:
```bash
git fetch upstream && git cherry origin/main upstream/develop      # '+' = absent
git rev-list --reverse --no-merges origin/main..upstream/develop   # probe order
# per commit, on a throwaway worktree: cherry-pick -x --no-commit; drop the
# freeink-sdk path; CONFLICT -> abort; empty -> present; else commit
```

### Batch 3 (2026-11-08): `62e84a16f`..`25bbfae76`, 40 commits

Probed one at a time against `69f7430aa` on a throwaway worktree, ported in
upstream order on `b3-work`, then rebased onto `a5e076efd`. Each commit
message carries its own detail; the decisions:

- **TAKEN (5):** `5182d27e2` htmlToPlainText heading breaks (with its
  `HtmlToPlainTextTest`; the dictionary caller is gone but the converter is
  still built); `b6746c1df` CSS cache retry, merged by hand. The fork's heap
  scratch, the heap floor (it now also stops rule growth), book notes and the
  stale-cache delete are kept; `CSS_CACHE_VERSION` 11. `c484dc72b` sparse
  kerning and Zopfli: the fork's larger `convert-builtin-fonts.sh` matrix kept,
  `--zopfli` on every `--compress` call, and all 169 tracked headers
  regenerated, because `EpdFontData` gains fields mid-struct and the headers
  initialize it by position. That includes the 32 retired-family 2x/3x headers
  the script no longer makes. `8141d7b9c` style-aware prewarm, with
  `820d0b96a` folded in; the new suite gets a one-macro `HalDisplay.h` stub.
- **PARTIAL (5):** `cdbe2a779` language ordering. Taken: `gen_i18n.py`, the
  `_bcp47` codes for en/es and `docs/i18n.md`; the other 31 yaml do not ship.
  `8bc1603e8` USB detection by charging state: the HalGPIO fallback is taken,
  the SDK pointer is not (`isCharging()` exists at `1dc07f6`). `86976ab23`
  ZipFile underflow: the fix was ALREADY here, and only the `LOG_ERR` is new.
  `790a0817e` Wi-Fi power-save off during downloads, with one fork change: the
  guard restores the mode it found, because `CrossPointWebServer.cpp:171`
  turns sleep off for its session and a fixed `WIFI_PS_MIN_MODEM` restore
  would undo that. It needs `esp_wifi_get_ps` in the simulator's stub (pushed
  there). `52444a0c9` paragraph spacing: the block-close restart drops the
  parent's top and bottom insets (section **v71**). Its `!important` half is
  ALREADY: every property path here strips it already.
- **ALREADY (6, empty cherry-picks):** `f58f9b89f` `6c5bc307d` `8665dd7b9`
  `ecc0c4f29` `88ddc9ad0` `a56a7f07a`.
- **REJECTED (1):** `e31dcbb08`, standing ruling 2026-11-07.
- **SKIP (16):**
  - Deleted subsystems: `5a6f3f57f` (the restored long-press shortcuts are
    all deleted subsystems), `b4cd1af6b` and `e7a3bb488` (reader menu),
    `14cdb288b` and `b42927b4f` (KOReader sync), `68be3aec7` (Calibre),
    `7a4c96dd3` (five deleted screens), `dc65ccd9d` (the Manage Fonts
    downloader doc).
  - Fork already differs: `62e84a16f`. Refresh "Never" targets
    `refreshFrequency`, which the fork replaced with `refreshCadence`; night
    mode is the fork's whole-UI dark mode; the touch default is kept by the
    Picco gesture rulings.
  - Settings, UI faces and list chrome: `139de1e76` (Settings is one flat FUI
    list here, with no tab band to hand focus from); `dc7bb07bd` (the Ubuntu
    faces are gone, `main.cpp:86`); `3b73e7fce` (reader-menu style; its list
    margins need SDK `setContentMarginFromScreen`, absent at the pin);
    `f24ef2095` (deletes the theme list drawing that the FUI port still
    paints rows with).
  - Other boards and languages: `f0c655062` and `4638119b2` (X4 Pro),
    `e82b51740` (Swedish).
- **HELD and RULED:**
  - The frontlight quick panel (the held remainder of `bbca4886c`), with
    `8575b1427`, `4f0b4b70f` and `25bbfae76` built on it. Decision: does the
    Picco (it has a frontlight) get the panel and its top-edge swipe?
    **RULED 2026-11-08: NO.** Owner: *"no quick panel"*. Skip the panel,
    its swipe, and `8575b1427`, `4f0b4b70f`, `25bbfae76` with it.
  - **RULED 2026-11-08: the wake rule, `cdd89b1d7` with `e37164ca9`. Keep the
    fork's wake.** Owner: *"go with rec, but make an option setting if it is
    needed"*. No setting is needed. `shortPwrBtn` is pinned to `SLEEP`
    (`CrossPointSettings.h:376`), so `verifyPowerButtonWakeup()` takes its
    `shortPressAllowed` fast path (`HalGPIO.cpp:414`) and every power-button
    wake is accepted at once, which is the short-press wake the owner keeps.
    (The question first told him a hold-duration check was live; it is not,
    and the ruling holds with that corrected.) Not taken from upstream: the
    10 ms "physically pressed at first sample and after debounce" check that
    sends a spurious wake back to sleep, which needs SDK
    `isPowerButtonPhysicallyPressed` (absent at `1dc07f6`), and
    `e37164ca9`'s narrower cold-boot classification, which would change
    whether a Picco cold boot sets `wakePowerReleasePending` (`main.cpp`,
    the PowerButton case). The USB-serial part is ALREADY (fork F8,
    `main.cpp:958`).
  - **RULED 2026-11-08: USB mass storage, `218dc6aaf` -- BUILD it, for the
    Picco.** Owner: *"build"* (asked with "skip" recommended, for the SD
    corruption risk of an unplug mid-write, B-073). Only the Picco can have it:
    its SD is native SDMMC (`platformio.ini:421`), which upstream's
    `HalStorage::beginUsbDrive()` requires (`#error` otherwise), and the
    ESP32-C3 in the X4/X3 has no USB OTG. Upstream enters it from
    NetworkModeSelection, deleted here, so the entry point and the screen are
    new fork work and visual-gated. The SDK fork has `UsbMassStorage` at
    `1dc07f6` but not `SDCardManager::detachFilesystemForRawAccess()`.
    Tracked as its own work item, not as a batch port.
  - The X4 Classic board target, `f021d1e5f`. It needs SDK board support the
    pin lacks; held with the other board targets.

Gates on the rebased tree: `pio run -e default` (X4) SUCCESS, Flash 4,853,635 B. That is 545,166 B (532 KiB) less than the reader-port gate on `69f7430aa` (5,398,801 B). Batch 3's only font or data change is `c484dc72b`, so most of that is likely its sparse kerning and Zopfli (inferred, not split per commit; upstream's figure was 323 KB, and the fork ships more built-in faces). `pio run -e picco` SUCCESS; `pio run -e simulator` SUCCESS; `tools/latency/gate.sh` OK (14 turns, 2 Home entries, 2 Settings moves). Host tests: the first run had four suites NOT BUILT. The CSS cache port calls `Storage.rename()`, which their suite-local `HalStorage` stubs lacked, and two of them tested `loadFromStream()` as a bool. Fixed in `test: four layout suites follow the CSS cache retry port`; after that, 884 of 884 pass. `ActivityInputTest` builds again (fixed in `fca3ea5e8`).


### Batch 4 (2026-11-08): `84fcff848`..`e33e3cf39`, 50 commits

A read-only agent triaged all 50 against `103df0a79`, and each TAKE/PARTIAL was
checked again before porting. Everything was ported in upstream order on
`b4-work`, except that `3e60e1302` moved up to sit right after `b7bceb56c`,
which its parsing depends on. Each commit message carries its own detail; the
decisions:

- **TAKEN (11):**
  - `309923156` Arabic Lam-Alef guard, with the guard moved into
    `applyLigatures()`, so `getLigature()` keeps reporting the face's table
    (the per-ligature switch reads it).
  - `ce6c6cbce` paragraph base direction.
  - `5fcd26330` README link.
  - `93b6fe111` glyph-arena retry.
  - `b5fb406f5` ETag / Cache-Control.
  - `03c484778` web path normalization, safe names and the files-page XSS fix
    (security).
  - `6eda8f0b7` the `hidden` attribute.
  - `3e60e1302` monitor PSRAM subplot.
  - `c33a8b0e8` unique ownership of page elements (ported by hand in its own
    worktree).
  - `c80c537f2` font-cache fragmentation. Upstream measured the back-turn on an
    X3 with idle prewarm running: 1,908 -> 1,720 ms median. The fork keeps its
    12 KB largest-block retention floor, and the hi-res companion takes the
    same accumulate flag.
  - `0475e6938` ROADMAP.
- **PARTIAL (7):**
  - `badfa95ff` vertical-align on internal links. Its test suite needs the held
    `7bcc3a692`.
  - `365618e47` Spanish only: the six keys whose fork value was the older
    upstream text. `STR_RESTORE_LIGHT_ON_WAKE`, from the fork's Picco port, is
    kept.
  - `9d2f234e1` Xtensa panic stack capture and `-DHAVE_MAX_FRAGMENT`.
  - `54337e6d7` the X4/X3-only warning in `fix-bricked-xteink.md`.
  - `b7bceb56c` per-render image failure memo, inflate OOM logs and the PSRAM
    MEM line. No `HalMemory` unit: `ESP.*` already reads `MALLOC_CAP_INTERNAL`.
  - `f437bb506` NFD Hangul composition, with display copies in Browse Files
    and Manage Files; book.bin v13.
  - `2b2ba72f0` `list-style-type: none`, plus the fork's `list-style: none`
    shorthand; CSS cache v12. Numbering was ALREADY here.
- **ALREADY (7):**
  - `4a679d5d4`: the SD part is Picco-only by fork choice (`HalStorage.h:19-23`).
  - `9ba160863`: the idle branch light-sleeps and polls at 10 ms while a
    debounce is pending (`main.cpp:1516-1541`).
  - `483c5cf68`: the `RenderLock` it removes never reached the fork.
  - `77b53171e` `fe6535985` `c4d8c395d` `e33e3cf39`: empty picks.
- **SKIP (18):**
  - Deleted subsystems: `84fcff848` (dictionary), `c3534ed89` (reader-menu
    gesture; the gate it removes is a pinned constant), `a7df86fe2` (font
    download), `da7feed5c` (EndOfBookOptions), `2bad1d09f` (reader menu),
    `8a1a8769d` and `472b5e485` (KOReader sync).
  - Already different here: `8cb0a3908` (four UX fixes, each a deleted path or
    dead code here), `fb0523d36` (a revert of things never taken), `b95965f47`
    and `32a0cadbc` (Ubuntu and upstream font ids; the fork's `fontIds.h` is
    hand-curated), `20d67cb3e` (flat Settings, OPDS deleted), `46d912535`
    (upstream's release asset naming).
  - Version bump and other languages: `3b2032641` (version bump),
    `e6139861a` `233f93ffb` `304ad7897` `320a97a94` (other languages).
- **HELD (7), for the owner:**
  - `d5d2d67a5`: keyboard layout set with a globe key. A new Settings screen,
    and it needs SDK `02d32e6`. **Ruled SKIP 2026-11-28** ("no to rest", with the keyboard group).
  - `7bcc3a692`: tap a link to follow it. The fork made links non-interactive
    on purpose (`ChapterHtmlSlimParser.cpp:2189`), and it changes the page
    format.
    **Ruled SKIP by the owner on 2026-11-27** ("list": keep the footnote
    list; see the standing rulings).
  - `1f9523eb4`: 12 Hebrew/Arabic/Korean families for the ruled
    `sd-fonts.yaml` list.
  - `7db14a015`: pioarduino 55.03.311. It edits the REJECTED
    `patch_pioarduino_cache.py` and adds a C3 ROM-libc linker patch.
  - `1f3d7458a` and `e5dcc64fd`: the grayscale-capabilities SDK series,
    deferred with the boards on 2026-09-14. They need SDK `4b8188e`,
    `3080ca2`, ... and an X3 device check.
  - `71342eacb`: CI for the held X4 Classic (`f021d1e5f`).

**Found while porting, fixed:** a skipped (display:none / `hidden`) element's
close ran the full close path. `blockStyleStack.pop_back()` removed the
enclosing element's style, so the paragraphs after a hidden block lost the
container's margins (x 29 -> 0 in the test), and a hidden nested list ended its
parent list. The guard exists upstream inside `da3d50c24`, which batch 2
skipped whole for its table columns; this live part went with it, so
`da3d50c24` is now PARTIAL (the guard). It is committed separately, before
`2b2ba72f0`, as section v76, with `SkippedBlock.*` tests that fail without it.

**Found while porting, NOT changed (a limitation):** an undirected paragraph is
set RTL when any of its first three words starts RTL (`ParsedText.cpp`,
`RTL_PARAGRAPH_PROBE_WORDS`, upstream `f5bc554ae`). So `<p>Alpha <span
dir="rtl">HEBREW</span> omega</p>` comes out RTL with its words reversed. The
heuristic exists so an unmarked Hebrew paragraph that opens with an English
term reads right. A refinement would ignore RTL words inside an explicitly
`dir`-marked inline element.

**Caches:** section 71 -> 77 (one bump per layout change: v72 direction, v73
footnote sup, v74 Hangul, v75 hidden, v76 skipped close, v77 list-style none);
book.bin 12 -> 13; CSS cache 11 -> 12.

Gates: `pio run -e default` (X4) SUCCESS, RAM 58,724 B, Flash 4,854,239 B (batch 3: 4,853,635 B, so +604 B). `pio run -e picco` SUCCESS, RAM 70,872 B, Flash 4,660,042 B (batch 3: 4,659,342 B, so +700 B). `pio run -e simulator` SUCCESS. `tools/latency/gate.sh` OK (14 turns, 2 Home entries, 2 Settings moves). Host tests: 923 of 923 pass (884 at batch 3; the new suites are ligature_guard, inflate_stream, fs_helpers and sd_card_font, plus the new cascade_lines cases). The unique-ownership port (`c33a8b0e8`) was built and tested on its own branch first: 909 of 909, X4, simulator and the latency gate. Device behavior (font-cache timing, the Xtensa panic capture, TLS max fragment length) is UNCONFIRMED on device.


### Batch 5 (2026-11-08): `123f3760e`..`fca8f55f5`, 50 commits

A read-only agent triaged the batch against `2c1f42845`; each TAKE/PARTIAL was
checked again before porting. This batch is mostly new features, so most of its
weight is in HELD, grouped below so the owner is asked once per feature.

- **TAKEN (6):**
  - `f64ba736a` `upload-artifact@v6`, plus the fork-only `cut-release.yml`.
  - `3555ff556` image heap fragmentation and the XTH plane size, all six
    sites together.
  - `3f874f847` the live frontlight state rides a silent restart. The Picco
    slide switch still decides first.
  - `f4b4ff06c` the space advance falls back to the glyph on a partial cache
    miss (section v78).
  - `8e10f51df` the RC workflow's penv pin, naming `gh_release_rc`: upstream's
    `${{ matrix.pio_env }}` would expand to nothing in this matrix-less job.
  - `04ca1d53c` per-glyph rasterizer, ported by hand in its own worktree. The fork's AA masks are passed in, each glyph cell is marked dirty once, and it falls back to the per-pixel path off-panel, at logical render scale > 1, for the notdef box and for sup/sub. Proven pixel-identical: 52 simulator screenshots byte-identical across light/dark and built-in/SD fonts, and 46,872 host differential cases (`docs/glyph-fastpath-pixel-identity-2026-11-08.md`). A full page draws 1.41-1.68x faster on the host; device speed UNCONFIRMED.
- **PARTIAL (3):**
  - `652ae0d83` only the OPF metadata-text fix: an author split at a character
    reference read "Bront, ë"; titles are whitespace-collapsed and clamped at
    512 bytes; the author is NFC (book.bin v14). The Library view itself is
    HELD.
  - `92ef5707a` the PNG overlay's four equal grey bins (`gray >> 6`); the
    grayscale-capability parts are HELD with that series.
  - `3f70f5dfc` the MEM log line also prints over the ROM printf transport
    (the Sticky).
- **ALREADY (8):**
  - `6230eba2d` (fork `93fa2ddeb`), `045881a58` (fork `3496bfbb6`) and
    `038d615f2` (fork `e66035d22`): empty picks.
  - `06b5d5b3a`: `SdCardFont.cpp:174-181`.
  - `e1c267b46`: fork `bec481625`, `8fbac2827`.
  - `e0fb688bf`: Manage Files already renames, with book-reference migration.
  - `dc9c3eabc`: the FUI port describes one page of rows per render.
  - `8c84ef326`: its regression never happened here (batch 4 composes the row
    title).
- **SKIP (18):**
  - Deleted subsystems: `ecec7e8d5` (OPDS), `2ffaae592` (bookmarks),
    `43a335820` and `12cc816fb` (the toolbar reader menu and its deadlock fix).
  - Other boards: `38857c008` `049c2b56c` `4598fa293` (SDK pointer bumps for
    the held boards), `32f2b2aa2` `6f94d1ad5` (the X4 Pro Home key),
    `19a63e0da` (Sticky IMU; the fork does not use the IMU).
  - Release, CI and languages: `a1ceb6333` (upstream's release matrix and
    version), `ce2b4fcd3` (German), `af820353a` (the fork ships two languages
    already).
  - Fixes to code the fork never took: `d707f14bd`, `004c48926`, `6f7b3e4fe`,
    `fca8f55f5`, `0914aa1ab`.
- **RULED SKIP (1):** `aaf683798` TrueType fonts on PSRAM boards, on the owner's 2026-11-08 ruling with `99c2f09d1` ("skip renderer and upload", recorded above by the other session).
- **HELD (14), one question per feature, asked by the other session (see the driver note):**
  1. **Library view.** `652ae0d83` (remainder), `bac8f73c2`, `6c83eddbf`,
     `10d0aa1ec`: replace Recent Books with an indexed Library screen. It needs
     SDK list APIs absent at `1dc07f6` (`syncListViewport`, `requestSelection`,
     `inputPageRows`). Visual-gated. **Ruled SKIP 2026-11-28** ("no to rest").
  2. **Cover Grid home theme** for PSRAM boards (the Picco): `362c88112`,
     `581f59f93`, `d8da03ef4`. A new theme. Visual-gated.
  3. **Word and character spacing settings:** `c81b58d33`. The fork scopes
     letter spacing separately (`SettingsList.h:426-431`), and this changes
     the page format.
  4. **Time zones with DST:** `581c63745`, replacing the fork's own
     fixed-offset list.
  5. **Per-direction tap/swipe page turns and Next/Next side buttons:**
     `b6cbb5e12`. Both settings are pinned by the Picco gesture rulings.
  6. **An About screen** in Settings: `79a28ab3d`.
  7. **UI text wrapping:** the `wrappedText` hunk of `652ae0d83`, which splits
     an over-long word across lines instead of ellipsis-and-stop.
     Visual-gated.
  8. **Wi-Fi teardown by restart:** `4b17a7bb9`. Leaving Settings › Wi-Fi
     Networks after a scan leaves the radio on today (the child hands Wi-Fi to
     its parent, and Settings only saves). Upstream reboots silently into
     Settings, a visible ~2-3 s "Loading". The owner decides: that, or turn the
     radio off without a restart.
  - Not new questions: `123f3760e` belongs to the USB Drive work (PR #35; it
    needs SDK `4837c11` and `77bef3e`); `b0b844fcc` rides on batch 4's held
    keyboard layouts (`d5d2d67a5`, ruled SKIP 2026-11-28 with them); `bde0809a4` has been held since 2026-11-07.

**Found while porting, fixed (main's CI, red since 2026-09-15):**
`build-default` and `release.yml` called `pio pkg install -e ${{ matrix.* }}`
in jobs with no matrix. cppcheck at the `low` threshold flagged three lines.
clang-format 21 rejected 17 files. Fixed in `02288b0a5` and `f4f8494de`, and
`.skills/SKILL.md` now says CI checks the whole tree with clang-format 21. Also
landed: `48ad17f2c`, the Picco's sleep path flushes SdFat's cache before the SD
powers down (`FsVolume::end()` drops dirty sectors), found by the USB Drive
work.

**Adversarial review before shipping** (`docs/adversarial-review-2026-11-08-batches-3-5.md`,
covering all of batches 3-5 and the other session's commits in the window). It
found six bugs, all fixed before this push: F1, a hidden `<rt>` swallowed the
text after it and corrupted the block-style stack (worsened by this campaign's
skipped-subtree guard); F2, ligatures lost after a heap-pressure cache release;
F3, the metadata clamp could end inside a character; P1, older, the HTTP server
served files below a dot folder, saved Wi-Fi passwords included; P2, older,
unescaped EPUB image names on the files page; P3, older, image OOM exits left
depth unbalanced and `currentPage` null. WebDAV still mirrors dot paths on
purpose, and whether secrets leave that mirror went to the owner.

**Caches:** section 77 -> 78; book.bin 13 -> 14; CSS stays 12.

Gates: `pio run -e default` (X4) SUCCESS, RAM 58,724 B, Flash 4,857,183 B. `pio run -e picco` SUCCESS, RAM 70,872 B, Flash 4,663,482 B. `pio run -e simulator` SUCCESS. `tools/latency/gate.sh` OK (14 turns, 2 Home entries, 2 Settings moves). Host tests 940 of 940. `pio check` at the low threshold: no defects. clang-format 21: clean.


### Batch 6 (2026-11-27): `0f01106ad`..`8e30a699a`, 50 commits

A read-only agent triaged the batch (without building) against `f42b03cae`; each
TAKE/PARTIAL was re-checked against the code and built before keeping it. Branch
`campaign-b6`, one commit per upstream commit, each with `(ported from upstream
<sha>)`. Seven earlier clean picks from the backlog probe are logged under
"Taken EARLY, 2026-11-27" above (not repeated here).

- **TAKEN (8):**
  - `f03d7f4db` ButtonNavigator without allocation churn (fork `125762246`): `Buttons` is an
    `initializer_list`; the fork's extra getters (`getPageNextButtons`, `getPagePreviousButtons`)
    and the two `static const std::vector<Button>` call sites (`FontSelectionActivity`,
    `EditorFontSelectionActivity`) converted too.
  - `1d61100f9` SD-font caches released on reader exit (fork `f8cf5939b`). Heap effect UNCONFIRMED.
  - `a70ade72e` an unreadable EPUB is not reopened on wake (fork `b81c31972`): `openEpubPath` and the
    Recent Books entry are written only after the first page is drawn. The fork's EPUB reader has
    its own `loop()`, so it calls `rememberBookOnceRendered()` itself. The fork's crash guard
    (`readerActivityLoadCount`) and `main.cpp` boot logic are untouched.
  - `794ac97f4` Korean justified by word spaces only (fork `930c2921b`), see Caches.
  - `637ad4a5e` RTL tap zones (fork `0b579d1b8`): only the tap zones swap, and only for he/iw/ar/fa
    books; LTR behavior is bit-for-bit the old split, so no Picco ruling is touched.
  - `457f64c69` Back leaves File Transfer during a slow upload (fork `5a7809d3e`).
  - `e2dfdeaf9` X3 USB detection through `BatteryMonitor::isCharging` (fork `0a83f5ec0`). Same
    positive-current signal in the SDK at the pin; the SOF heartbeat and `isUsbConnected()` are kept.
  - `fc4feed7e` Python Sonar lint fixes (fork `ad0c97bdb`).
- **PARTIAL (7):**
  - `6410894cd` Spanish `STR_CAT_CONTROLS` only (fork `81f2a24a2`).
  - `a09460975` `UiListActivity::navigateButtons` callbacks capture only `this` (fork `47f047541`);
    the Home and Library hunks dropped.
  - `10cb2c3b2` the remainder is the shared `backgroundBuildWanted()` predicate (fork `859588b27`).
    The `RenderLock::Mode::Try` half was taken early; the `main.cpp` early return and the locked
    `skipLoopDelay()` read stay NOT taken (the fork keeps `skipLoopDelay()` unlocked on purpose and
    keeps polling input during a render).
  - `56c677f68` the dimension probe retries with the framebuffer lent, the extraction fallback runs
    under a loan, `GfxRenderer::frameBufferLoanCount()`, and the background tick redraws when a loan
    happened (fork `e3d4b9343`). Dropped: `Overlay`/`pageBufferStale` hunks (toolbar and panel
    overlays are deleted) and the test stub.
  - `f1d0af1af` SD-font kerning and ligature edge cases (fork `ede1608c5`): bugs 1, 3, 4, 5 taken;
    run against the old code the bug 1, 4 and 5 tests fail and the bug 3 test hangs (an infinite
    loop with 255 kern classes). Bug 2 (class id past the matrix) was already handled, more
    strictly (the whole kern table is refused); its upstream test is adapted to that.
  - `ce9f5c28e`: nothing taken. Re-checked here: its routing is in `MappedInputManager.cpp`
    (`wasScreenTapped` excludes `HeaderBackTapTarget`, `wasBackGesture` folds it in) from
    `082eedf9b`; its keyboard hide-selection hunk is deliberately not taken (it would hide the
    Picco rocker's cursor).
  - `e9245489f` patch 0001 ALREADY (fork `121ce7a42`); the separate FAT cache is not ported.
- **ALREADY (12):** `720b995a5` (fork `082eedf9b`), `8bae59d78`, `5bfaf7bdb`, `ef08c3ad1`,
  `93e98bb78`, `1f08ce934`, `38280863a`, `813aaa128`, `149dd5329`, `1f77b83db`, `5ab0f290a`,
  `cdac66ffe`, as the triage found them. I did not re-verify these twelve ALREADY claims.
- **SKIP (8):** `0f01106ad` (Portuguese hyphenation, fork ships en/es), `022dfed60`, `6743b6835`,
  `28132052f`, `039f03ec3`, `707625a48`, `a68548d9c`, `9ea86717b` (its Bluetooth lines would break
  `BleHidHost.cpp`).
- **RULED SKIP (owner, 2026-11-27, all recorded in the standing rulings above):**
  - The SD plugin system: `2600a79ea`, `5b1f0605f`, `f331030f3`, `eced576be`.
  - Links in the reader: `b88b653a7`, `e6af0c951`, `664528b28`, `099e89bcb` (and batch 4's `7bcc3a692`).
  - TXT and Markdown through the EPUB pipeline: `9c103c87f` ("plaintext": the fork's text reader stays).
  - Paragraph Indentation setting: `458be7ed2` ("leave": indents stay with the book's CSS).
- **RULED TAKE (owner, 2026-11-27):** `f7eedbae1` drop the loading mark on wake. Asked "drop the loading mark on wake, or keep it?", the owner answered "drop". Ported after the batch push: `main.cpp` no longer draws or refreshes the mark on a splashless wake and `src/images/LoadingIcon.h` is deleted (a header, so no translation unit changes). The fork keeps its own shape: the saved sleep frame is still restored as the baseline on every board and the first page is still requested FAST; on the SSD1677 (X4, Picco) the driver's initial-full promotion now lands on the first page instead of the mark. Gates: `pio run -e default`, `-e picco`, `-e simulator` SUCCESS, `tools/latency/gate.sh` OK (14 turns, 2 Home entries, 2 Settings moves); host tests not re-run (no suite builds `main.cpp`). **UNCONFIRMED on device**: watch a wake into a book on the X4, X3 and Picco, especially over a cover-image sleep frame, for ghosting on the first page, and a wake that lands on Home.
- **NOT PORTED, needs a human look:** `e9245489f`'s separate FAT cache. It adds
  `-DUSE_SEPARATE_FAT_CACHE=1` and an SdFat pin, and changes the one-shared-cache premise of
  `scripts/patch_sdfat.py` (B-073, free clusters only after the directory entry reaches the card).
  Needs a re-derivation and a card-corruption soak first.
- **HELD, not yet asked (one question per feature, asked by the coordinator; nothing here is ruled):**
  1. (ruled SKIP 2026-11-27: TXT and Markdown, `9c103c87f`; see above.)
  2. (ruled SKIP 2026-11-28: the settings checkbox look, `d1509d073`; "no to rest".)
  3. (ruled SKIP 2026-11-27: Paragraph Indentation setting, `458be7ed2`; see above.)
  4. (ruled SKIP 2026-11-28: upstream's keyboard layout and look, `b145c1431`, `8e30a699a`, and batch 4's
     `d5d2d67a5`/`b0b844fcc`; "no to rest".)
  5. (ruled SKIP 2026-11-28: the Library view, `4a6283db9`, `28132052f`, and batch 5 question 1; "no to rest".)
  6. (ruled TAKE 2026-11-27 and ported: the loading mark on wake, `f7eedbae1`; see above.)
- **Caches:** section 79 -> 80 (`794ac97f4`); book.bin and CSS unchanged. `docs/file-formats.md`
  gains rows 79 (which was missing) and 80.
- **Translation units:** none added or removed in firmware; one new host suite
  (`test/korean_line_breaking`, written for this tree: upstream's depends on a stub renderer the fork
  does not have). `test/sd_card_font` gains `EpdFont.cpp` and `LigatureControl.cpp` in its CMake.
- **Triage claims corrected:** `fc4feed7e` also conflicted in `generate_strings_header`'s call (the
  unused `language_names` parameter), not only the `Import("env")` tail; `56c677f68`'s test stub
  does not apply (the fork has no `test/chapter_html_slim_parser`; its parser suites link the real
  `GfxRenderer.cpp`); `794ac97f4` missed that the fork's Knuth-Plass breaker reads
  `Hyphenator::breakOffsets` itself, so the Hangul split points had to reach both breakers.
- **Method:** `git show` per commit, the fork's functions read first, hand port or
  `cherry-pick -n` and resolve; host tests per area; the four gates once on the final tree.
  Limit: nothing here was run on a device. **Device behavior is UNCONFIRMED** for every taken item
  that touches hardware or feel (`e2dfdeaf9` USB detection on an X3, `457f64c69` Back during a
  real slow upload, `a70ade72e` wake after a bad book, `1d61100f9` heap on Home, `56c677f68`,
  `637ad4a5e` RTL taps, the Korean line breaks).

Gates (final tree): `pio run -e default` SUCCESS, RAM 59,596 B, Flash 4,882,281 B (clean picks:
59,628 / 4,881,821). `pio run -e picco` SUCCESS, RAM 72,016 B, Flash 4,689,354 B (72,104 /
4,688,686). `pio run -e simulator` SUCCESS and `tools/latency/gate.sh` OK (14 turns, 2 Home
entries, 2 Settings moves). Host tests (`cmake -S test -B build/test`, `ctest -j4`): 1006 of 1006
run pass (993 before; 13 new: 6 Korean, 7 SD-font kerning).

**Adversarial review before the push** (`docs/adversarial-review-2026-11-27-batch-6.md`): one finding fixed, F1: the port of `a70ade72e` cleared the remembered book while a book opened, and this fork boots an empty path into the first EPUB under `/books`, so a sleep during a long first index woke into an unrelated book. The clear is removed; a book that never renders is still never remembered. Two findings left as is and recorded there (a short Back tap can be lost during an upload; the framebuffer loan may add a refresh on image-heavy books, device-only). After the fix: `pio run -e default` SUCCESS (RAM 59,596 B, Flash 4,882,251 B), `pio run -e picco` SUCCESS, `pio run -e simulator` SUCCESS, `tools/latency/gate.sh` OK (14 turns, 2 Home entries, 2 Settings moves). The host suite was not re-run for the fix (it removes one state write in `ReaderActivity::onEnter`; no suite covers that path).

**Rebased before the push** onto `4b019d933` (four commits another session pushed to `main` the same evening; one shared file, `CrossPointWebServer.cpp`, no conflict). On the rebased tree: `pio run -e default` SUCCESS, `pio run -e picco` SUCCESS, `pio run -e simulator` SUCCESS, `tools/latency/gate.sh` OK (14 turns, 2 Home entries, 2 Settings moves), host tests 1006 of 1006 run pass.

### Batch 7 (2026-11-28): `50823ffa1`..`83f9cc058`, 50 commits

Upstream commits 51-100 after `fca8f55f5`. A read-only agent triaged the batch against `5546b040b`
(it built nothing); each TAKE was re-checked against the code, ported by hand and built.
Branch `campaign-b7` on `origin/main` `5546b040b`, one commit per upstream commit with `(ported from
upstream <sha>)`. One SDK move (below). The standing rulings of batch 6 (plugins, links, TXT/Markdown,
indentation) were applied without asking.

- **TAKEN (5, plus the ruled take and one review fix):**
  - `bb855ef93` SCOPE.md downstream-foundation section (fork `2435f435f`), under the fork banner.
  - `0a9077722` X3 battery capacity loaded into the BQ27220 (fork `517b85934`, plus `fix(sim)` below).
    SDK `e040e9a2` cherry-picked with `-x` on the fork's SDK branch `campaign-b7` (SDK sha
    `65c8bd848354761b108bd6cc0c21e6540289c9a3`, on `119f3ed`, NOT pushed); it conflicted only where the fork
    already carried neighboring code (`designCapacityMah` already present, `enterShipMode` and
    `configureCharger` kept beside `loadDesignCapacity`, the host test dir and `docs/testing.md`). Both
    SDK host suites pass (4,554 and 54,178 checks). The six "Taken EARLY" SDK commits are still ancestors.
    Device only, X3 only: UNCONFIRMED on device.
  - `aad48b40d` sub-chapter contents navigation (fork `79aa8dd14`): the chapter list opens on the TOC
    entry for the page being read. The fork opens the list from `openChapterSelection`, so the menu and
    Contents-overlay hunks are dropped. No cache bump.
  - `d5693c321` paragraph continuity across soft flushes (fork `8c9a1e1f0`), section 80 -> 81. The fork's
    `makePages` has a half-line gap cap, Line Grid and widow/orphan hold-back that upstream lacks: the
    block's start (stranded-term keep, collapse reset, page-top rule, gap cap, scene-break lift, grid snap)
    now runs once, guarded by `ParsedText::topSpacingSpent`, and its end (held-back tail, anchor and
    footnote fallbacks, bottom spacing) runs only for `includeLastLine`. Five new `SoftFlush` host cases:
    two fail on the old code (a hanging indent repeated, a margin inside the paragraph), three pin the cap,
    the grid and no one-line page. Positive `text-indent` is not honored while paragraphs carry a gap
    (`resolveFirstLineIndent`), so the indent case uses a negative one.
  - `9dfa92ba2` break after hyphens and dashes (fork `33baca3d8`), section 81 -> 82. The fork already had
    `endsWithBreakableHyphen` and the focus-reading split (batch 2); only the standard path is new. New
    suite `test/em_dash_line_breaking` (three of eight fail on the old code). Three suites assumed one
    token per source word and were adapted, not weakened: the Knuth-Plass model comparison folds attached
    fragments back, its gap inspector skips the attach, `table_keep_together` finds a hyphenated caption
    by its last token. Review F2 (below) found its side effect on read-aloud and it is fixed.
  - Read-aloud fix after review F2 (fork `f262d9b34`): see "Adversarial review" below.
- **RULED TAKE (owner, 2026-11-28):** `7394e40fa` redaction blocks (fork `1aa4210a7`). Asked "take it or
  skip it?", the owner answered "take". Missing U+2588 and U+25A0 are drawn as filled rectangles (em width,
  ascender) in the BW pass; measured by `getTextAdvanceX`, `getTextBounds`, ink bounds; drawn upright,
  sup/sub (half), both rotations, dark mode; never counted as a missing glyph. A hi-res companion is
  bypassed for a solid block (it has nothing denser to offer). Ten framebuffer cases in `test/solid_blocks`
  (seven fail on the old code) plus upstream's five `EpdFont` cases. The scale-2 hi-res path is not exercised
  (the host build is scale 1). Section 82 -> 83 (a face lacking the symbol now advances by the em width).
- **ALREADY (5):** `14423d4af` (fork `48b758905`), `c1a62f663` (fork `acba47e28`), `87f9c34c6` (taken EARLY),
  `5bd059838` (fork `870def5e1`), and `93a14afd9` (SDK `c2d711a0`): the triage said the pin lacks the
  `txn.end()` before `CMD_PARTIAL_OUT`; it has it, as `bus.endTxn()` in `writeGrayscalePlaneStrip`
  (the cherry-pick conflicted on exactly that line). The first four were not re-verified here.
- **SKIP (31):** `bbb45c39a` (scope the Git version define to sources that use it; DROPPED after review F1: `scripts/stamp_app_desc.py` reads the version from `env.get("CPPDEFINES")`, and the port moves the define onto per-source cloned envs, so for `default` and `gh_release_rc` the app-descriptor stamp finds no version and leaves the stale prebuilt one, the B-033 bug; the gain was build time only. A future take must hand the version string to the stamp script some other way, e.g. a second env variable it reads, and verify the stamp line on a `gh_release_rc` build). Also: plugins (RULED SKIP 2026-11-27): `79915f070` `09fedb97e` `83f9cc058`. Links (RULED SKIP
  2026-11-27): `0855a14f3`. TrueType and Libron (RULED SKIP 2026-11-08): `99c2f09d1` `965722cf8`. KOSync and
  OPDS (deleted): `f47a218b6` `43694c901` `3a03be890` `aa76a31b7` `26ccbe281` `65e3f9d07`. Dictionary
  (deleted): `c201af437` `f889b828a` `b90389eaf`. Quick panel (ruled NO): `14b4c939d`. Other boards:
  `2f6a52c5d` `e54c00873` `c17b80ab7` `98b8ac043` `01f09e0ea` `ad08729e0`. Language: `40b313a3c`. Agents docs
  (the fork carries `.claude/skills`): `6d2cd3a1c` `3607ea7bb` `d1f5d1eca`. Code the fork lacks: `50823ffa1`
  `1a5c8cd11` `8fc2b6618` `c71c1562a`.
- **NOT PORTED, needs a heap measurement and the `unloadAll` fix first:** `fdf5f76c0` + `28971493d` (non-CJK GUI
  fallback font; ported and then DROPPED after review F4). `setupUiFallbacks` would load the 8, 10 and 12 pt UI
  sizes of any SD family that has Greek, Cyrillic or U+0259, an unmeasured RAM and SD cost on a 380 KB device; and
  `SdCardFontManager::unloadAll` -> `clearFallbackFonts()` wipes the Noto coverage entries this change makes live,
  so the fallback would vanish after any font switch until reboot. A future take needs the heap numbers and that
  fix. (Facts from the port, for whoever redoes it: upstream's diff drops the Thai and Devanagari probes its own
  PR text lists; `utf8IsCjkCodepoint` must stay; the docs hunk's TTF section does not apply.)
- **NOT PORTED, needs a human look and a device heap soak:** `9610da702` (SD-font caches stop splitting the heap
  while reading). It streams the kern class tables from SD, which collides with the fork's load-time class-id
  refusal (`SdCardFont.cpp`, "VALIDATE EVERY CLASS ID") and the F2 ligature-reload branch, and it supersedes
  the batch-6 `f1d0af1af` port (`ede1608c5`) and its tests. Needs those re-derived and a heap soak on hardware
  (UNCONFIRMED).
- **RULED 2026-11-28** (the four HELD questions of this batch, with the checkbox, keyboard and Library groups of
  batches 4 to 6, asked as one list; the owner's answer: "yes to image viewer and sleep cover set, no to rest"):
  - **RULED TAKE:** the image viewer for JPEG and the sleep-cover confirmation, `15503ac34` and `6d649b66f`.
    Ported on branch `campaign-b7b` (see "Follow-up port" below).
  - **RULED SKIP:** clip and highlight text (`d7fcc7cec`), the device web UI restyle (`5789260cd`), swipe to
    delete (`ba39565ce`); later upstream commits that only serve them are skipped on this ruling.
- **Caches:** section 80 -> 81 -> 82 -> 83; book.bin and CSS unchanged. `docs/file-formats.md` rows 81-83. Row 83
  also records the new byte after each serialized `TextBlock` (`lineEndJoin`, from the read-aloud fix); v82 and v83
  were never released, so they share it. The two drops do not touch layout.
- **Translation units / tests:** no firmware unit added or removed; new host suites `test/em_dash_line_breaking`,
  `test/solid_blocks`, `SoftFlush` cases in `test/cascade_lines`, and eleven new read-aloud and join cases.
- **Adversarial review** (`docs/adversarial-review-2026-11-28-batch-7.md`): five findings. F1 dropped (above),
  F2 fixed (`f262d9b34`; a hyphen the hyphenator inserted is still dropped when a wrapped word is rejoined, a hyphen
  or dash that belongs to the source word is kept and joined with no space; the layout records which on each line,
  `TextBlock::lineEndJoin`), F4 dropped (above). **Recorded, not fixed:** F3 (the X3 gauge load can be cut off by a
  power-off in its first ~8 s after the gauge lost power; recovered at the next boot; latent) and F5
  (`EpubReaderActivity::currentTocIndex` with no live section reads a possibly stale section file, so the chapter
  list can open one row off; cosmetic). `Section::getTextFromSectionFile` joins every token with a space but has no
  caller (declaration and definition only), so it is left alone.
- **Simulator:** the simulator's `BatteryMonitor` stub has no `BatteryMonitor::loadDesignCapacity()` (static,
  no arguments, returns bool), so the `main.cpp` hook is wrapped in `#ifndef SIMULATOR`; whoever extends the
  stub can drop the guard.
- **Triage claims corrected:** `93a14afd9` is already in the pin (above); `bbb45c39a` missed that
  `ColophonData.h` uses the macro; `fdf5f76c0`'s diff drops two probes; `aad48b40d` and `d5693c321` needed
  the fork's own call sites; `0a9077722`'s SDK half was not a clean pick; the triage's em-dash test needed a
  stub renderer the fork does not have, so the new suites measure real widths.
- **Device behavior is UNCONFIRMED** for every taken item that touches hardware or feel: the X3 gauge,
  the fallback-font redirect with an SD family, chapter-list selection, soft-flushed paragraphs, hyphen
  breaks, and the redaction blocks on a real panel.

- **Follow-up port, 2026-11-28 (branch `campaign-b7b`, on `origin/main` `a13af2c6b`, SDK unchanged at `65c8bd8`):**
  - `15503ac34` JPEG file viewer (fork `352e197c5`), RULED TAKE. `.jpg` and `.jpeg` open from Browse Files
    (`FsHelpers::hasImageExtension`); images are never put in the recent list or the boot-resume state, so a bad
    image cannot loop a boot. Sibling stepping, Back and the error screen are the viewer's own. Reused the fork's JPEG
    converter and every guard it already has (dimension and 8 MP caps, decode yield, nothrow handles, the
    progressive-JPEG patch). Converter additions: source crop (the PNG converter already had it; with crop 0 the
    arithmetic is identical for every existing JPEG caller, and the only JPEG caller that sets a crop is the Crop
    branch of `saveJpegSleepCover`), a cache-written overload, a checked cache close. ONE decode per view (review F1:
    the first version re-decoded for every grayscale band and plane, about 13 times): the first draw decodes once
    into the converter's streaming 2-bit pixel cache at `/sleep.bmp.pxc.tmp` while drawing the 1-bit frame; every
    grayscale pass of the shared `TextAa` overlay, a redraw after the popup closes, and Set Cover then draw or copy
    from that file (the EPUB image path's own reader, exposed as `ImageBlock::renderPixelCache`, its heap-gated RAM
    slot released after the view). The cache is removed when the viewer leaves the file; a card that will not take it
    leaves the 1-bit frame. The PNG path is unchanged. Set Cover from a JPEG writes `/sleep.bmp` as a 2-bit BMP row by
    row from the cache via a temp file; the old cover is moved to `.bak`, the temp renamed in, the `.bak` dropped
    (review F2), a failed rename puts it back, and the next save restores or drops a leftover `.bak` or `.tmp`.
    Recorded, as upstream (review F3): setting a JPEG as the cover while the sleep screen is Transparent switches it to
    Custom, because a JPEG cannot be the transparent overlay. The sibling filename buffer moved off the stack.
  - `6d649b66f` sleep-cover confirmation (fork `f51cd55fc`), RULED TAKE. The fork's one modal, `OptionPopup`, over
    the picture; title "Set Cover?", the file name as info line, Cancel and Set Cover, default Cancel. Existing strings
    only, so no new string in english.yaml or spanish.yaml. The viewer's Confirm stays a release, the popup's own
    Confirm and Back fire on press, Back with the popup up closes it and does not leave; `docs/ui-conventions.md`
    lists it under Confirmations.
  - Tests: two `HasImageExtension` cases in `test/fs_helpers`; the viewer and the converter are not host-buildable.
    No translation unit added or removed. Gates on the follow-up: `pio run -e default` SUCCESS, RAM 59,612 B, Flash
    4,890,895 B (4,886,063 before); `-e picco` SUCCESS, RAM 72,032 B, Flash 4,697,258 B; `-e simulator` SUCCESS and
    `tools/latency/gate.sh` OK (14 turns, 2 Home entries, 2 Settings moves); host tests 1040 of 1040.
    **UNCONFIRMED on device**: JPEG look and decode time, the sleep cover from a
    real photo, and the popup's Back, Cancel and redraw.

Gates (final tree, after the review fixes): `pio run -e default` SUCCESS, RAM 59,612 B, Flash 4,886,063 B
(baseline 4,882,251); its `stamp_app_desc` line stamps the dev version. `pio run -e picco` SUCCESS, RAM 72,032 B,
Flash 4,692,866 B. `pio run -e simulator` SUCCESS and `tools/latency/gate.sh` OK (14 turns, 2 Home entries, 2
Settings moves); the first simulator build had failed on the missing stub symbol and was fixed by the guard above.
Host tests (`cmake -S test -B build/test`, `ctest -j4`): 1038 of 1038 run pass (1006 before the batch).
Compile-only release check: `CROSSPOINT_ALLOW_MISSING_EDITOR_FACES=1 pio run -e gh_release` SUCCESS, RAM 59,596 B,
Flash 4,842,867 B; the override is only because this worktree lacks the licensed editor fonts, and that binary is
NOT for shipping.


### Batch 8 (2026-12-03): `f2120a3f8`..`ddadc36f0`, 50 commits

Upstream commits 1-50 after `83f9cc058`. Standing owner ruling "All of them". Branch `campaign-b8` on
`origin/main` `a4300771c` (via `picco-layout`), one commit per upstream commit with `(ported from upstream
<sha>)`, every one ported by hand and checked with `git cherry` plus an empty `cherry-pick --no-commit`
probe. No `freeink-sdk` pointer move; no simulator change. Not pushed.

- **TAKEN (11):**
  - `7365c1acd` cumulative spine sizes stay in book.bin (fork `bc9ce9a78`): a 32-entry window with a mutex
    replaces the whole-book vector. New host suite `test/book_metadata_cache` (its heap test fails on the old
    code, 20,000 B against 1,144 B). `getSpineIndexForSize`, jump-to-percent and ProgressMapper not taken (no
    callers in the fork). book.bin layout unchanged.
  - `75c1c8343` CSS styles apply under low memory (fork `3b2b03a3a`), section 83 -> 84.
  - `089e7ae5f` flush a pending word before a block opens (fork `4dc272bf3`), section 84 -> 85; two
    `TextBeforeABlock` cases (fail on the old code: "alphaonebetatwo").
  - `696fcc5c0` no stale Home cover pixels (fork `8b038bd72`).
  - `cac12269c` ActivityManager ctor and dtor out of line (fork `bcfd8e4d1`); `HomeActivity::onSelectBook`
    renamed `onRecentBookSelected`; the `activity_input` harness defines the two as well.
  - `1bd323ddb` `font-weight: inherit` / `font-style: inherit` (fork `cc52a82d0`): Inherit is wire value 2,
    resolved in `startElement` after the cascade. CSS cache 12 -> 13, section 85 -> 86. `CssInherit` case
    (fails on the old code: "alphaone lost the parent's emphasis") and a cache round trip.
  - `130560437` settings list not resident (fork `41e40cf7f`): the builder is a template over its sink;
    `getBaseSettingsList()` builds a vector, `forEachBaseSetting()` visits one entry at a time for
    `toJson`/`fromJson`. The FIXED_ENTRY_COUNT log check now runs on every build of the list. The device
    build caught a sink that refused lvalues; fixed in the same commit (review B1).
  - `19985520b` SD font registry drops its 128-family reserve (fork `4723236d8`): new `shrinkToFit()` in
    `lib/Memory/Memory.h`. The book.bin `shrink_to_fit` removal went with `ddadc36f0`.
  - `2a8c1ec55` cache-clear warning inside the dialog (fork `6e8ce5380`) through `OptionPopup::setInfoLines`;
    the fork's leave-on-any-close is kept. `git cherry` calls it present by patch id: it was picked and
    reverted in an earlier sync, so it is not ALREADY.
  - `30ca03df6` `XML_CONTEXT_BYTES=0` (fork `9bea485d3`) in both ini blocks, the seven host suites that build
    expat and the guide. The simulator's iOS source list still says 1024 until its next regeneration.
  - `ddadc36f0` spine href index freed after the TOC pass (fork `d6342966c`), with the linear-scan fallback
    on OOM; the fork's verifying lookup unchanged.
- **PARTIAL (2):** `e852510ff` (fork `9e799baef`): only the save path that stops copying the list; the
  Text-panel font-size crash it fixes is in a panel the fork does not have. `e78f09fd1` (fork `8536f593c`):
  `STR_DELETE_ITEM_CONFIRM` and `STR_SET_SLEEP_COVER_CONFIRM` in english and spanish only, at File Browser,
  File Manager and the image viewer.
- **ALREADY (5):** `92216b41b`, `2c09b8ce8`, `e59f87b64`, `a585ccbb9` (empty picks); `6251054be` (taken
  EARLY as `26c927c9d`).
- **SKIP (26):** OPDS (deleted): `f2120a3f8` `a722472cf`. Plugins (RULED SKIP): `e529cadb5` `ce7045c72`.
  Settings grouping (ruled "no to rest"): `87fc4ab73`. Web UI restyle (RULED SKIP; the fork has no
  `assets/web.css`): `58d9c7766`, whose upload-toast timer fix is a candidate. Protected books (none):
  `327e7219d` `f0dfe5fcc` (also clippings and an SDK move). README / 2.0.0: `a6db8f15e` `35072257e`
  `91ed3ef8a`. Dictionary (deleted): `9f4e387d6` `6376516c0` `69c8d867c`. Library index (ruled skip):
  `148e6e2b2`. Code the fork lacks: `2cf3857d2` (checkbox icon), `ad971c8ac` (tilt/IMU), `ad24aea85`
  (clippings), `0080d8fe5` (font downloader), `471243b2d` + `5407ffcd2` (long-press menu, tilt settings; the
  second moves the SDK). `d52fc820e`: the fork still calls `wasTapInRect` (`HomeActivity.cpp:361`).
  `0fcdb3ec5`: the fork never lists hidden files and `isProtectedPath` guards them on purpose. `cf50ce731`:
  the fork's System font matrix binds the small UI font. Upstream Picco (`261726f61`, `49b84fdc1`): conflicts
  with the fork's own port and moves the SDK pointer.
- **Picco candidates** (what upstream's Picco support has that the fork's port lacks; most of `261726f61` is
  already in the fork: frontlight rows, slide switch, charge strip, `configureCharger`,
  `isExternalPowerPresent`, wake on held button, `partitions_picco.csv`, app-only upload): a Picco artifact in
  `release.yml`'s matrix; short-power-click reader shortcuts (bookmark, sync, reader menu, all deleted in the
  fork); the slide switch's "touch controls" option (not offered by ruling); `FrontlightPanelActivity` (no panel
  by ruling); the `STR_FOOTNOTES` casing.
- **HELD (6), not ported, for the owner:**
  - `fecee610c` Bluetooth page turner (64 files, +6,354, a new BLE library, a patch script and an SDK pointer
    move). It gives page turns from a BLE remote on the X3/X4. It costs an SDK move, a second owner of the BLE
    radio beside the fork's own `src/notes/BleHidHost.cpp` (upstream's design is "one module owns the radio"),
    and hunks in the reader menu and clippings the fork deleted. Recommendation: skip unless page-turn remotes
    are wanted; if they are, port it as its own project on top of BleHidHost.
    **Ruled SKIP by the owner 2026-12-03** (standing rulings above), with `d5b6c74db`.
  - `d5b6c74db` its follow-up (radio off when no remote is chosen). Goes with `fecee610c`; same
    recommendation.
  - `fc2de152c` NotoSerif moved to an optional SD font (64 files, -61k lines of headers). It frees a large
    block of flash. It costs the fork's NotoSerif uses (the `getReaderFontId` fallback, the calendar sleep
    screen, the System font choice), which would need the SD font present or a replacement. Recommendation:
    skip while flash is not short (default build 81%, Picco 34%).
    **Ruled SKIP by the owner 2026-12-03** (standing rulings above): NotoSerif stays built in.
  - `b64d797c0` static GIF images in EPUBs (33 files, +1,884, an AnimatedGIF dependency, a patch script, a
    section bump). It shows GIF illustrations that are blank today. It costs a new library and decoder RAM on a
    380 KB device, plus a heap measurement before it ships. Recommendation: take, if the owner reads books with
    GIF images, after a heap soak.
    **Ruled SKIP by the owner 2026-12-03** (standing rulings above).
  - `51089beb2` sleep overlay decoupled from sleep mode (10 files, a new setting and string). It lets the
    overlay be chosen apart from the sleep screen. It costs a new setting against the fork's flat Settings and
    collides with the fork's Transparent sleep screen (value 14) and the JPEG Set Cover switch to Custom.
    Recommendation: skip.
  - `0305aaa67` "Improve epub rendering" (45 files, +4,885): per-word font sizes for headings and size runs,
    drop caps, CSS borders and backgrounds, small caps, table column sizing, keep-with-next and widow changes.
    It makes many books look closer to their CSS. It collides with the fork's Knuth-Plass, Line Grid, own tables
    and widow/orphan logic, and it is a visible look change. Recommendation: do not take whole; ask which parts
    (drop caps, small caps, heading sizes) are wanted and port those one at a time.
- **Caches:** section 83 -> 86 (rows 84-86 in `docs/file-formats.md`), CSS 12 -> 13, book.bin unchanged at 14.
- **Translation units / tests:** no firmware unit added or removed (no iOS source-list regeneration needed);
  new host suite `test/book_metadata_cache`; new cases in `test/definition_list` and `test/css_parser`;
  `test/reader_font_sizes` gains the `lib/Memory` include path.
- **Adversarial review** (`docs/adversarial-review-2026-12-03-batch-8.md`): two findings, both refuted; all
  twelve areas clean. The one real defect (B1, the sink) was caught by the device build first. No host test
  compiles `CrossPointSettings.cpp`.
- **Device behavior is UNCONFIRMED** for everything: heap savings (none measured here), the cover restore,
  the Clear Cache popup and the two confirmation titles on a panel, `inherit` in real books.

Gates (final tree): `pio run -e default` SUCCESS, RAM 59,732 B (18.2%), Flash 5,311,033 B (81.0%);
`BleHidHost.cpp.o` built. `pio run -e picco` SUCCESS, RAM 72,144 B (22.0%), Flash 5,117,106 B (33.8%).
`pio run -e simulator` SUCCESS. `tools/latency/gate.sh` OK (14 turns, 2 Home entries, 2 Settings moves), on
the `.pio/build-sim` build it needs. Host tests (`cmake -S test -B build/test`, `ctest -j8`): 1049 of 1049 run
pass. No baseline build of `a4300771c` was made, so the RAM and Flash deltas of the batch are not known.

### Batch 9 (2026-12-03): `b912e0009`..`10709120e`, 50 commits

Upstream commits 51-100 after `83f9cc058`. Standing owner ruling "All of them". Branch `campaign-b9` on
`origin/main` `715ef442d` (via `picco-layout`), one commit per upstream commit with `(ported from upstream
<sha>)`, every one ported by hand and checked with `git cherry` plus an empty `cherry-pick --no-commit`
probe. No `freeink-sdk` pointer move; no simulator change. Not pushed. Owner ruling applied in this batch's
triage: static GIF (`b64d797c0`), the Bluetooth page turner (`fecee610c`, `d5b6c74db`) and NotoSerif to SD
(`fc2de152c`) are SKIP with their follow-ups; in this range only `0727f9f03` serves one (the page turner).

- **TAKEN (9):**
  - `b912e0009` SD font stores only present styles (fork `232fca7d6`): `styles_` is a compact array behind a
    slot map (`hasStyle()`/`styleData()`); the fork-only sites (measure-kern rows, drawn boxes, kern/ligature
    frees) converted too, and a duplicate style id is refused.
  - `f8936ba67` chapter pagination finishes in idle time (fork `5518e21fe`): the tick no longer stops at a
    window ahead, waits while any button is held, and marks a spine whose build failed so it is not retried.
    The page LUT is a `std::deque` (B-070). Upstream's anchor deque not taken: the fork's `pushAnchor` already
    grows in heap-checked steps.
  - `3e2af4878` CJK break offsets counted then recorded (fork `fe686b4ff`), B-032 heap check kept; upstream's
    four pins in `test/korean_line_breaking`.
  - `c6a2e3113` test for an italic-only SD font (fork `c964c0d8e`, `AdvancesBuildForAStyleStoredInAnotherSlot`; the build fix itself was folded into
    `232fca7d6`).
  - `8b2ba5e9f` justified-text spacing (fork `d1cece445`): `TokenBoundary::isJustifiableGap`, applied in
    `extractLine`, the reordered path and Knuth-Plass `gapStretches`; a carried leading no-break space is
    dropped. Section 86 -> 87 (upstream spent v65-v67). New case `ACarriedNoBreakSpaceDoesNotIndentTheWrappedLine`
    (fails on the old code).
  - `4663d1774` interval tables shared across loaded fonts (fork `4f2289182`): a 16-entry registry with
    reference counts, matched by content; no lock, since every SD font load and unload runs on the main loop.
    Upstream's RenderLock in `applyReaderTextSettings` not needed (no such function, no CSS size variants).
    New case `FontsWithTheSameCoverageShareOneIntervalTable` (fails on the old code).
  - `9c3fbdd15` a narrow ruby spaced across its base (fork `7e1b2b3cb`): W3 space-around, end gaps capped at
    half a base character. Upstream's new `CjkBreaks.cpp` not added: a header exposes the one function from
    `ParsedText.cpp`, so no translation unit changes. Draw-time only, no bump, no host test.
  - `daf0c1774` `POST /upload?overwrite=1` (fork `edac8b93d`): the body goes to `<name>.part` and replaces the
    file only when complete; a folder of that name is refused; a failed `close()` is now a write error. The
    fork's HalStorage has no `replaceFile`, so the swap is remove + rename (500 on failure, the new copy kept
    as `.part` if the original is already gone). `docs/webserver-endpoints.md` updated.
  - `31dc683f9` focus reading in RTL words (fork `1e33360c3`): the bold prefix is drawn on the right, the
    stored offset is the prefix's x for RTL words, the weight-change kern is the visual pair. Field name
    `focusSuffixX` kept. Section 87 -> 88. Upstream's `FocusReadingTest` not ported (the fork's stub renderer
    records no draws).
- **PARTIAL (2):** `83df537d1` (fork `cb29a861b`): only an early exit when no requested style can still grow
  (a full table whose style has no measure-kern rows); upstream's restructured scan conflicts with the fork's
  measure-kern pass and B-040 buffer. New case `AFullAdvanceTableSkipsTheScanWithoutAllocating`.
  `c1d99e569` (fork `0f9e8633f`): a glyph entry whose data length is not exactly its bitmap size draws as
  missing and measures 0; the in-file bound (needs `fileSize()` on the test stubs) and the "Damaged font file"
  popup (built on the timed bookmark message the fork deleted) not taken. New case
  `ACorruptGlyphEntryDrawsAsMissing`.
- **ALREADY (5):** `5d18bee7f` (fork `8bd679a5c`), `a5340ea61` (fork `b0d347290`), both `-` in `git cherry`;
  `98da17829` (folded into `232fca7d6`: the fork has no `buildAdvanceTablePacked` and no `.present`);
  `a790b1449` (the fork's layout path snaps each glyph advance since 2026-08-22,
  `GfxRenderer::getTextAdvanceX`); `e7b47ee59` (the fork's CI already runs on push to `main`).
- **SKIP (30):** Plugins (RULED SKIP): `0f4f82ecd` `39e56ca10` `b4d9458f9` `9ba67ea51` `c9cb1f8d1` `c3b16da52`
  `e0bcd26b4` `9ac185c8c` `facaa87e3` (the WiFi load sits in `deliverSleepPluginEvents`). Dictionary
  (deleted): `8cf400c6b` `72ca92fe7` `18d611f2d`. OPDS (deleted): `f73d788ae`. KOReader (deleted):
  `b05cb3e8b`. Bookmarks (deleted): `f7716534b`. Reader menu (deleted): `40a633e78`. RoundedRaff (deleted):
  `3f8345c5a`. Web UI restyle (RULED SKIP): `55a77c2e0`. Library index (ruled skip): `116195b4c` (the web
  server and WebDAV already hide the two system folders). Quick panel (no panel by ruling): `b2b1e15a8`,
  `0727f9f03` (also serves the Bluetooth page turner, ruled SKIP 2026-12-03). Tabbed Text Settings (deleted):
  `3f387a987`. Other boards held: `809c1dabe` (LilyGO T5S3), `10709120e` (eego A4). Upstream Picco:
  `fb2a8a8f1` (also moves the SDK), `8f4d035cb`. Code the fork lacks: `88ea9bcf5` (the fork has one line
  spacing ramp for every family), `2648933a4` (no CSS size variants), `cb2a4c780` (no drop caps or bounded
  layout). Not applicable: `6c17b0eef` patches SdFat's separate-FAT-cache branch; the fork builds with the
  shared cache (`scripts/patch_sdfat.py`, which reorders the same writes for that cache).
- **Picco candidates** (upstream Picco work the fork's port lacks): support for the newer Picco and Sticky
  panels (`fb2a8a8f1`, needs its SDK commit); keeping the B/W sleep frame after a gray overlay so the USB
  charge strip redraws cleanly; a header rect helper and the battery icon centered on the digits' ink; the
  slide switch as a hardware setting rather than a software switch (`8f4d035cb`).
- **HELD (4), not ported, for the owner:**
  - `70b3b1a3e` font download heap: the SD font registry stops storing a path string per file and rebuilds
    paths on demand. It saved about 25 KB on a card with 68 families. The fork installs six, so the saving is a
    few hundred bytes, against a change to every registry consumer (manager, web font list, FontUpdater, four
    test suites). Recommendation: skip unless a heap measurement says the registry matters.
  - `5d1142c18` a "Black & White" choice for EPUB images: images dither to a 2x2 pattern and the page turns
    like a text page, without the gray refresh. It costs a new option on the Images setting (an appended enum
    value, strings in english and spanish) and a dither branch in the image writer. Recommendation: take if
    image pages feel slow to turn; otherwise skip.
  - `072b6fc74` line spacing as a percentage of font size. It makes spacing scale with the point size rather
    than the font's own line height. It conflicts with the fork's uniform-slot leading and its one 0.95-1.45
    ramp, and it changes how every book looks. Recommendation: skip.
  - `60d3c8bbd` custom sleep images scaled to the screen: a non-screen-sized BMP is scaled and dithered once
    into a cached screen-sized BMP. It costs a new converter library (a new translation unit, so an iOS
    source-list regeneration), a cache file per image on the card, and an SDK pointer move for its touch-board
    half (upstream `freeink-sdk` `a5d5332e8`, not in the fork's SDK). Recommendation: take the scaling half
    only if the owner uses sleep images that are not screen-sized.
- **Caches:** section 86 -> 88 (rows 87-88 in `docs/file-formats.md`); CSS 13 and book.bin 14 unchanged.
- **Translation units / tests:** no firmware unit added or removed (one new header, `CjkBreaks.h`); no iOS
  source-list regeneration needed. New cases in `test/sd_card_font` (four) and `test/korean_line_breaking`
  (five); `test/token_boundary` follows the new signature.
- **Adversarial review** (`docs/adversarial-review-2026-12-03-batch-9.md`): one finding (the failed-spine
  flag is never reset), refuted: the reset would re-arm the failing build, and upstream behaves the same.
  Areas 1, 6-11 clean; areas 3-5 not explicitly reported on (host tests cover 3 and 4). No code change.
- **Device behavior is UNCONFIRMED** for everything: background pagination timing and button feel, heap
  savings (none measured), ruby and RTL focus rendering on a panel, the overwrite upload against a real card.

Gates (final tree, this worktree): `pio run -e default` SUCCESS, RAM 59,924 B (18.3%), Flash 5,313,609 B
(81.1%); `BleHidHost.cpp.o` built with its nimble include trail. `pio run -e picco` SUCCESS, RAM 72,336 B
(22.1%), Flash 5,119,506 B (33.8%). `pio run -e simulator` SUCCESS. `tools/latency/gate.sh` OK (14 turns, 2
Home entries, 2 Settings moves), on a fresh `.pio/build-sim` build. Host tests: 1058 of 1058 pass. Against
batch 8's recorded figures: +192 B RAM on both, Flash +2,576 B (default) and +2,400 B (Picco); batch 8's
build was not re-made here, so that delta assumes it came from this same worktree.

### Batch 10 (2026-12-03): `6b863e485`..`1d3536f06`, 50 commits, plus three ruled ports

Upstream commits 101-150 after `83f9cc058`. Standing owner ruling "All of them". Branch `campaign-b10` on
`origin/main` `e8b22ced1` (via `picco-layout`), one commit per upstream commit with `(ported from upstream
<sha>)`, every one ported by hand in upstream order and checked with `git cherry` plus an empty
`cherry-pick --no-commit` probe. No `freeink-sdk` pointer move. Simulator stubs on
`crosspoint-simulator` branch `campaign-b10` (`cdbc617b` sockets and WebSocket slots, `c13fd389` WebServer
middleware). Not pushed.

- **Ruled ports (owner 2026-12-03), first on the branch:**
  - `51089beb2` sleep overlay decoupled from the mode (fork `1ef451c3b`, "take it without showing me").
    Upstream adds a sleep-screen value, Cover + Transparent (the book cover, with the transparent overlay
    image drawn over it), not a separate overlay toggle as the batch 8/9 notes said. Appended as 15 after
    Transparent (14): no saved value moves or resets. The overlay's gray pass now draws over the cover's
    gray, and an opaque overlay pixel erases the gray beneath it (`DirectPixelWriter` `opaque`,
    `drawBitmap` `eraseUnderInGray`); no cover falls back to the plain overlay. Set sleep cover from the
    image viewer treats it like Transparent. New case `ImagePolarity.AnOpaqueOverlayPixelClearsTheGrayBitUnderIt`
    (fails on the old code).
  - `5d1142c18` Black & White images (fork `284ecfc41`). The Images row returns (System), offering Display
    and Black & White; Placeholder and Suppress stay retired and fold to Display. Images dither 2x2 in the BW
    pass and skip the gray planes, so the page turns like a text page; text keeps its anti-aliasing (a B/W
    image page can defer its text gray; the deferred pass sets the same flag). The render spec maps B/W to
    Display, so no cache bump. `FIXED_ENTRY_COUNT` 19 -> 20. New case
    `ImagePolarity.BlackAndWhiteImagesDitherInBwAndSkipTheGrayPlanes`.
  - `60d3c8bbd` scaled custom sleep images, scaling half (fork `48b4e832d`). A non-screen-sized sleep BMP is
    scaled (fit or crop, per Cover Mode) and dithered once into `/.crosspoint/sleep_<hash>.bmp`. **New
    translation unit** `lib/BmpToBmpConverter/BmpToBmpConverter.cpp`: the simulator's iOS source list must be
    regenerated (`pio run -e simulator -t compiledb` + `gen_cmake_sources.py`; not done here). Upstream's
    `test/bmp_to_bmp` ported (4 cases). Touch long-press half not taken (needs SDK `a5d5332e8`).
- **TAKEN (4):** `4042e4548` captive portal on phones (fork `c399a871e`: middleware 302 for foreign Hosts in
  hotspot mode, replacing the handleNotFound redirect WebDAV's GET pre-empted; `test/url_utils`);
  `ad53eb645` ruby closer to browsers (fork `d93e1a7f8`, section 88 -> 89); `91e9efc37` web Fonts and
  Settings pages with many SD families (fork `f59bba7c4`, no `vectorFonts` key); `1d3536f06` Home cover
  stays positive after a dark-mode switch (fork `31e5cf1bc`; reachable via the Picco slide switch).
- **PARTIAL (3):** `057e16a45` (fork `b717a6f53`): build-time rjsmin/rcssmin with the hazard check, vendored
  in `scripts/vendor` (checksums verified); two hazards fixed in the fork's pages; compressed FilesPage
  42,151 -> 36,968 B, Settings 5,274 -> 4,950, Fonts 2,842 -> 2,627, Home 1,388 -> 1,333. Optimizer split and
  plugin host not taken. Follow-up `test(web)` commit: `BuildHtmlTest` fixed for the new minifier.
  `42d58daaa` (fork `acb757467`): five Spanish strings; the fork's STR_CHARGED and STR_COVER_TRANSPARENT kept.
  `2ec01c966` (fork `8f48b9aa2`): two WebSocket slots (`platformio.ini`), a two-minute idle close, UDP
  discovery on a plain socket; plugin-job pool not taken.
- **ALREADY (4):** `d663dcc6f` (fork `9b4eb9dff`), `ec17c4edd`, `ee9449e1d` (empty probes); `31e4bc57b` (the
  fork's `BaseTheme.cpp` already holds its empty-cover code; the probe conflicted on context only).
- **SKIP (37):** Plugins (RULED SKIP): `db9dd3916` `7990db2bb` `e93f8d1f9` `d5d0bea1d` `d9764e2b7`
  `861683ccc` `00897520e` `c9f64d0db` `164f0995d` `e8299b5f1` `552c932b4` `308cd5221` `11767d517`.
  Dictionary or clipping (deleted): `6b863e485` (the fork has no `drawSelectionActions`), `280895ff6`
  (`initWithRing` has no caller; only DictZip uses the segmented ring), `b6605a518`, `ecfb24827`,
  `5b9917136`, `aaf50e442`, `1646c178f`, `7050511d4`, `0ecc7d781` (also a padded back-tap target for a
  control-center tap band the fork lacks), `4ef42ee1e`. TTF/vector fonts (none in the fork): `4c9ec287d`
  (also moves the SDK), `51e0baa2c`, `e70e3f1aa`. Font downloader (absent): `5880246d9`. Portrait only:
  `45986f29e`, `5a90f7a0f`, `5c37b1230`. About screen (absent): `5936f4850`, `44f78b5e6`, `5d7310413` (also
  moves the SDK). Button remap activity (absent): `bb93a462c`. Screenshot (absent): `8503b7fb4`. Strings
  absent: `551d48e7f`. Build script absent: `f2a1beda4` (`patch_pioarduino_cache.py`).
- **Picco candidates** (upstream Picco work the fork's port lacks): SDK `0ca892a` (power the SE0400NQW47
  panel off after every refresh) and `a666c92` (Picco displays save power between pages), both in
  `37138937b` and not in the fork's SDK pin `65c8bd8` (`5e94fe7` battery steps is already there as
  `a8fd0e2`); a padded header back-tap target so near-misses do not open the frontlight control center
  (`0ecc7d781`, only relevant with a control center).
- **HELD (2), for the owner:**
  - `37138937b` SDK bump (eego and Picco fixes). It gives the Picco panel power-off after each refresh and
    power saving between pages, which should lengthen battery life. It costs a `freeink-sdk` pointer move
    over upstream SDK history the fork has not reviewed (eego commits too), so every board needs a rebuild
    and a device check. Recommendation: cherry-pick only `0ca892a` and `a666c92` onto the fork's SDK branch,
    then check Picco refresh and wake on the device.
  - `136c26553` license notices. It adds license headers and a `licenses/` folder, which the fork should
    carry as a public fork. Its `licenses/fonts.txt` lists upstream's fonts, not the fork's (Libre Franklin,
    the SD families, the licensed editor faces stay out). Recommendation: take it with a fork-specific font
    inventory written from `lib/EpdFont`.
- **Still HELD for renders (owner):** `0305aaa67` and `072b6fc74`, with their follow-ups; none in this range.
- **Caches:** section 88 -> 89 (row in `docs/file-formats.md`); CSS 13 and book.bin 14 unchanged.
- **Adversarial review** (`docs/adversarial-review-2026-12-03-batch-10.md`): no finding survived refutation;
  two raised and refuted. The reviewer left areas 5, 6, 9 and 10 unreported; the porter checked them by hand.
  The gates found one break the review did not (`BuildHtmlTest`), fixed.
- **Device behavior is UNCONFIRMED** for everything: dither and overlay on a panel, captive portal on a
  phone, ruby, heap freed (not measured), the Picco polarity case.

Gates (final tree, this worktree): `pio run -e default` SUCCESS, RAM 59,628 B (18.2%), Flash 5,311,315 B
(81.0%); `BleHidHost.cpp.o` built (525,572 B, 46 nimble entries in its `.d`). `pio run -e picco` SUCCESS, RAM
72,024 B (22.0%), Flash 5,117,622 B (33.8%). `pio run -e simulator` SUCCESS (on the simulator's
`campaign-b10`). `tools/latency/gate.sh` OK (14 turns, 2 Home entries, 2 Settings moves) on a fresh
`.pio/build-sim` build. Host tests: 1069 of 1069 pass. Against batch 9: RAM -296 B (default) / -312 B (Picco),
Flash -2,294 B / -1,884 B. `platformio.ini` changed, so every env rebuilt once.

### Batch 11 (2026-12-04): `818a15400`..`4084e3afe`, 50 commits

Upstream commits 151-200 after `83f9cc058`. Standing owner ruling "All of them". Branch `campaign-b11` on
`origin/main` `691276356` (via `picco-layout`), one commit per upstream commit with `(ported from upstream
<sha>)`, hand-ported in upstream order; `git cherry` showed no commit already applied, and each was probed
with an empty `cherry-pick --no-commit`. No `freeink-sdk` pointer move. No translation unit added, removed
or renamed, so no simulator branch or iOS source-list change. Not pushed.

- **TAKEN (4):** `4da7bb900` Home cover rebuilt from the OPF when the book cache is gone (fork `0b6fab10b`;
  `Epub::generateThumbBmpFromSource`); `4b6fdece1` headings never hyphenate (fork `720bebf95`; the fork's
  `linebreak::` mode byte is forced to whole words inside h1-h6; section 89 -> 90; new case
  `HeadingHyphenation.AHeadingKeepsItsWordsWholeAndTheNextParagraphHyphenates`, fails on the old code);
  `3a5bfac37` Show File Extensions toggle (fork `8c35e4c2a`; flat Settings, System, after Keyboard, default
  on; `FIXED_ENTRY_COUNT` 20 -> 21; English and Spanish strings; USER_GUIDE 3.3); `57bdfb85e` branch-and-hash
  version for picco and sticky (fork `66a37acd3`; seen in the picco build's app descriptor,
  `1.5.34-BD-dev-campaign-b11-<sha>`; `picco-gh_release` keeps its literal).
- **PARTIAL (5):**
  - `9d76fc7b9` (fork `b05c5632f`): PROPFIND answers 403 on protected paths. Not taken: the credential-file
    block, which contradicts fork `75573489e` (dot-paths open to WebDAV for card mirroring); the fork's
    `FsHelpers::cardName` already trims names as SdFat does.
  - `3c42dfdef` misc fixes (fork `81ee6981e`): exact href match beats a filename-only one; ruby vector sized
    only for ruby blocks; BMP palette read after the real DIB header (new case
    `BmpToBmpTest.AV5HeaderedPaletteIsReadAfterTheHeader`, fails on the old code); a combining mark the font
    lacks is skipped (three draw paths); `drawImage` origin off by one; bottom-up BMPs that start below the
    screen keep reading; text-reference jump only with no saved progress; progress re-saved on estimate
    change, not every render; WebDAV PUT close failure keeps the original, COPY read error fails, COPY over a
    book clears its cache. Already here: ZipFile -1 read, file browser basepath, Home double render. Not
    taken: status bar, idle prewarm, `findAnchorDuringBuild` (the fork reads the partial's on-disk anchor
    map on purpose), image layoutOom, Display Refresh (removed again by `4921b9040`), KOReader, OPDS,
    Library, font downloader, dictionary.
  - `82e2ab0c1` (fork `1d14ff1d2`): `Section::finalizeBuild` releases the SD font caches; upstream's
    `SdCardFontTest.ReleasedLayoutCachesRewarmWithoutChangingFontMetrics` ported (passes on old code too; it
    pins that release + re-warm keeps metrics). Idle-prewarm power lock and overlay snapshot absent.
  - `82bd44e48` unused code (fork `adbcce438`): only files that applied cleanly, minus five symbols the fork
    still calls (`Page::getImageBoundingBox`, `CrossPointWebServer::getPort`, `OtaUpdater::getOtaSize`,
    `Xtc::getPath`, const `SdCardFont::styleData`), found by building. 260 lines gone. Conflicted files and
    deleted-subsystem paths not taken.
  - `9ac347573` (fork `5a770189a`): `ReaderActivity::onExit` remembers a book whose first page rendered after
    the last loop. Not taken: KOReader hunk; the ActivityManager guard (Bluetooth shutdown deferral, absent:
    the fork drains pending transitions before the activity loop).
- **ALREADY (5):** `6c18b7a18` (HAVE_MAX_FRAGMENT from `9d2f234e1`; handleFetch is plugin code),
  `a4f64a3b6` (empty probe; fork `63a999222`), `4921b9040` (the fork never had Display Refresh), `b6b7a6c1f`
  (the fork's `scripts/app_only_upload.py` already fixes #4248), `209cb53a7` (fork `468af6bde`).
- **SKIP (31):** Library index / Recent tab (ruled skip): `818a15400`, `8df647a76`. Dictionary, clipping,
  links (deleted): `86bde44ff`, `36bd50d08` (PageLink absent), `7f04359f6`, `19a36edf7`. KOReader / clipping:
  `fd4dbe41b`, `4084e3afe`. OPDS: `bd37da654`, `0333cbbe4`, `d9c3a3935`. Plugins: `b32f907e5`, `7b85dd29f`.
  TTF fonts: `d836ed4cf`, `36b9430ef`. Status bar: `4085981b4`, `ba04ca5c7`. SDK-only: `7a67cddb3` (eego),
  `ddd3b1d8e` (font downloads). eego only: `b9c234731`, `8ee47c4db` (also About, absent). Cover grid needing
  the PSRAM theme: `8276d518b`. Controls groups, X4 Pro double-click and home key (the fork pins
  `shortPwrBtn`): `22c862002` and its follow-up `1f60c80d5`. Toolbar absent: `e97d992ce`. Screenshot absent:
  `fa17b9ca7`. Serves the held pioarduino 55.03.311 bump (the fork is on 55.03.37): `622e5de95`. Upstream PR
  CI: `a22ac4af8`. X4 Pro PowerButtonInput plus SDK: `867a1210a`. No chapter_html_slim_parser suite here:
  `490813ff4`. Ubuntu font deleted: `f8a6f5cea`.
- **HELD (5), for the owner:**
  - `f8db833f1` Japanese NotoSansCJKJP in `sd-fonts.yaml`. Gives Japanese books a downloadable face; costs a
    large SD family on a two-language fork's curated list. Held with batch 4's unruled `1f9523eb4`;
    recommendation: skip.
  - `20c086117` OptionPopup scrolling. Gives long option lists a scrollable window, useful on the Picco's
    small screen; needs SDK `523122e` (not in pin `65c8bd8`), so an SDK pointer move. Recommendation:
    cherry-pick `523122e` onto the fork's SDK branch, then port (the FileBrowser home-key hunk stays out).
  - `5058eb436`, `6e7caa222` the SDK display series (Picco image rendering, ghosting, night mode, speed,
    full-tone images, panel name). Gives the upstream Picco display work; costs a pointer move to SDK
    `a8acebf`/`634a3f8` over unreviewed history (`a151950`, `07bcb25`, `7ca5f5c`, `91a5c2d`, `a2c9dcb`,
    `634a3f8`), each needing a device check. Recommendation: pick the Picco commits one by one onto the fork
    SDK with a device check, not the whole bump.
  - `472021cb7` Indic shaping without HarfBuzz. Gives Devanagari and related scripts; costs ~13k lines, a new
    `lib/OtShaper`, shaping blobs in SD fonts, file-format changes and licenses. Recommendation: skip.
- **Picco candidates** (upstream SDK work the fork's port lacks; not taken by ruling): `df3f41e` dark AA
  pixels on the SE0400NQW47; `07567ed` finish SD saves before sleep and USB transfer; `5793627`/`fcadb76`
  hold-release order; `77ae8c7` light-gray LUT timing; `10b7ae5` display transfer speed; the display series
  above; the panel-name About row from `6e7caa222` (no About screen here).
- **Still HELD from earlier batches:** `0305aaa67`, `072b6fc74`, `37138937b`, `136c26553`; nothing in this
  range serves them.
- **Caches:** section 89 -> 90 (row in `docs/file-formats.md`); CSS and book.bin unchanged.
- **Adversarial review** (`docs/adversarial-review-2026-12-04-batch-11.md`): the reviewer reported all nine
  areas clean, thinly. The porter's follow-up found two: `addDialogCancelOk` removed while the
  never-included `UiSliderDialog.h` still calls it (MEDIUM, fixed `6658bf6e3`), and three declarations left
  without definitions because their headers conflicted (LOW, fixed `b0a1206c6`).
- **Device behavior is UNCONFIRMED** for everything: covers, heading breaks on a panel, BMP palettes,
  WebDAV clients, heap after a build (not measured).

Gates (final tree `b0a1206c6`, this worktree): `pio run -e default` SUCCESS, RAM 59,628 B (18.2%), Flash
5,312,117 B (81.1%); `BleHidHost.cpp.o` built (525,648 B, 46 nimble entries in its `.d`). `pio run -e picco`
SUCCESS, RAM 72,032 B (22.0%), Flash 5,119,410 B (33.8%); its app descriptor reads
`1.5.34-BD-dev-campaign-b11-b0a1206c6`. Against batch 10: RAM +0 B (default) / +8 B (Picco), Flash +802 B /
+1,788 B. `pio run -e simulator` SUCCESS. `tools/latency/gate.sh` OK (14 turns, 2 Home entries, 2 Settings
moves) on a fresh `.pio/build-sim` build of `5a770189a` (the two later commits touch headers only, nothing
they change is instantiated). Host tests: 1072 of 1072 pass (two new cases); `LineBreakQuality.TotalFitCostsASmallMultipleOfGreedy`,
a timing case, failed once under `ctest -j6` load and passed alone and at `-j4`. `platformio.ini` changed,
so every env rebuilt in full.

### Batch 12 (2026-12-04): `fdac1f9f9`..`68d2bc00c`, 61 commits, plus two ruled ports

Upstream commits 201-261 after `83f9cc058`, the last of the round: after this batch the campaign is current
to upstream's head `68d2bc00c` (re-fetched 2026-12-04, nothing newer). Standing owner ruling "All of them".
Branch `campaign-b12` on `picco-layout` = `origin/main` `15979b052`, one commit per upstream commit with
`(ported from upstream <sha>)`, by hand in upstream order. No `freeink-sdk` pointer move. One translation
unit added (`lib/GfxRenderer/BmpStreamWriter.cpp`), so the simulator's iOS source list was regenerated:
simulator branch `campaign-b12` `11a68d36` (153 firmware TUs, 27 simulator TUs). Not pushed.

- **TAKEN (12):** `fdac1f9f9` shared streamed BMP writer (`59c4dbdff`); `3331d1896` converted sleep images
  cleared when the source changes (`3aabff189`); `c92ee9ebc` DNS cache cleared in the TCP/IP context
  (`fca7e70d2`; patched `NetworkManager.cpp` seen compiled); `b824acb78` frontlight off earlier before sleep
  (`f27050e84`); `cf27f9e3c` washed-out 4-bit native BMP (`f17537863`); `1a9fdc10d` reuse the open EPUB
  archive (`078827495`); `cdd0f3316` CJK and symbol interval presets (`c8a373dfa`; no catalog family uses
  them yet); `f7e5e655d` soft hyphens stripped from TOC titles (`994fd17c7`; book.bin 14 -> 15; new case
  `BookMetadataCacheToc.TitleIsStoredWithoutSoftHyphens`, fails on the old code); `68c22f144` GPOS overlays
  the legacy kern table pair for pair in `fontconvert.py` (`b5ec22080`; no built-in source face has both
  tables, checked with fontTools); `5b0c7c65f` only PairPos subtables read (`936b5ed44`); `4a5b7ce9e`
  `pull_request` trigger for the format check (`ce5098e88`); `68d2bc00c` inert quick-return constant and
  its strings removed (`a4a647552`).
- **PARTIAL (5):** `9d8b021f3` `ScopedTempDir` only (`e1c8d027e`); `08d9d68de` truncated book.bin rejected
  on load (`4af1483af`); `a2b0d48b0` the one Spanish string the fork has (`d6377c6a5`; the other 23 belong
  to absent features); `4c36e7cc0` sleep image selection validates only the chosen image (`0d6fce46e`; the
  onEnter white-clean move not taken, the fork has no clean there); `d4bc48688` `POST /api/settings` rejects
  an over-long or NUL-carrying string with 400 (`d255a28d3`; note in `docs/webserver-endpoints.md`).
- **RULED PORTS (2, owner 2026-12-04):** `072b6fc74` line spacing as a percentage of font size
  (`68b7d7a64`): ramp 0%..+75% in seven steps, default +30% (the step that keeps the fork's old Normal pitch,
  38 px on Edgar 14; upstream's default is +20%), saved as `lineHeight` (old key ignored, no migration), the
  tight-spacing guard, section 90 -> 91, the booknotes layout fingerprint gains a version word; new suite
  `TightLineSpacing` (`TheLastLinesInkStaysOnThePage` fails on the old clamp). `136c26553` license notices
  (`ea9a1f6e7`): upstream's texts and notices, with `licenses/fonts.txt` rewritten for what this fork
  distributes (built-in faces, every downloadable catalog family, Coelacanth, Heros Text Cut, the fallback
  faces; nothing built from local outlines is named), hyphenation notices cut to English and Spanish,
  `build_release_license.py` fitted to the fork's lib_deps and pinned SDK, and a new gate
  `test/test_font_notices.py` run by `release-fonts.yml` (upstream's own list fails three of its five
  cases here).
- **ALREADY (4):** `bb7b65399` (fork `5b5bb4d05`); `20128df05` (the fork records a failed cover in recents,
  `HomeActivity.cpp`, and has no Cover Grid or Loading popup); `bf5383c31` (per-family fallback chains,
  `build-sd-fonts.py:55-124`); `1d34d57a8` (the fork streams its own manifest, `FontManifestParser.h`; its
  SDK move is HELD below).
- **SKIP (31):** fui header path: `8d758438b`, `ca1a8c1e5`, `f63fa849d`, `fed03d62d`. Plugins (ruling):
  `428ce8ce7`, `d2b62a070`, `f97dfce70`. Dictionary (deleted): `a3178331d`, `dd86a5ec1`. Vector or embedded
  fonts: `461dec258`, `d1fda4e6f`, `6b868235b`, `c84f63ed6`, `ced0c4466`. Library (ruled skip): `65bfafda2`,
  `fb72db961`. CJK SD catalog, follow-ups of the `f8db833f1` SKIP ruling: `352877f1a`, `47a4e9e5d`.
  KOReader sync and bookmarks (deleted): `589522ec5`. Absent here: `e9ef1c55c` (no entry-actions popup in
  the fork's FileBrowserActivity), `177d06940` (no Paper Mono board), `39348bac6` (no `rawInputActive`),
  `92e8714a3` (no `PageBorderBox`), `22ac5b74e` (no `TxtToHtml`), `d253e1f31` (no `web.css`), `4ad46a187`
  (no toolbar overlay), `a71161f31` (OnePage C61 board; its HalMemory heap gate is a Picco candidate below).
  SDK-only: `b1660ead3` (`98af62b` -> `de19f15`), `79ae14ff8` (`634a3f8` -> `995d9bd`). Upstream release
  housekeeping: `4950aae29` (its multi-env RC workflow; the fork's is single-env), `cfc76112d` (upstream's
  version bump).
- **HELD (9), for the owner:**
  - `7e1476442` shrink built-in font tables. Measured gain about 370 KB of flash on default (60 glyph
    tables, 740,192 B, halved by compact records) plus about 175 KB of deduplicated interval and kern
    tables; nothing on the Picco. Cost: a glyph API refactor across about 22 GfxRenderer call sites and the
    fork's GlyphSource. Recommendation: its own task with a pixel-identical render check.
  - `5c4e609c0` custom UI font setting. Gives an SD face for the UI; overlaps the fork's System font
    setting and its built-in matrix. Recommendation: skip.
  - `0527d0eab` autohint and heavier UI fonts. Ubuntu is absent here; the rest changes Noto Sans and the
    1-bit threshold, a visual change that needs renders. Recommendation: skip the UI half; the empty TAB
    glyph is a small optional piece.
  - `a6be7fd06` TLS record reservation and download range. Needs SDK `e49d6b8` (not in pin `65c8bd8`).
    Recommendation: take with that SDK pick.
  - `d22703897` faster page rendering with PSRAM. Picco only; needs device timing. Recommendation: its own
    task with a measured before/after on the Picco.
  - `1fc308cb6`, `3393b179f` serial TAP/KEY/LIGHT hooks. KEY needs RemoteButtonInput (came with the skipped
    Bluetooth page turner); upstream builds them only into dev envs. Recommendation: skip.
  - `6e1b657e3` SDK `995d9bd` -> `ca8ac41` and `ee5e25ea8` SDK `de19f15` -> `ffbb9a2`: pointer moves over
    unreviewed SDK history (OnePage fixes, OPDS login origin, X4/X4 Pro text AA speed, BLE connection
    parameters). Recommendation: pick wanted SDK commits one at a time, as ruled for the display series.
- **Picco candidates** (upstream work the fork's Picco port lacks; not taken by ruling): SDK `8bff3d2` wake
  the touchscreen during init (in `6e1b657e3`'s range); SDK `74a36ef` AW32001 charger and `fe8d01f`/`5cc4da3`
  (in `1d34d57a8`'s range); `0ca892a` + `a666c92` panel power-off and `523122e` popup scrolling (ruled TAKE,
  separate SDK steps); the display series; `d22703897` PSRAM rendering; `a71161f31`'s HalMemory heap gate.
- **Caches:** section 90 -> 92 (91 line spacing, 92 review fix); book.bin 14 -> 15; rows in
  `docs/file-formats.md`.
- **Adversarial review** (`docs/adversarial-review-2026-12-04-batch-12.md`): no critical or high. Fixed in
  `1adad697b`: the guard after text measured ink minus the cap-ink trim (7 px short on Libre Franklin 14),
  and the font notice gate let 11 families escape. Recorded, not fixed: `fontconvert.py` still sums GPOS
  subtables where the SD converter keeps the first.
- **Device behavior is UNCONFIRMED** for everything: line pitch and tight pages on a panel, sleep images,
  frontlight timing, DNS, EPUB open speed, settings web API.
- **Observation, not changed:** `lib/EpdFont/scripts/sd-fonts.yaml` already named one of the owner's
  private families before this batch (pre-existing, outside this batch's scope); the new notices do not.

Gates (final code tree `1adad697b`, this worktree): `pio run -e default` SUCCESS, RAM 59,708 B (18.2%),
Flash 5,313,875 B (81.1%), against batch 11 RAM +80 B, Flash +1,758 B; `BleHidHost.cpp.o` built.
`pio run -e picco` SUCCESS, RAM 72,104 B (22.0%), Flash 5,120,366 B (33.8%), against batch 11 RAM +72 B,
Flash +956 B. `pio run -e simulator` SUCCESS. `tools/latency/gate.sh` OK (14 turns, 2 Home entries,
2 Settings moves) after a fresh `.pio/build-sim` build (run it with zsh; under bash its path lookup
fails). Host tests: 1086 of 1086 pass (`ctest -j4`); Python: `test/test_font_notices.py` 5 OK,
`test/test_release_license.py` 4 OK. `build_release_license.py --env default` writes a 778 KB LICENSE.

### PSRAM render port (`d22703897`), 2026-12-04

Owner ruling 2026-12-04: TAKE as its own task. Ported by hand on branch `psram-render` from `f43e26edb`,
commit subject `... (ported from upstream d22703897)`. Detail, guards, pixel gate, sizes and the
owner's Picco timing steps: `docs/psram-render-2026-12-04.md`; review:
`docs/adversarial-review-2026-12-04-psram-render.md`.

- **Taken:** `HalMemory::allocatePsram` (header-only), the SD prewarm read batching through a 16 KiB
  PSRAM staging buffer, `glyphBitmap::drawPair` (the fork passes both planes' masks), the gray-pair
  target in `GfxRenderer` (plus a per-plane split of `renderCharImpl`'s per-pixel fallback, which
  upstream does not need), and the reader's PSRAM plane pair in `renderGrayOverlay`.
- **Not taken:** clipping-highlight and EEGO A4 parts (no clippings, no EEGO here),
  `absoluteImageGrayscale` (not in the fork), the benchmark EPUB and clipping Python tests.
- **Inert on the owner's Picco:** the gray-plane half needs `supportsStripGrayscale()`, which the
  SSD2677 driver does not report (upstream's SDK `de19f154` reports `stripUploads = false` for it too).
  Only the SD batching runs on that unit. Making the SSD2677 strip-capable is an SDK change: HELD.
- **Gates:** C3 `default` flash.text -4 B, RAM 0; `picco` +3,248 B flash, RAM 0; simulator pixel gate
  0 differing pixels on Home and three reader pages for Now vs port and Now vs port-with-PSRAM-path-forced
  (negative control 25,236); host suite 1,112 of 1,112.

### Backlog re-measured 2026-11-27: the campaign stopped after batch 5

Owner: *"pull in upstream for crosspoint-firmware and crosspoint-simulator and
see what is needed to keep up this fork with it"*. Both upstreams and the SDK's
were fetched and measured. **Nothing was merged, picked or built.** This section
is a map, not a batch.

Measured at: firmware `origin/main` `f42b03cae`, `upstream/develop` `dd86a5ec1`
(tag `2.1.0rc` + 6); simulator `origin/main` `d4e448b0`, `upstream/main`
`74a116dd`; SDK fork pin `119f3ed`, upstream firmware's SDK pin `de19f15`.

**Where the campaign stands.** No batch followed batch 5. Since 2026-11-08 no
commit on `main` carries a `cherry picked from` line, and one names an upstream
port by hand (`082eedf9b`, 2026-11-25, the Picco header back button, from
`720b995a5` with `ce9f5c28e`). Batch 6 still starts after `fca8f55f5`.

| | count |
|---|---|
| `main` ahead of / behind `upstream/develop` (from base `1a7f5a9e3`) | 1,194 / 552 |
| absent by patch id (`git cherry`) | 506 (46 present) |
| non-merge commits after `fca8f55f5` (the untriaged range) | **337** |
| of those, dated before the campaign stopped (2026-11-08) | 251 |
| of those, dated since | 86 |
| upstream's pace, the 31 days to 2026-11-27 | 143 non-merge commits, about 32 a week |

**Probe of the 337** (`scripts/upstream-probe.sh`, sequential, upstream order,
throwaway worktree off `origin/main`, SDK pointer moves dropped). Unlike the
2026-11-07 probe it also drops conflicts in paths the fork does not have, so
"conflict" below means a file the fork still has. Every row is in
`docs/data/upstream-backlog-2026-11-27/firmware.tsv`.

| result | commits | meaning |
|---|---|---|
| conflict | 247 | conflicts in a live file; by-hand work or a skip |
| dead-only | 46 | touches only paths the fork deleted; skip |
| already here | 16 | empty pick or patch id present (3 of the 247 conflicts also have their patch id present) |
| clean | 10 | applies as is |
| clean-live-part | 9 | applies once its deleted-path hunks are dropped |
| SDK pointer only | 9 | nothing to take in this repo; the change is in the SDK |

Of the 10 clean: two are ruled SKIP (`99c2f09d1` TTF upload, `965722cf8`
Libron), one was reverted on 2026-11-07 for missing SDK code (`0a9077722`). The
other seven: `93e98bb78` pioarduino pin in release.yml, `87f9c34c6` zip central
directory in one read per entry, `6251054be` merged sleep image pools,
`d663dcc6f` sleep images shuffled without repeats, `a4f64a3b6` XTC bit depth
from its pages, `209cb53a7` blocked activity time is not idle, `bb7b65399` web
rename keeps the extension. Applies is not builds; none was built.

Of the 247 conflicts: 89 conflict in a single file, and 27 conflict only in
docs, translations, the test list or CI files. 34 touch 20 files or more. The
files that conflict most often: `EpubReaderActivity.cpp` (50 commits),
`english.yaml` (33), `CrossPointWebServer.cpp` (28), `USER_GUIDE.md` (25),
`test/CMakeLists.txt`, `SettingsList.h` and `main.cpp` (24 each), `Section.cpp`
(23), `CrossPointSettings.h` and `docs/file-formats.md` (21 each).

**The 337 by subject** (a regex over commit subjects, first match wins, so each
count is approximate; the grouping script is not kept, the subjects are in the
TSV):

| group | commits | where it stands |
|---|---|---|
| Settings, lists, headers, keyboard, themes, Home | 57 | live code, mostly conflicts; the fork's flat Settings and Lyra Six rules apply |
| Reader and EPUB layout | 53 | live code; the core of what is worth taking |
| SD plugin system (`2600a79ea`, 117 files, and its follow-ups) | 30 | **no ruling yet** |
| Dictionary, clipping and highlight | 27 | dictionary deleted here (`1d37cb851`); clipping (`d7fcc7cec`, 104 files) **ruled SKIP 2026-11-28** |
| Fonts, SD fonts, glyphs | 25 | live code; the fork's font ids and families are hand-curated |
| Docs, CI, chores | 22 | low value; taken or skipped per commit |
| Other boards (Metalio, EEGO A4, OnePage, Paper Mono, LilyGO, X4 Pro) | 18 | boards held since 2026-09-14 |
| KOReader sync, OPDS, bookmarks, sync on sleep | 15 | deleted subsystems; skip |
| Power, heap, Wi-Fi, TLS, SdFat | 15 | live code, mostly fixes |
| Web UI and server | 15 | live code |
| Bluetooth page turner for X3/X4 (`fecee610c`, 64 files) and follow-ups | 11 | ruled SKIP 2026-12-03, with follow-ups |
| TrueType and embedded `@font-face` | 10 | ruled SKIP 2026-11-08 with `aaf683798` |
| Translations and new languages (Indic `472021cb7`, 98 files) | 9 | en/es parts only, by the two-language ruling |
| SDK pointer bumps | 9 | see the SDK below |
| Upstream's own Picco support (`261726f61`, `fb2a8a8f1`, `8f4d035cb`, `b6b7a6c1f`, `6e7caa222`) | 5 | the fork has its own Picco port; reconcile by hand |
| Unmatched | 16 | read the TSV |

**Owner decisions the range will raise** (new features, none ruled; each also
decides its follow-up commits): the SD plugin system; clipping and highlight;
the Bluetooth page turner; TXT and Markdown through the EPUB pipeline
(`9c103c87f`); the settings checkbox, grouping and reordered controls
(`d1509d073`, `87fc4ab73`, `22c862002`) against the fork's flat list; paragraph
indentation and line spacing as a percentage (`458be7ed2`, `072b6fc74`, both
page-format changes); NotoSerif moved to an SD font (`fc2de152c`); static GIF
(`b64d797c0`) and the JPEG viewer (`15503ac34`); swipe to delete
(`ba39565ce`); a custom UI font (`5c4e609c0`); the image grayscale toggle and
the all-panels display pass (`5d1142c18`, `5058eb436`); reading progress on
Lyra (`08d9d68de`); Show File Extensions (`3a5bfac37`); opened-only Recent
(`8df647a76`). The eight questions held from batch 5 and the seven held from
batch 4 are still open above.

#### What keeping up takes

1. **A batch a week.** Upstream lands about 32 commits a week. The campaign's
   batches were 40 to 50 commits, so one batch a week holds the line and
   anything less grows the backlog by about 140 a month. Clearing the 337 is
   seven batches.
2. **Rule on features before the batch that reaches them.** About 110 of the
   337 (plugins, dictionary and clipping, sync and OPDS, TrueType, other
   boards, translations) are settled by a ruling, not by porting. Batches 3 to
   5 spent most of their weight on HELD for the same reason.
3. **Move the SDK, or most held items stay held.** See below. This is the
   largest single cost and the batch log shows it: item after item waits on an
   SDK API "absent at the pin".
4. **Expect by-hand work on the same ten files.** The conflicts cluster in the
   reader activity, the settings tables, the web server and `main.cpp`, where
   the fork's own rules live. That does not go away; it is the price of the
   divergence recorded at the top of this file.
5. **The simulator follows the firmware.** Take a simulator stub when the
   firmware takes the feature it stubs, not before.

#### freeink-sdk

The fork's SDK pin `119f3ed` is 69 commits past the common base `76e61c4e`
(2026-08-15). Upstream firmware pins `de19f15`, 451 non-merge commits past that
base: **429 absent by patch id, 22 present** (335 absent on 2026-11-07, against
the older pin `1dc07f6`). 71 of them are dated since 2026-11-08. By directory
(file touches across the 429): `libs/display` 570, `libs/hardware` 475,
`libs/font` 449, `libs/network` 227, `libs/ui` 217, `libs/book` 75. Upstream
keeps moving firmware work into the SDK (FreeInkFont, the list and UI kit,
network and OPDS code), so a firmware commit that looks small often needs an
SDK commit first. The 2026-09-14 rule still holds (cherry-pick by area, do not
rebase), and the six fork commits listed under "Taken EARLY" must survive any
bump. Not probed per commit this pass.

#### Simulator

The fork and upstream share **no merge base**: the fork's history was rewritten
on 2026-10-11 when Albo left it (its own commit subjects say so), and the
rewrite renamed the upstream side too (roots `5a7787ae` here, `d0c07a2d`
upstream). So `git merge upstream/main`, the step `FORKING.md` gives, refuses
as unrelated histories. Compare by patch id and cherry-pick.

`git cherry origin/main upstream/main`: **43 absent, 103 present** (39 absent
on 2026-11-07). All 43 are after the 2026-08-15 merge (`f97992f3..upstream/main`).
Probe, same script, rows in `docs/data/upstream-backlog-2026-11-27/simulator.tsv`:
33 conflict, 6 clean, 1 clean-live-part, 3 dead-only.

- **Board profiles (11):** PaperMono `8323320d`, X4 Classic `6aa3b547`, Metalio
  `54c0aab6` and Plus `84c3421d`, EEGO A4 `0111b4c6` `4d5bcbfb` `ba4d455c`,
  upstream's Picco profile `a52b4131`, OnePage and the rest in `74a116dd`,
  `212e764e`, `022f7098`. They follow the held boards. The fork has its own
  Picco profile.
- **Stubs for upstream firmware HAL and features (19):** USB drive, deep sleep,
  `HalMemory`, X4 Pro, clippings, SD plugins, Bluetooth, the "missing stub"
  series. Each is wanted only when the firmware takes its feature. A clean
  apply here can still break the fork's build: `e39eab51` changes
  `verifyPowerButtonWakeup` to upstream's signature.
- **Simulator behavior and tooling, wanted whatever the firmware does
  (13):** FreeRTOS shim with a real binary semaphore `09e28c90`; light and dark
  gray swapped `86995953`; the firmware web manager running in the simulator
  `097f44e0`, handlers inside `handleClient()` `d2dcc9d2`, WebServer
  middleware `8dcf00b0`; scripted keys held at 0 ms `c9e68ef8`; HTTP shim
  timeouts and `SecureHttpClient` `39f73fa5` `5b380779`; wait for log lines in
  input scripts `859e5cd1`; HTTP answers from a routes file `1126805b`; print
  the screen's text after each refresh `55142986`; window scaling by
  environment variable `bc025748`; system time declarations `98cb0daf`
  (clean). All but the last conflict. Whether the fork's own headless QA
  (`crosspoint-simulator/docs/headless-qa.md`) already covers the scripting
  ones was not checked.

#### Limits of this pass

- Sequential probe: a commit that applies clean was committed in the probe
  tree, so later commits were tested on top of it. A conflicting commit was
  dropped, so commits that depend on it also conflict.
- "dead-only" and "clean-live-part" go by whether a path exists at the fork
  head. A file upstream adds inside a deleted subsystem counts as applying.
- The subject grouping is a regex; counts move by a few either way.
- Nothing was built or run, on any board or in the simulator.
- The SDK was counted, not probed.

Re-run:

```bash
git fetch upstream
git worktree add --detach /tmp/probe origin/main
scripts/upstream-probe.sh /tmp/probe fca8f55f5 upstream/develop out.tsv   # firmware
git worktree remove --force /tmp/probe
# simulator, from ~/src/crosspoint-simulator, same script:
#   .../scripts/upstream-probe.sh /tmp/simprobe f97992f3 upstream/main sim.tsv
# SDK, from freeink-sdk/: git cherry <fork pin> <upstream pin>
```

**Working copies on this Mac, as found 2026-11-27** (left untouched):
`~/src/crosspoint-reader` `main` is 245 behind `origin/main` and 1 ahead
(`2730016ae`, 2026-11-13; a commit with the same subject is on `origin/main`),
with uncommitted edits to `BUGS.md` (a B-074 entry dated 2026-10-09) and to
this file (a "`main` history was rewritten after 2026-08-06" section dated
2026-10-06, which is not on `origin/main`). `~/src/crosspoint-simulator` `main`
is 37 behind `origin/main` with 15 untracked mockup images.


## One working copy per project

Multiple clones is what actually costs time here. The live pair is:

- `~/src/crosspoint-reader` — firmware. `origin` is
  `natebunnyfield/crosspoint-reader`; `upstream` is the project. There is no
  separate `fork` remote — confirmed via `git remote -v` (2026-08-30); an
  earlier version of this line claimed one existed.
- `~/src/crosspoint-simulator` — simulator. `origin` is
  `natebunnyfield/crosspoint-simulator`, `upstream` the project.

Other clones exist and are **not** working copies: `~/src/crosspoint` and
`~/src/xteink/crosspoint-reader` both point `origin` straight at *upstream*,
so a push from either targets the upstream project rather than the fork.
`~/src/pluspoint-reader` is ngxson's separate OS rewrite.

Before deleting or consolidating any clone, check it for uncommitted work.
On 2026-08-03 `~/src/xteink/crosspoint-reader` held 451 lines of a ring-clock
activity that existed on no branch and no remote and would have been lost;
it is now `rescue/ring-clock` on the fork.

**`gh` follows `origin`, not this doc's advice — a bare invocation in this
checkout resolves to UPSTREAM.** `gh run list`, `gh pr list`, and
`gh api repos/...` with no `--repo` all default to the repo `gh` infers from
context, which for the `~/src/crosspoint-reader` clone is
`crosspoint-reader/crosspoint-reader` (upstream), not the fork — `origin` here
being the fork doesn't change what `gh` picks. Always pass
`--repo natebunnyfield/crosspoint-reader` explicitly, including inside
`gh api` endpoint paths (`gh api repos/natebunnyfield/crosspoint-reader/...`).
This already caused one near-misdiagnosis: [B-041], 2026-08-29.

## Submodule

`freeink-sdk` is pinned at a commit ahead of its own `main`
(`heads/main-25-ge514a86`). A fresh clone that skips it builds against the
wrong SDK with no obvious error:

```bash
git submodule update --init --recursive
```

`repo-status.sh` flags the submodule when it is uninitialised (`-`) or has
drifted off the pinned commit (`+`).

### 2026-09-14 — 17 display commits taken; CHERRY-PICK, do not rebase

We were at `352098e` (2026-08-15): **10 ahead / 151 behind**, the 10 all local
`KeyboardPanel` icon work. 44 of the 151 are display.

**A full rebase is the wrong move and this is the reason.** Upstream reworked
the same keyboard component our 10 commits live in — it solved the alt-hint
collision by reserving vertical headroom where we inset the hint into its
corner — so every one of our 10 conflicts, each needing a visual judgement call
about a keyboard the owner has already signed off. That is real cost for no
display benefit. Cherry-pick the area you actually want onto our head instead.

**Mechanics that matter if you repeat this.** Filter merge commits
(`git log --no-merges`) or the first merge in the range stops the run looking
exactly like a conflict. Of 37 non-merge display commits, **18 applied clean**.

**The 19 that did not are one coherent group, not 19 problems**: new board
support we do not ship — EEGO A4, Xteink X4 Classic, Waveshare
ESP32-S3-ePaper-3.97 — and the `grayscale-capabilities` series
(`3080ca2`, `70102f0`, `4a69a29`, `a3db714`, `d02deed`, `3c6e110`, `6644bf2`,
`5916724`, `2cca22f`, `4b8188e`, `39606d5`) which depends on those boards
landing first and mostly conflicts in `BoardConfig.h`. Taking them means taking
the hardware half too; that is a deliberate pass, not a cherry-pick.

**One of the 18 was dropped after it built red**: `208afe8`, the EpdBus shared-SD-rail
fix, references `BoardConfig::isOnePage` — an ESP32-C61 profile that is not our
hardware. Added by `3e5aff1`/`40503d5` in `libs/hardware/`, which we did not take.

Taken (our shas): `054f965` X3 skip POWER_ON when the UC8253 is already powered,
`ded0676` UC8279 WW/WB exchange for the X3 AA tables, `f409fb3` ghosting via
power-off after AA refresh, `44c6fa9` skip power-off when the screen is off,
plus the X4 Pro deep-sleep park and bounded wait, a UC8279 grayscale plane
inversion fix, and PaperMono window refresh.

Branch `sdk-display-2026-09-14` on our SDK fork. Verified: `default`,
`gh_release`, `sticky`, `simulator_x3` build; 751/751 firmware and 90/90
simulator tests. The panel behaviour itself is **device-only** — no simulator
shows ghosting or a power sequence.

### 2026-12-04 — SDK step (owner rulings of 2026-12-04)

The ruled SDK picks, one at a time onto the fork SDK's `main` (`65c8bd8`), each built before the
next; firmware branch `sdk-step` from `fce17c064`. Upstream SDK remote `upstream` =
`https://github.com/Free-Ink/freeink-sdk.git` (from `git show upstream/develop:.gitmodules`).

| Item | Outcome | SDK | Firmware |
|------|---------|-----|----------|
| `0ca892a` + `a666c92` (fw `37138937b`) Picco panel power-off | **ALREADY**: picked by the 2026-11-05 Picco port as `edd96d8` and `551db00` (source bodies match, except `551db00` drops upstream's `DisplayPmLock`, which the fork has nowhere, and leaves out upstream's `test_picco.cpp`/`pro_stubs` test additions). The fork then ruled "Stay powered" (2026-11-27, SDK `666ec93`, `119f3ed`) and calls `powerOffBetweenFrames` from `HalDisplay::powerOffIdlePanel` after 2 s idle. Nothing to do; re-picking `0ca892a` would undo that ruling. | none | none |
| `523122e` scrolling option-dialog window | picked, conflict by hand: the fork's `option-dialog.h` predates upstream's content band and fixed-width options, so only the window and scroll bar went in | `b7bdefa` | pointer only |
| `20c086117` OptionPopup scrolling | **HELD**, see below; RULED 2026-12-04 (option B), ported as `93449d637`, see "four more owner rulings" | | |
| `e49d6b8` + fw `a6be7fd06` TLS reservation / range | **HELD**, see below; RULED N/A 2026-12-04, see "four more owner rulings" | | |
| `8bff3d2` Picco touchscreen wake | picked, by hand: the fork lacks upstream's GET_SYSINFO multi-touch query (`2264d13`), so only the SET_POWER(ON) handshake; LOG_* via the firmware's `Logging.h`, as FrontlightManager does; upstream's wake tests on the fork's touch suite (fail on the old driver) | `d5c45e4` | pointer |
| `74a36ef` AW32001 charger | picked, conflict in the fork's Picco `readStatus` (kept its body, read via `activeCharger()`); `test_aw32001` adapted to the fork's `Status` (no `chargeComplete`/`chargerStatus`); fails 20/28 on the old code | `f4c385a` | pointer |
| `a71161f31` heap gate (hunk only; the OnePage C61 board stays out) | ported (review finding 1: on the Picco the floors now count ~8 MB PSRAM, so the gate practically never closes there; kept as upstream ships it, recorded in `docs/adversarial-review-2026-12-04-sdk-step.md`): `buildTickHeapGate` reads `HalMemory::getDefaultHeap()` (header-only `lib/hal/HalMemory.h`, no new TU, so no iOS source-list regen); simulator gets its own `src/HalMemory.h` over simheap | none | yes |

**HELD: `20c086117` OptionPopup scrolling.** Upstream's port edits an OptionPopup built on
`fui::optionDialog`; the fork's `src/components/OptionPopup.h` draws through
`BaseTheme::drawOptionPopup` and caches its own hit layout, and nothing in the fork calls
`optionDialog`. So the SDK half is in, unused. Two defensible ways: (A) move the fork's popup onto
`fui::optionDialog` and port upstream as written (changes the popup's look; touch hit rects then come
from the interaction table); (B) keep the theme-drawn popup and add a visible window plus scroll
offset to `drawOptionPopup` and `getLayout` (keeps the look; the SDK pick stays unused). Owner's call. **Ruled 2026-12-04: B.**

**HELD: TLS reservation (`e49d6b8`, fw `a6be7fd06`).** `e49d6b8` rewrites `SecureClient::reserveFullRecord`,
which the fork's SDK does not have: it came with `118c672` and `813a3c8` (unruled), and the only caller is
the SDK's `ResumableFetch` (`SecureHttpClient::setReserveFullRecord`), which the fork does not use
(`src/network/HttpDownloader.cpp` drives `SecureHttpClient` directly). The firmware's range half edits
`CrossPointWebServer::handleFetch`, the plugin fetch the fork skipped (plugins RULED SKIP 2026-11-27).
Options: (A) pick `118c672`, `813a3c8`, `e49d6b8`, add `a6be7fd06`'s wolfSSL patch and flags, and opt
`HttpDownloader` into `setReserveFullRecord` (new heap behavior on every TLS download, device-only to
measure); (B) record it N/A for this fork. Owner's call. **Ruled 2026-12-04: B, N/A.**

**Build note.** Builds in two worktrees at once break each other: the `custom_sdkconfig` core rebuild
reinstalls the shared `framework-arduinoespressif32` package per env, and the shared
`~/.platformio/build_cache` sconsign is written by both. One picco and one default run here failed that
way (missing `Arduino.h`/`Network.h`, a sconsign rename error) while another worktree built; both passed
when rerun alone. Wait for `pgrep -f "pio run -e"` to be empty first.

**Sizes** (main image; baseline `fce17c064` -> `098c34d8d`): picco RAM 72,104 -> 72,112 B, flash
5,093,742 -> 5,095,134 B (+1,392: touch wake +1,172, AW32001 +120, heap gate +100); default RAM 59,708 ->
59,716 B, flash 5,287,251 -> 5,289,533 B (+2,282). One default run in the middle read 59,948 / 5,280,859
right after the shared framework was reinstalled by another worktree's build; the runs before and after
agree with each other, so that one is not used. Host tests: `ctest` 1086/1086 run pass; SDK suites:
touch (new wake cases), battery 4554/28/54178 checks 0 failures, FreeInkUI 2676 checks with the same 3
failures as at `65c8bd8` (lines 714, 1257, 2615 there).

**Device-only, UNCONFIRMED:** the touch wake handshake (watch for the "Picco touch power-on
acknowledged" log line at boot, and taps after a cold start and after a wake from sleep), the AW32001
read (needs a Picco that carries one), and the Picco heap gate (a long chapter build should no longer
stall once internal RAM is short). None was run on a device.

### 2026-12-04 — SDK display series (owner ruling of 2026-12-04)

Firmware branch `sdk-display` from `f43e26edb`; SDK branch `sdk-display` from the fork SDK's `main`
`f4c385a`. Range: upstream SDK `6a208c0..a8acebf` (fw `5058eb436`) and `77ae8c7..634a3f8`
(fw `6e7caa222`), filtered to the Picco display path: 24 commits. Full table, method and the HELD
options: `docs/sdk-display-series-2026-12-04.md`. Review: `docs/adversarial-review-2026-12-04-sdk-display.md` (two passes: the first three picks, then block B).

| Item | Outcome | SDK | Firmware |
|------|---------|-----|----------|
| `ea37de4` DEPG0397 FAST / border parking | TAKEN in part (SE0400 FAST-to-mode-3 held with block A; power-on before the SSD2677 MSB upload left out under "Stay powered", `119f3ed`) | `7385509` | `c1eacec7b` |
| `fcadb76` hold-release order | TAKEN (no charger-enable block in the fork) | `6599c76` | `dcb20e5fd` |
| `5793627` ...Picco only | TAKEN, plus a `gpio_set_level` stub for the Picco touch host test | `b82d670`, `39c0d1b` | `296522493` |
| `b5f9f17` unused LUTs | ALREADY (never in the fork) | | |
| `bde5bc5` X4 Classic direct AA | SKIP, not the Picco | | |
| `855d7c9` + 17 more (reader refresh, overlay, SSD2677 redraw/night mode, DEPG custom FAST, Picco gray LUTs, `634a3f8`) | **HELD, block A**: rewrite onto upstream grayscale machinery the fork lacks; upstream's end state powers the SE0400 off on reader pages and redraws, against "Stay powered". Options A1-A4 in the series doc | | |
| `f84a123` PSRAM framebuffer on the Picco | **TAKEN** (ruled TAKE as block B): clean pick; agrees with the heap gate and the PSRAM render port (both read/allocate by heap caps, neither assumes where the framebuffer lives) | `3c87fbc` | `e4804b699` |
| block A, run | **STOPPED after `e558af3`** (SDK `3452e24`, SDK fork branch `sdk-display-blockA`, not on `main`): measured ~48 groundwork picks plus block A's 18, each hand-resolved against the fork's own facade/bus code; a part-done bus/facade refactor on the X4/X3 display path for no visible gain was the worse choice (CHOICE under "make good choices"); queue in the series doc | | |
| `ea37de4`'s SE0400 FAST -> mode 3 | **CHOICE, not taken**: keep FAST on mode 2; upstream walked it back the next commit | | |

**Sizes** (main image, base `f43e26edb`): picco RAM 72,112 B throughout; flash 4,690,482 -> 4,690,482
(`ea37de4`) -> 4,690,474 (`fcadb76`) -> 4,690,490 (`5793627`). default RAM 59,716 B throughout;
flash 4,884,717 -> 4,884,713 -> 4,884,727 -> 4,884,713.

**Build note.** Twice a picco build here died in the framework stage (`objdump` on a missing
`libespressif__esp_insights.a`, once after a compile error inside `esp_log.h`) while the
`font-tables` worktree was building default and picco at the same time; `rm -rf .pio/build/picco`
and a rebuild alone fixed it. Same cause as the "SDK step" build note.

**Device-only, UNCONFIRMED:** the DEPG0397 9-frame FAST and the border parking (only on Picco units
with a DEPG0397 / SSD1677 panel; the owner's SE0400NQW47 does not run this code), and the Picco
keep-alive latch no longer dipping on wake. None was run on a device.

### 2026-12-04 — four more owner rulings (popup scrolling, Picco heap gate, TLS range, SSD2677 strips)

Branch `popup-scroll` from `8544c8d5e`. Owner, the same evening: *"make good choices for picco x3 x4"*:
where a design choice came up it was made for those three boards and recorded with the option not taken.

| Item | Ruling | Outcome |
|------|--------|---------|
| `20c086117` OptionPopup scrolling | **"Add scrolling to the fork's popup"** (option B of the HELD paragraph in "SDK step": keep the theme-drawn popup) | PORTED as `93449d637`: a visible window that keeps the selection in view, the list scroll bar beside it, touch rects per shown row, vertical-swipe paging where swipes exist. Short popups pixel-identical (measured). Only Sleep Screen (13 options) overflows on a stock card: 10 rows on X4/X3, 11 on the Picco. Choices, proof and tests: `docs/popup-scroll-2026-12-04.md`. The SDK's `b7bdefa` window stays unused. |
| Picco heap gate (fw `098c34d8d`, from `a71161f31`) | **Count on-chip (internal) RAM only, not PSRAM**, so background chapter builds pause when internal RAM is low, as on the X4 | FIXED as `a8ec6e4f0`: on the Picco the gate reads `heap_caps_*` with `MALLOC_CAP_INTERNAL \| MALLOC_CAP_8BIT` (`src/util/BuildHeapGate.h`); X4/X3 keep `HalMemory::getDefaultHeap()` (`MALLOC_CAP_DEFAULT`), unchanged; the simulator keeps the modelled heap. Closes review finding 1 of `docs/adversarial-review-2026-12-04-sdk-step.md`. Test `test/build_heap_gate` fails on the PSRAM-counting version. |
| `a6be7fd06` TLS reservation / download range (SDK `e49d6b8`) | **RULED N/A**: nothing in the fork calls the TLS part (`ResumableFetch` is unused; `HttpDownloader` drives `SecureHttpClient` directly); the range half fixes the plugin fetch the fork dropped | Nothing taken. Revisit if HTTPS downloads go through `ResumableFetch` / `setReserveFullRecord`. |
| SSD2677 strip grayscale (so the PSRAM render's gray pass could run on the owner's Picco; see the `d22703897` entry: "Making the SSD2677 strip-capable is an SDK change: HELD") | **RULED LEAVE IT** | Nothing changed; on the SE0400/SSD2677 Picco only the SD batching of `d22703897` runs. |

### Standing ruling 2026-09-10 — PDF stays out of scope, autocrop framing considered and rejected

Filed as `T-030` on 2026-09-08 and **dropped the same week by owner ruling**:
*"Drop it — PDF stays out."* `ROADMAP.md` and `SCOPE.md` stand exactly as
written; nothing in either was edited.

**Recorded because the argument FOR it was a good one and will otherwise be
re-made.** The original ask was for PDF "in the most minimal way", same
navigation as epub, with margins autocropped — *"excluding noisy edges from bad
scans and dropping page numbers to increase zoom and readability"*. That framing
directly answers `SCOPE.md`'s stated objection, which is specifically about
*"constant panning and zooming"*: autocropping the margins is the mechanism that
removes the need to pan. It also does not ask for the "first-class" rendering
that `ROADMAP.md` excludes.

The owner heard that argument, with the option to carve out the exception in
both files, and **chose to leave the scope decision as it stands.** So this is
settled on the merits rather than by oversight, and a future session that
rediscovers the autocrop reasoning should recognise it as already considered.

If it ever reopens, the question that decides everything downstream was never
answered and should be asked first: whether the device rasterizes PDFs at all
(~380 KB RAM, no PSRAM, flash at ~81%), or whether conversion happens
off-device in `~/src/claude-tools`, where there is memory to crop well.

### Standing ruling 2026-08-15 — `pagination-right` dropped, not merged

The branch made the note editor's page counter a right-aligned, regular-weight
cell in the header instead of bold text concatenated onto the file path. It was
overtaken mid-flight by the owner ruling that **removed the Create Note title
bar outright, pagination included**, so its one caller no longer exists.

Merging it would have left `BaseTheme::drawHeader`'s new right-cell parameters
with zero callers — a speculative API, not a feature. The branch is deleted;
the ruling that superseded it is the one recorded above. If a page counter is
ever wanted in a header again, write it against the surface that needs it
rather than restoring this.

### Standing ruling 2026-08-15/16 — iconography sweep, and the palette dial

Two areas gained rulings worth not re-litigating.

**The custom-iconography sweep is CLOSED** after two glyphs: the Return
arrowhead (a filled triangle, because two thick strokes cannot form a point) and
the text cursor I-beam (notched serifs plus a baseline crossbar, both taken from
real cursors rather than invented). Redrawing the battery and the charging bolt
was measured, costed and **declined** — the faults are real (the bolt is eight
literal scanlines with two flare rows at double the stem weight and the halves
offset by 1 px) but the owner ruled the sweep closed. Full note in
`docs/ui-conventions.md`. `CoverIcon` also stays: verified dead three ways —
no includer, no reference in either repo, and absent from `firmware.elf` — and
therefore costing nothing.

**The page palette was a fourteen-row dial when this was written (2026-08-15/16)
— stale, confirmed against `crosspoint-simulator/CLAUDE.md` 2026-08-30.** It has
since grown to a **42-phosphor + 10-paper, 52-preset** registry, and then most
of it froze: the shipped page (India stock / Sanguine ink light, the owner's
four-gun dark mix) no longer reads from the preset store at all as of
2026-08-24, and the Settings.app row that once exposed it is gone. Nothing here
reaches device firmware either way — it is a simulator/iOS presentation choice,
and the device has no Settings.app to expose it. The presets, their measured
contrast and the phosphor research behind the CRT rows live in
`crosspoint-simulator/ios/README.md` and
`crosspoint-simulator/docs/crt-phosphor-presets.md`; the freeze itself is
`crosspoint-simulator/CLAUDE.md`'s "The color dials, and the one rule they all
share" table — read that file for current behavior, not this paragraph.

The trap that keeps recurring there, recorded here because it is a *fork*
discipline issue and not a palette one: **a preset persists as an integer**, so
rows append and never insert, and the test's "unknown preset" sentinel has to
stay ahead of the enum. It was walked four times (7 → 11 → 13 → 14) as of this
paragraph's writing and has been walked **ten** times as of 2026-08-30 (up to
56) — each time it caught the collision instead of shipping one.
