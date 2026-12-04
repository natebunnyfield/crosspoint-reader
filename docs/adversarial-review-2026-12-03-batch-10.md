# Adversarial review, campaign batch 10 (2026-12-03)

Range: `e8b22ced1..31e5cf1bc` on branch `campaign-b10`: the ruled ports of `51089beb2` (Cover + Transparent
sleep screen), `5d1142c18` (Black & White images) and `60d3c8bbd` (scaled sleep images, scaling half), and the
batch's seven ports of upstream commits 101-150 after `83f9cc058` (see `docs/fork-sync.md`, "Batch 10"). Plus
the simulator stubs, `crosspoint-simulator` `0d30c9bf..c13fd389`.

One read-only review agent, briefed on the code and the ten areas, not on the porter's conclusions; told to
try to disprove each finding before reporting, to give severities and to list what it checked clean. It did
not build or run tests (builds were running in the tree). Its first pass covered areas 1-3 only, so it was sent
back once, with targeted questions, for areas 4-10. The second pass still left four areas unreported. The
porter checked those four by hand, as recorded below. That is weaker than an independent read.

## Findings

No finding survived refutation. Raised and refuted by the reviewer:

- **Area 3, reported HIGH, REFUTED by the reviewer.** After a failed conversion, `renderCustomSleepBmp`
  draws the source file the converter has already read. `Bitmap::parseHeaders()` seeks to 0 first and
  returns `SeekStartFailed` if it cannot, and the caller returns false on any error, so no read from a stale
  offset reaches the screen.
- **Area 7, reported MEDIUM, REFUTED by the reviewer.** `&family == &families.front()` in `handleFontList`:
  `getFamilies()` returns `const std::vector<SdCardFontFamilyInfo>&` and the loop does not modify it, so the
  address comparison is valid. With no families the loop never runs, and the reply is
  `{"maxFamilies":N,"families":[]}`.
- Area 1: the `eraseUnderInGray` branches are mutually exclusive across BW, MSB and LSB; the `Bitmap`
  references held by `overlayCover`/`overlayGrayCover` live on the caller's stack for the whole draw.

## Checked and found CLEAN

By the reviewer:

- Area 1, Cover + Transparent (`1ef451c3b`): overlay pointers set and cleared within one call sequence.
- Area 2, Black & White images (`284ecfc41`): the picker offers only Display and Black & White;
  `normalizeRetiredSettings` folds stale values to Display; the enum is append-only; the next-page prerender
  returns early for image pages (`EpubReaderActivity.cpp`, `page->hasImages()`); `DirectPixelWriter` takes
  the flag in `init()`.
- Area 3, scaled sleep images (`48b4e832d`): the cache key covers path, size, modification date/time,
  screen size and crop mode; the `.tmp` + rename write; handle scoping.
- Area 4, captive portal (`c399a871e`): `apMode` is set before the middleware is registered;
  `isForeignHost` is false for `192.168.4.1:80`, `CrossPoint.LOCAL`, `""` and `[::1]`.
- Area 7, `/api/settings` (`f59bba7c4`): the stack-buffer path sends the measured length.

By the porter (the reviewer reported these areas as not reviewed):

- Area 5, ruby (`d93e1a7f8`): every divisor is at least 1. `groupWordCount` starts at 1 in
  `calculateRubyExtraStartOffset`, `m = lineBreakIdx - leaderIdx` is at least 1 because
  `leaderIdx < lineBreakIdx`, and `g.count` starts at 1 in `calculateWordWidths`. Host tests, including the
  ruby suites, pass.
- Area 6, minification (`b717a6f53`): every inline script without `src` goes through `minify_js` (and so
  through the hazard check); `src` scripts are kept verbatim; the node parse runs on the final HTML of every
  page. `test/build_html` pins this (it failed on the port at first, see below).
- Area 9, WebSocket and discovery (`8f48b9aa2`): `wsLastActivity` is written only when
  `num < WEBSOCKETS_SERVER_CLIENT_MAX`, so the simulator's client numbers up to 255 cannot overrun it.
  `openDiscoverySocket` returns early when a socket is already open, and `stop()` closes it. No reference to
  `udp` or `udpActive` remains.
- Area 10, Home cover polarity (`31e5cf1bc`): the snapshot is taken in the render that drew the cover, so it
  records that render's polarity.
- Area 8 (Spanish strings): five values, checked against english.yaml.

## Found by the gates, not the review

- `BuildHtmlTest` failed after the minify port. The test runs `scripts/build_html.py` from an empty
  directory, where the cwd-relative vendor import does not resolve, and its cases described the old
  comment-line stripper. Fixed in the follow-up commit (vendor path from `__file__` when set; cases rewritten
  for the rjsmin contract).

## Limits

Device behavior for every area is UNCONFIRMED: dithered images and the Cover + Transparent overlay on a panel,
the captive portal on a phone, ruby spacing, heap freed by the WebSocket and discovery changes (not
measured), and the Picco slide-switch polarity case.
