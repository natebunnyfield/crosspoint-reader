#pragma once

#include <Epub.h>
#include <Epub/FootnoteEntry.h>
#include <Epub/Section.h>
#include <GfxRenderer.h>
#include <HalMemory.h>

#include <atomic>
#include <optional>
#include <string>

#include "ReaderActivity.h"

class EpubReaderActivity final : public ReaderActivity {
  std::shared_ptr<Epub> epub;
  std::unique_ptr<Section> section = nullptr;
  int currentSpineIndex = 0;
  int nextPageNumber = 0;
  std::optional<uint16_t> pendingPageJump;
  // Set when navigating to a footnote href with a fragment (e.g. #note1).
  // Cleared on the next render after the new section loads and resolves it to a page.
  std::string pendingAnchor;
  // Paragraph the reader was on before a font/size change re-paginated the
  // chapter. Resolved back to a page against the NEW pagination, which is exact
  // where the proportional remap is only proportional. Consumed on use.
  std::optional<uint16_t> pendingParagraphAnchor;
  // Exact-word anchor captured alongside the paragraph one: the chapter-global
  // source byte position of the current page's first word (Section word LUT).
  // Tried FIRST in applyDeferredReposition — unlike the paragraph index it is
  // meaningful in chapters with no <p> elements, where the paragraph anchor
  // resolves every page to 0 and a reflow rewound to the chapter start.
  std::optional<uint32_t> pendingWordAnchor;
  // pagesUntilFullRefresh and forcedRefreshPending live in ReaderActivity. Image
  // pages use a dedicated double-FAST refresh path, so a manual refresh request
  // is retained there until renderContents can issue its clean base pass.
  int cachedSpineIndex = 0;
  int cachedChapterTotalPageCount = 0;
  // Signals that the next render should reposition within the newly loaded section
  // based on a cross-book percentage jump.
  bool pendingPercentJump = false;
  // Normalized 0.0-1.0 progress within the target spine item, computed from book percentage.
  float pendingSpineProgress = 0.0f;
  // Consecutive page-load failures. Each failure drops the section and rebuilds on the next render,
  // which recovers a transiently corrupt cache; capped so a persistently bad page can't spin forever.
  uint8_t pageLoadRetryCount = 0;
  static constexpr uint8_t MAX_PAGE_LOAD_RETRIES = 3;
  bool skipNextButtonCheck = false;  // Skip button processing for one frame after subactivity exit
  // One-shot latch for the side-button HOLD gesture (next/previous font family). Fires the
  // moment the hold crosses SKIP_HOLD_MS rather than on release, so the reflow starts while
  // the button is still down; cleared once both side buttons are up, so one hold produces
  // exactly one family step.
  bool sideHoldFired = false;
  // The release that ends such a hold must not also be read as a TAP (which would step the
  // font size on top of the family change the hold just made).
  bool suppressNextSideRelease = false;
  // Confirm-as-modifier chord: a line-spacing step has already acted during the Confirm hold
  // that is still in progress. Cleared as soon as Confirm is physically up.
  bool confirmModifierUsed = false;
  // The side button(s) currently down were consumed by a Confirm chord. Their release edges
  // must not also reach the font-size tap branch or ReaderUtils::detectPageTurn(), both of
  // which are release-triggered while longPressButtonBehavior != OFF — an unswallowed release
  // is a second action from one press. Distinct from suppressNextSideRelease, which is only
  // consulted inside the longPressButtonBehavior == FONT_SIZE_STEP block and so cannot cover
  // the page-turn path.
  bool sideChordConsumed = false;
  bool ignoreNextConfirmRelease = false;
  // Idle-time glyph prewarm: after a page settles, scan the LIKELY next page
  // (scan mode draws nothing) and load its missing glyphs from SD during idle,
  // so the next turn's in-render prewarm is a cache hit instead of ~100 ms of
  // SD reads on the page-turn critical path. One attempt per position.
  int idlePrewarmSpine = -1;
  int idlePrewarmPage = -1;
  unsigned long lastRenderCompleteMs = 0;
  // Tracks whether this book is currently removed from Recent Books by the
  // removeReadBooksFromRecents feature (set at End-of-Book, cleared if paged back in).
  bool recentsEntryRemoved = false;
  // Set when the reader is left at end-of-book and SETTINGS.moveFinishedToReadFolder is on.
  // Consumed in onExit() to relocate the finished book into /Read/.
  bool pendingReadFolderMove = false;

  // Footnote support
  std::vector<FootnoteEntry> currentPageFootnotes;
  struct SavedPosition {
    int spineIndex;
    int pageNumber;
  };
  static constexpr int MAX_FOOTNOTE_DEPTH = 3;
  SavedPosition savedPositions[MAX_FOOTNOTE_DEPTH] = {};
  int footnoteDepth = 0;

  // Viewport of the last render(), captured so loop()'s lazy partial-extension start
  // builds with IDENTICAL layout parameters to the pages already rendered (a mismatch
  // would paginate differently than the partial being extended). 0 = no render yet.
  uint16_t buildViewportWidth = 0;
  uint16_t buildViewportHeight = 0;
  // Set when the lazy extension start failed, so loop() doesn't retry (and log) every
  // tick; the blocking extension in render() remains the fallback past the watermark.
  bool partialRebuildStartFailed = false;

  // Last position persisted by render()'s saveProgress, used to skip redundant
  // writeAtomic calls on no-op re-renders.
  int lastSavedSpineIndex = -1;
  int lastSavedPage = -1;
  int lastSavedPageCount = -1;

  struct GrayPassTimes {
    unsigned long t0, tPrewarm, tBwRender, tDisplay;
  };
  void renderGrayOverlay(Page& page, int fontId, int orientedMarginLeft, int paintMarginTop, bool needsTextGrayscale,
                         bool needsAnyGrayscale, bool tiledGrayscale, bool overlapRefresh, const GrayPassTimes& times);
  bool runDeferredGrayPass();
  // Deferred anti-aliasing state (plan 2.2, docs/lag-reduction-plan-2026-11-07.md):
  // the page whose gray pass renderContents() skipped, and loop()'s request for it.
  bool grayDeferred = false;
  bool grayPassRequested = false;
  uint32_t grayDeferredGeneration = 0;
  // Bumped wherever a Section is created, so state keyed on "this section" cannot
  // be fooled by a new Section allocated at a freed one's address.
  uint32_t sectionGeneration = 0;
  // The next page's BW frame, drawn ahead while idle into PSRAM (plan 3.1;
  // boards with PSRAM only, i.e. the Picco -- the allocation fails elsewhere and
  // the feature is off). Valid for exactly the key below.
  uint8_t* prerenderBuf = nullptr;
  bool prerenderTried = false;  // allocation attempted (once per activity)
  bool prerenderValid = false;
  uint32_t prerenderGeneration = 0;
  int prerenderSpine = -1;
  int prerenderPage = -1;
  int prerenderFontId = -1;
  int prerenderMarginLeft = 0;
  int prerenderPaintTop = 0;
  // The paint geometry of the last renderContents, for drawing the next page ahead.
  int lastPaintMarginLeft = 0;
  int lastPaintTop = 0;
  bool lastPaintValid = false;
  void maybePrerenderNextPage();
#if GFX_GRAY_PAIR
  // Both antialiasing planes, back to back, in PSRAM (upstream d22703897; Picco
  // only). Allocated on the first gray pass and kept for this reader's
  // lifetime; never internal RAM. Null when PSRAM could not supply it, and the
  // gray pass then takes its internal-RAM tiers exactly as before.
  HalMemory::PsramBuffer grayPlanes;
  size_t grayPlaneCapacity = 0;  // bytes per plane
  bool grayPlanesFailLogged = false;
#endif
  void freePrerender();
  int grayDeferredSpine = -1;
  int grayDeferredPage = -1;
  int grayDeferredMarginLeft = 0;
  int grayDeferredPaintTop = 0;
  uint32_t grayDeferredFrameHash = 0;
  void renderContents(std::unique_ptr<Page> page, int orientedMarginTop, int orientedMarginRight,
                      int orientedMarginBottom, int orientedMarginLeft);
  // Pages laid out per incremental-build pump: on the render path (catching up to the page
  // being shown) and per loop() tick (background build of a large chapter). Kept small so a
  // background build chunk never noticeably delays input or a pending render.
  static constexpr int BUILD_PAGES_PER_CHUNK = 8;
  static constexpr int BACKGROUND_BUILD_PAGES_PER_TICK = 2;

  // MEMFIX-PORT: background-build heap floor; portable
  // Skip background build ticks below this free-heap floor. The parse path grows
  // word vectors of heap strings — throwing allocations that abort() on OOM under
  // -fno-exceptions (field crash: bad_alloc in ParsedText::addWord during a
  // background tick under heap pressure). The tick is deferrable work:
  // page-turn transients free up between turns and the build resumes; the render
  // path still builds the page it actually needs regardless of this floor.
  static constexpr size_t BACKGROUND_BUILD_MIN_FREE_HEAP = 32 * 1024;
  // Fragmentation floor for the same gate: a tick passed the free-heap floor at
  // 34.7 KB free but the largest block was ~11 KB, and a parse allocation inside the
  // tick aborted anyway. Free heap says how much memory exists; maxAlloc says whether
  // any single allocation can actually have it. 16 KB also keeps the advance-table
  // batch path (16 KB scratch) viable during builds.
  static constexpr size_t BACKGROUND_BUILD_MIN_MAX_ALLOC = 16 * 1024;
  // True while a section build is running, outside a spine whose background build
  // failed: a started build runs to the end of the chapter in idle passes, a
  // bounded step at a time (upstream f8936ba67; it used to stop five pages ahead). Reads `section`: call it under the render lock, or accept a
  // stale read where the caller says so (skipLoopDelay()). Heap admission is the
  // separate buildTickHeapGate().
  bool backgroundBuildWanted() const;
  // Debounced state of every button (see the .cpp).
  bool anyButtonPressed() const;
  // A background build failed in this spine. The error would likely recur, so from then on the
  // spine is built only as far as the reader goes; pages already built stay readable.
  int backgroundBuildFailedSpine = -1;
  // Gate for a background build tick: true when the heap can take parse allocations.
  // Updates buildHeapPaused as a side effect.
  bool buildTickHeapGate();
  // True while the background build is gated on the heap floors. Lets skipLoopDelay()
  // return the loop to normal delay/power-saving during the pause: isBuilding() stays
  // true the whole time, and without this the loop would spin at full CPU speed doing
  // no build work — indefinitely, if the build context itself keeps the heap low.
  bool buildHeapPaused = false;
  // Heap floor for optional render-adjacent work (idle prewarm). Page
  // deserialization (TextBlock word vectors/strings) and glyph caching allocate
  // through throwing paths that abort() on OOM; skip deferrable work below it.
  static constexpr size_t RENDER_MIN_FREE_HEAP = 24 * 1024;
  // Reopening a partial does NOT immediately restart its extension build (a whole-chapter
  // re-layout from page 0 -- minutes of background CPU + SD writes on a giant spine, wasted
  // when the reader never crosses the watermark that session). Instead loop() starts it once
  // the reader is within this many pages of the watermark: at ~30s per page read and ~100-300ms
  // per page rebuilt, this margin gives the rebuild ample runway to catch up (and finalize)
  // before the reader arrives.
  static constexpr int PARTIAL_REBUILD_START_MARGIN = 15;
  // The indexing popup is purely ELAPSED-TIME gated: it may not be drawn until the
  // blocking build has genuinely been running this long. A build that finishes sooner
  // never shows it at all, so a fast build cannot flash "Indexing" and vanish.
  //
  // This replaced a pair of predictive gates (spine bytes > 96 KB, page target > 20)
  // that drew the popup BEFORE the build started, from heuristics. When they guessed
  // slow and the build was fast -- a cached spine, or a partial already covering the
  // target -- the popup appeared and disappeared within a frame. Predicting duration is
  // the wrong tool; measuring it is exact and needs no thresholds kept in tune.
  //
  // The cost is deliberate: a genuinely slow build now shows the previous page for two
  // seconds before the popup appears, rather than announcing itself up front.
  static constexpr unsigned long BUILD_POPUP_DELAY_MS = 2000;
  // True only during onEnter's blocking build-to-target phase, until the popup has been
  // drawn. Gates showBuildPopup() so the parser's popup callback (which persists into
  // background buildSomeMore chunks) can never draw over a displayed page.
  bool buildPopupPending = false;
  // millis() when the current blocking build-to-target began; 0 when none runs.
  // showBuildPopup() measures against this, so every path that could draw the popup --
  // the parser's image-probe callback included -- obeys the same delay.
  unsigned long buildStartMs = 0;
  // Draw the indexing popup mid-build (parser image-probe callback and deadline backstop).
  void showBuildPopup();
  // Remap the cached relative reading position once the section's real page count is known
  // (used after a settings change re-paginates a chapter). Returns true if currentPage moved.
  // No-op while the section is still building or when the pagination is unchanged (plain resume).
  bool applyDeferredReposition();
  // The saved resume/reflow anchor is only valid until it has established the
  // initial landing page. Later user navigation (a page turn, a chapter pick,
  // a footnote jump or return) must never be overwritten when a background
  // build completes, so each of those disarms it here. Caller holds the
  // RenderLock. Clears the word and paragraph anchors with the page count:
  // this fork's reposition is three-stage, not upstream's one offset.
  void clearDeferredReposition();
  bool saveProgress(int spineIndex, int currentPage, int pageCount);
  // Jump to a percentage of the book (0-100), mapping it to spine and page.
  // Opens the reader menu for the current position (short-press Confirm)
  // Step the reader font size one slot (delta -1 / +1) from a long-press of the page-turn
  // buttons, preserving the reading position across the re-pagination. A step that would
  // leave the ramp only raises the popup. Took over the setting index the retired
  // ORIENTATION_CHANGE branch used.
  void stepReaderFontSize(int delta);
  // Next / previous font family, cycling at both ends. Mirrors the ordering
  // FontSelectionActivity lists: the installed SD families, or the built-in Noto faces when
  // no SD fonts are present.
  void cycleReaderFontFamily(int delta);
  // Step SETTINGS.lineSpacing one slot (delta -1 tighter / +1 wider) from the Confirm-held +
  // side-button-tap chord, preserving the reading position across the re-pagination exactly as
  // stepReaderFontSize does. Clamps at the ramp's ends (0% / +75%); a step that would leave the
  // ramp does nothing at all (no settings write, no refresh).
  void stepReaderLineSpacing(int delta);
  void openChapterSelection();
  // TOC entry for the page being read; call under the render lock.
  int currentTocIndex() const;
  // Whole-book Find from the current page: releases the section, pushes
  // EpubReaderFindActivity, and on a hit jumps to its page.
  void startFind(const std::string& query);
  // True from the moment startFind releases the section until the Find
  // activity's result arrives. render() must not rebuild the section in that
  // window: a render already queued can win the lock before the push lands,
  // and would start a build on the same spine Find is about to lay out -- two
  // writers on one section .part file.
  bool findInFlight = false;
  // A page turn from input is QUEUED, not applied: loop() runs on the main
  // task, and the render task resets `section` on its failure paths (a build
  // that fails, a page that will not load), so dereferencing it from loop()
  // raced a reset into a null dereference (fork survey #23, ForkDrift
  // 3a9c9c5667). Taking the render lock instead would block input for a whole
  // render. pageTurn() adds to queuedTurns and asks for a render; renderBook()
  // applies them, under the lock it already holds, via stepPageLocked().
  bool pageTurn(bool isForwardTurn) override;
  std::atomic<int> queuedTurns{0};
  void applyQueuedTurnsLocked();
  void stepPageLocked(bool isForwardTurn);

  // Footnote navigation
  void navigateToHref(const std::string& href, bool savePosition = false);
  void restoreSavedPosition();

 public:
  explicit EpubReaderActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, std::string bookPath,
                              bool allowFastInitialRefresh)
      : ReaderActivity("EpubReader", renderer, mappedInput, std::move(bookPath), allowFastInitialRefresh) {}
  void onExit() override;
  void loop() override;
  void render(RenderLock&& lock) override;
  // Full CPU speed + fast loop ticks while a section build runs: at the low-power
  // frequency a giant chapter's background rebuild stretches from ~40s to many
  // minutes, so the reader exits before it can finalize and the next open restarts
  // it from page 0. Reverts to normal power behavior the moment the build finishes,
  // and while the build is heap-paused (no work is happening, so spinning at full
  // speed would only burn battery; the paused gate still retries every loop pass).
  // Gated on backgroundBuildWanted(), the same test the background tick in loop() uses,
  // so the loop spins only while a tick will actually run this pass. A started build now
  // runs to the end of the chapter, so idle light-sleep waits for that (upstream f8936ba67). Read unlocked like the other power heuristics
  // (setPowerSaving/lightSleep): a stale read costs at most one loop pass either way.
  bool skipLoopDelay() override { return !buildHeapPaused && backgroundBuildWanted(); }

 protected:
  // Opens the EPUB (the indexing popup and the framebuffer loan on a first open)
  // and restores the reading position. See the definition.
  bool loadBook() override;
  std::string getBookTitle() const override { return epub ? epub->getTitle() : ""; }
  std::string getBookAuthor() const override { return epub ? epub->getAuthor() : ""; }
  std::string getBookThumbBmpPath() const override { return epub ? epub->getThumbBmpPath() : ""; }
  bool isAtEndOfBook() const override {
    return epub && currentSpineIndex > 0 && currentSpineIndex >= epub->getSpineItemsCount();
  }
  void renderBook(RenderLock&& lock) override;
};
