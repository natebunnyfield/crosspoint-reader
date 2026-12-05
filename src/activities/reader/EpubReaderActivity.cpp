#include "EpubReaderActivity.h"

#include <Epub/BookNotes.h>
#include <Epub/Page.h>
#include <Epub/blocks/TextBlock.h>
#include <FontCacheManager.h>
#include <FsHelpers.h>
#include <GfxRenderer.h>
#include <HalGPIO.h>
#include <HalMemory.h>
#if FREEINK_DEVICE_PICCO && !defined(SIMULATOR)
#include "util/BuildHeapGate.h"
#endif
#if FREEINK_DEVICE_PICCO
#include "components/PiccoInput.h"
#endif
#ifndef SIMULATOR
#include <esp_heap_caps.h>  // PSRAM for the next-page prerender
#endif
#include <HalStorage.h>
#include <I18n.h>
#include <Logging.h>
#include <Memory.h>
#include <esp_system.h>

#include <algorithm>
#include <functional>
#include <iterator>
#include <limits>
#include <optional>

#include "CrossPointSettings.h"
#include "CrossPointState.h"
#include "EpubReaderChapterSelectionActivity.h"
#include "EpubReaderFindActivity.h"
#include "EpubReaderFootnotesActivity.h"
#include "EpubReaderUtils.h"
#include "FindMatcher.h"
#include "FontActivation.h"
#include "MappedInputManager.h"
#include "PageTextCapture.h"
#include "PageTextMetrics.h"
#include "ReadAloudCapture.h"
#include "ReaderFontSizes.h"
#include "ReaderUtils.h"
#include "ReadingFontList.h"
#include "RecentBooksStore.h"
#include "SdCardFontSystem.h"
#include "components/UITheme.h"
#include "fontIds.h"

namespace {
// pagesPerRefresh now comes from SETTINGS.getRefreshFrequency()
// pages per minute, first item is 1 to prevent division by zero if accessed

// SD card folder finished books are moved into. Single source of truth for the path.
// constexpr ⇒ lives in flash .rodata, no DRAM cost.
constexpr char READ_FOLDER[] = "/read";

// True if path is inside READ_FOLDER (starts with "<READ_FOLDER>/"). Non-allocating so
// it is cheap to call from loop(), and avoids reintroducing a separate "/Read/" literal.
bool isInReadFolder(const std::string& path) {
  constexpr size_t n = sizeof(READ_FOLDER) - 1;  // length of "/Read" (excludes NUL)
  return path.size() > n && path.compare(0, n, READ_FOLDER) == 0 && path[n] == '/';
}

// Pick a non-colliding destination path inside /Read/ for a finished book.
// Mirrors the suffixing scheme used elsewhere: "name.epub" -> "name (2).epub", etc.
std::string buildReadFolderDestination(const std::string& srcPath) {
  const size_t lastSlash = srcPath.rfind('/');
  const std::string filename = (lastSlash != std::string::npos) ? srcPath.substr(lastSlash + 1) : srcPath;

  Storage.mkdir(READ_FOLDER);
  std::string dstPath = std::string(READ_FOLDER) + "/" + filename;
  if (!Storage.exists(dstPath.c_str())) {
    return dstPath;
  }

  const size_t dotPos = filename.rfind('.');
  const std::string base = (dotPos != std::string::npos) ? filename.substr(0, dotPos) : filename;
  const std::string ext = (dotPos != std::string::npos) ? filename.substr(dotPos) : "";
  int suffix = 2;
  do {
    dstPath = std::string(READ_FOLDER) + "/" + base + " (" + std::to_string(suffix) + ")" + ext;
    suffix++;
  } while (Storage.exists(dstPath.c_str()) && suffix < 100);
  return dstPath;
}

// Relocate a finished book and its cache dir into /read/, keep it in recents by
// repointing its entry to the new path, and repoint the resume pointer too.
// On rename failure: LOG_ERR and leave everything in place (no UI alert subsystem here).
void moveFinishedBookToReadFolder(const std::string& srcPath, const std::string& dstPath,
                                  const std::string& oldCachePath) {
  LOG_INF("ERS", "Moving finished epub: %s -> %s", srcPath.c_str(), dstPath.c_str());
  if (!Storage.rename(srcPath.c_str(), dstPath.c_str())) {
    LOG_ERR("ERS", "Failed to move finished book to '/Read' folder");
    return;
  }

  // Cache dir is keyed by hash of the epub path (see Epub ctor), so it must be re-keyed.
  const std::string newCachePath = "/.crosspoint/epub_" + std::to_string(std::hash<std::string>{}(dstPath));
  if (!oldCachePath.empty() && Storage.exists(oldCachePath.c_str())) {
    if (!Storage.rename(oldCachePath.c_str(), newCachePath.c_str())) {
      LOG_ERR("ERS", "Failed to rename cache dir %s -> %s (non-fatal)", oldCachePath.c_str(), newCachePath.c_str());
    }
  }

  // Keep the book in recents (crossink behavior): repoint the entry to its new
  // location instead of dropping it. updatePath persists on success.
  RECENT_BOOKS.updatePath(srcPath, dstPath, oldCachePath, newCachePath);
  if (APP_STATE.openEpubPath == srcPath) {
    APP_STATE.openEpubPath = dstPath;
    APP_STATE.saveToFile();
  }
}

// The last whole-book Find hit, RAM only: enough to make the next Find with the
// same query start AFTER it when the reader is still on its page. Survives
// leaving and reopening the book within a session, not a reboot.
struct LastFindHit {
  std::string bookPath;
  std::string query;
  int spine = -1;
  uint16_t page = 0;
  int32_t offset = findtext::kPageStart;
};
LastFindHit lastFindHit;

}  // namespace

bool EpubReaderActivity::loadBook() {
  // The open that ReaderActivity's launcher used to do before handing over an
  // Epub (a757b9d10 moved it here).
  auto loaded = makeUniqueNoThrow<Epub>(bookPath, "/.crosspoint");
  if (!loaded) {
    LOG_ERR("READER", "Failed to allocate EPUB object");
    return false;
  }
  // First open: building the spine/TOC index (book.bin) takes a couple of seconds. Show the
  // indexing popup so it isn't a silent wait on the home screen. The cachePath/hash is known at
  // construction, so this check is valid before load(); a cached open loads in a blink -> no popup.
  const bool uncached = !Storage.exists((loaded->getCachePath() + "/book.bin").c_str());
  if (uncached) {
    // The popup replaces the restored Quick Resume frame, so the reader must clean it.
    disableFastInitialRefresh();
    GUI.drawPopup(renderer, tr(STR_INDEXING));
  }
  bool ok;
  {
    // Lend the framebuffer's 48 KB to the container parse (expat + spine/TOC
    // build). The popup just displayed stays on the panel; the first render
    // redraws the full screen anyway.
    std::optional<GfxRenderer::FrameBufferLoan> loan;
    if (uncached) loan.emplace(renderer);
    ok = loaded->load(true, SETTINGS.embeddedStyle == 0);
  }
  if (!ok) {
    LOG_ERR("READER", "Failed to load epub");
    return false;
  }
  epub = std::move(loaded);

  ImageBlock::clearRenderFailures();
  // Lazy image extraction: section builds only header-probe images, so the first
  // render of an image page pulls the file out of the EPUB through this hook.
  ImageBlock::setExtractor(epub.get(), [](void* ctx, const char* src, const char* dest) {
    return static_cast<Epub*>(ctx)->extractItemToFile(src, dest);
  });

  // Configure screen orientation based on settings
  // NOTE: This affects layout math and must be applied before any render calls.

  epub->setupCacheDir();

  bool progressLoaded = false;
  HalFile f;
  if (Storage.openFileForRead("ERS", epub->getCachePath() + "/progress.bin", f)) {
    uint8_t data[12];
    int dataSize = f.read(data, 12);
    if (dataSize == 4 || dataSize == 6 || dataSize == 8 || dataSize == 12) {
      progressLoaded = true;
      currentSpineIndex = data[0] + (data[1] << 8);
      nextPageNumber = data[2] + (data[3] << 8);
      if (nextPageNumber == UINT16_MAX) {
        // UINT16_MAX is an in-memory navigation sentinel for "open previous
        // chapter on its last page". It should never be treated as persisted
        // resume state after sleep or reopen.
        LOG_DBG("ERS", "Ignoring stale last-page sentinel from progress cache");
        nextPageNumber = 0;
      }
      cachedSpineIndex = currentSpineIndex;
      LOG_DBG("ERS", "Loaded cache: %d, %d", currentSpineIndex, nextPageNumber);
    }
    if (dataSize >= 6) {
      cachedChapterTotalPageCount = data[4] + (data[5] << 8);
    }
    if (dataSize >= 8) {
      // Re-arms the exact reposition across an activity teardown, which is what
      // the Reader Font screen's family and size controls go through.
      pendingParagraphAnchor = static_cast<uint16_t>(data[6] + (data[7] << 8));
    }
    if (dataSize == 12) {
      pendingWordAnchor = static_cast<uint32_t>(data[8]) | (static_cast<uint32_t>(data[9]) << 8) |
                          (static_cast<uint32_t>(data[10]) << 16) | (static_cast<uint32_t>(data[11]) << 24);
    }
  }
  // Only a book with no saved position starts at the text reference; a reader
  // who paged back into spine 0 stays there.
  if (!progressLoaded && currentSpineIndex == 0) {
    int textSpineIndex = epub->getSpineIndexForTextReference();
    if (textSpineIndex != 0) {
      currentSpineIndex = textSpineIndex;
      LOG_DBG("ERS", "Opened for first time, navigating to text reference at index %d", textSpineIndex);
    }
  }

  // ReaderActivity::onEnter() records the book as last opened and in Recent
  // Books, then requests the first update.
  return true;
}

void EpubReaderActivity::onExit() {
  ReaderActivity::onExit();
  freePrerender();

  // "No page": tells a read-aloud consumer to stop speech. Inline no-op on
  // device.
  gpio.publishReadAloudPage(nullptr, 0, nullptr, 0);
  // ...and no turned page either, so a host in landscape snaps back.
  gpio.publishTurnedPage(false);

  // The extractor holds a raw pointer to this activity's epub; drop it before
  // the activity (and the shared_ptr) goes away.
  ImageBlock::setExtractor(nullptr, nullptr);

  // Leaving mid-footnote loses the in-RAM return stack on deep sleep; persist the
  // pre-footnote position so the book reopens at the link origin, not the footnote.
  if (footnoteDepth > 0 && epub) {
    const SavedPosition& origin = savedPositions[0];
    saveProgress(origin.spineIndex, origin.pageNumber, 0);
  }

  section.reset();
  if (pendingReadFolderMove && epub) {
    const std::string srcPath = epub->getPath();
    const std::string oldCachePath = epub->getCachePath();
    const std::string dstPath = buildReadFolderDestination(srcPath);
    epub.reset();  // release the Epub (and any open handles) before renaming on the SD card
    moveFinishedBookToReadFolder(srcPath, dstPath, oldCachePath);
  } else {
    epub.reset();
  }
}

// A started build runs to the end of the chapter, one bounded step per idle loop pass, so the
// parser and its page LUT are freed soon instead of staying resident for the whole chapter
// (upstream f8936ba67). Not in a spine whose background build failed.
bool EpubReaderActivity::backgroundBuildWanted() const {
  return section && section->isBuilding() && currentSpineIndex != backgroundBuildFailedSpine;
}

// Debounced state of every button. Covers the frame between a raw release and its debounced
// release edge, which would otherwise run a build step before the turn (upstream f8936ba67).
bool EpubReaderActivity::anyButtonPressed() const {
  using Button = MappedInputManager::Button;
  for (const Button button :
       {Button::Back, Button::Confirm, Button::Left, Button::Right, Button::Up, Button::Down, Button::Power}) {
    if (mappedInput.isPressed(button)) return true;
  }
  return false;
}

bool EpubReaderActivity::buildTickHeapGate() {
#if FREEINK_DEVICE_PICCO && !defined(SIMULATOR)
  // On-chip (internal) RAM only, not PSRAM (owner ruling 2026-12-04): the build
  // pauses when internal RAM is low, as it does on the X4. util/BuildHeapGate.h.
  constexpr uint32_t caps = buildheapgate::capsFor(true);
  const size_t freeHeap = heap_caps_get_free_size(caps);
  const size_t maxBlock = heap_caps_get_largest_free_block(caps);
#else
  // Boards without PSRAM (upstream a71161f31): the default heap, which there is
  // internal RAM. The simulator reads its modelled heap.
  const auto heap = HalMemory::getDefaultHeap();
  const size_t freeHeap = heap.freeBytes;
  const size_t maxBlock = heap.largestBlockBytes;
#endif
  // Below the floors: just wait. The tick is deferrable — page-turn transients
  // free up between turns and the tick retries every loop pass. Track the
  // paused state so skipLoopDelay() stops pinning the CPU at full speed while
  // no build work is actually happening (the gate can stay closed for a long
  // stretch if the retained build context itself holds the heap down).
  const bool paused = freeHeap < BACKGROUND_BUILD_MIN_FREE_HEAP || maxBlock < BACKGROUND_BUILD_MIN_MAX_ALLOC;
  if (paused && !buildHeapPaused) {
    LOG_DBG("ERS", "Background build paused: heap free=%u largest=%u", static_cast<unsigned>(freeHeap),
            static_cast<unsigned>(maxBlock));
  }
  buildHeapPaused = paused;
  return !buildHeapPaused;
}

void EpubReaderActivity::showBuildPopup() {
  // Mid-build indexing popup: only during onEnter's blocking build-to-target phase
  // (buildPopupPending), at most once, and only when the framebuffer isn't on loan.
  // If it fires while the loan is active (e.g. the parser's size-based call during
  // startBuild), pending stays set and the deadline check retries after the loan.
  if (!buildPopupPending || !renderer.hasFrameBuffer()) return;
  // Enforced here rather than at the call sites so the parser's image-probe callback
  // obeys it too: that fires early in a build which may still finish inside the delay,
  // one of the ways a fast build used to flash the popup.
  if (buildStartMs == 0 || millis() - buildStartMs < BUILD_POPUP_DELAY_MS) return;
  // The popup is upright, drawn over whatever page is up: a turned one would
  // present it sideways in the host's landscape (review 2026-10-04, finding 2).
  gpio.publishTurnedPage(false);
  GUI.drawPopup(renderer, tr(STR_INDEXING));
  // HALF-clear the popup when the page replaces it, else "INDEXING" ghosts.
  pagesUntilFullRefresh = 1;
  buildPopupPending = false;
}

// The idle work below (glyph prewarm, next-page prerender) runs on the loop
// task, and while it runs nothing polls input. On the Picco that includes the
// touch panel: a tap landing inside it is seen as its first point and then a
// lift, and the gesture benchmark puts every loss left after its pass 2 on
// such stalls (docs/picco-gestures-2026-11-07.md, pass 4). So that work waits
// while a finger is on the glass and for CONTACT_FAST_POLL_MS after the last
// report. The section build is NOT held back: deferring it could run the
// reader into the end of the laid-out pages, a far bigger stall.
static bool touchActiveNow() {
#if FREEINK_DEVICE_PICCO
  return piccoinput::pollFast(gpio.isTouchContactDown(), millis(), gpio.lastTouchReportMs());
#else
  return false;
#endif
}

void EpubReaderActivity::loop() {
  if (!epub) {
    // Should never happen
    finish();
    return;
  }

  rememberBookOnceRendered();

  // Idle glyph prewarm for the likely next page (currentPage + 1). The scan
  // pass draws nothing (FCM scan mode suppresses pixels), so the displayed
  // framebuffer is untouched; endScanAndPrewarm loads only glyphs not already
  // cached. Debounced past rapid page-flipping, one attempt per position, and
  // deferred while a render owns the CPU or the heap is at the render floor.
  // Cross-chapter prewarm is deliberately out of scope (next spine's section
  // isn't loaded).
  //
  // It runs during a build too. It used to require !isBuilding(), but a first
  // read builds each chapter lazily a few pages ahead of the reader, so the
  // section counts as building until the reader nears its end: measured, the
  // prewarm ran on 6 of 40 turns, and with an SD-card font every other turn
  // loaded its glyphs from the card on the critical path
  // (docs/lag-reduction-plan-2026-11-07.md, F4). loadPage() serves a page the
  // build has already laid out (loadPageDuringBuild) and returns null past it;
  // the attempt is only latched once the page exists, so a page the build has
  // not reached yet is retried on a later tick.
  constexpr unsigned long IDLE_PREWARM_DEBOUNCE_MS = 400;
  // !grayDeferred: prewarming page N+1 rebuilds the SD fonts' per-page kern
  // tables for N+1's characters, and a deferred gray pass of page N drawn after
  // that kerned with the wrong table -- gray glyphs a few px off the BW ones
  // (P0/P1 sweep 2026-11-07, kern(T,o) -57 -> 0 reproduced on the host).
  // touchActiveNow() is constant false off the Picco, which cppcheck (analyzing
  // the X4 env) reports as an always-true condition; it is board-dependent.
  // `section` is read only under the lock: the render task resets it on its
  // failure paths, so an unlocked look at it from here can race a reset (fork
  // survey #23). The lock is TRIED, never waited for (survey #11): a render in
  // flight means this tick simply skips the idle work. Scoped to this block --
  // the mutex is not recursive and maybePrerenderNextPage() takes its own.
  {
    RenderLock idleLock(RenderLock::Mode::Try);
    // cppcheck-suppress knownConditionTrueFalse
    if (idleLock.ownsLock() && section && !grayDeferred && renderer.hasFrameBuffer() && !touchActiveNow() &&
        lastRenderCompleteMs != 0 && millis() - lastRenderCompleteMs > IDLE_PREWARM_DEBOUNCE_MS &&
        ESP.getFreeHeap() > RENDER_MIN_FREE_HEAP && ESP.getMaxAllocHeap() > BACKGROUND_BUILD_MIN_MAX_ALLOC &&
        (section->currentPage + 1 < static_cast<int>(section->pageCount) || !section->isBuilding()) &&
        (idlePrewarmSpine != currentSpineIndex || idlePrewarmPage != section->currentPage)) {
      // The page table must not change under the scan: idleLock is held.
      const int nextPage = section->currentPage + 1;
      const bool nextLaidOut = nextPage < static_cast<int>(section->pageCount);
      const bool lastPage = !section->isBuilding() && !nextLaidOut;
      if (nextLaidOut || lastPage) {
        idlePrewarmSpine = currentSpineIndex;
        idlePrewarmPage = section->currentPage;
        if (nextLaidOut) {
          if (const auto p = section->loadPage(nextPage)) {
            if (auto* fcm = renderer.getFontCacheManager()) {
              const auto t0 = millis();
              auto scope = fcm->createPrewarmScope();
              p->render(renderer, SETTINGS.getReaderFontId(), 0, 0);  // scan only, no pixels
              scope.endScanAndPrewarm();
              LOG_DBG("ERS", "Idle prewarm: page %d in %lums", nextPage, millis() - t0);
            }
          }
        }
      }
    }
  }

  maybePrerenderNextPage();

  // Deferred anti-aliasing (plan 2.2): once the page has rested with no input,
  // ask the render task for the gray pass renderContents() skipped. A press in
  // the meantime turns the page instead and the pass is dropped -- that is the
  // point: flipping costs one waveform per page.
  constexpr unsigned long GRAY_DEFER_MS = 600;
  if (grayDeferred && !grayPassRequested && lastRenderCompleteMs != 0 &&
      millis() - lastRenderCompleteMs >= GRAY_DEFER_MS && !mappedInput.wasAnyPressed() &&
      !mappedInput.wasAnyReleased()) {
    grayPassRequested = true;
    requestUpdate();
  }

  // Lazily resume a partial's extension build once the reader nears its watermark. Far from
  // it the rebuild is all cost (whole-chapter re-layout from page 0) and no benefit this
  // session, so reopening a partial deliberately does NOT start it (see the deferral in
  // render()); crossing this margin is the signal that the reader will actually need pages
  // past the watermark soon. Uses the last render's viewport so pagination matches the
  // partial being extended.
  {
    RenderLock lock(RenderLock::Mode::Try);
    if (lock.ownsLock() && section && !section->isBuilding() && section->isPartial() && buildViewportWidth > 0 &&
        !partialRebuildStartFailed &&
        section->currentPage + PARTIAL_REBUILD_START_MARGIN >= static_cast<int>(section->pageCount)) {
      // Reuse the last render's viewport so the extension paginates identically to the partial.
      const ReaderRenderSpec buildSpec = SETTINGS.readerRenderSpec(buildViewportWidth, buildViewportHeight);
      if (!section->startBuild(buildSpec)) {
        // Not fatal: the partial keeps serving its pages; crossing the watermark falls back to
        // the blocking extension in render(). Don't retry every tick.
        partialRebuildStartFailed = true;
        LOG_ERR("ERS", "Failed to start deferred partial extension build");
      } else {
        LOG_DBG("ERS", "Reader near partial watermark (%d/%d), resuming extension build", section->currentPage,
                section->pageCount);
      }
    }
  }

  // Drive any in-progress incremental section build forward, off the page-turn critical path:
  // a bounded step (BACKGROUND_BUILD_PAGES_PER_TICK) per loop pass, until the chapter is built
  // and the parser freed (upstream f8936ba67). Skip while the render mutex is busy so we never
  // delay a pending render; re-check isBuilding() under the lock since render() may have just
  // finished it.
  {
    // Checked entirely under the lock: render() may finalize the build at any
    // moment, and buildSomeMore() on a finished build would fail and wrongly reset
    // the section; the heap gate is read under it for the same reason.
    // A button down or a turn queued: the next frames act on it first, and a tick
    // already running stops at its next parse step (survey #12).
    RenderLock lock(RenderLock::Mode::Try);
    if (lock.ownsLock() && backgroundBuildWanted() && queuedTurns.load() == 0 && !gpio.isButtonContactClosed() &&
        !anyButtonPressed() && buildTickHeapGate()) {
      // A build step can lend the framebuffer (image probes), which hands it back white while the
      // panel still shows the page; redraw so nothing is later painted over the blank buffer.
      const uint32_t loansBefore = renderer.frameBufferLoanCount();
      const bool built =
          section->buildSomeMore(BACKGROUND_BUILD_PAGES_PER_TICK, [] { return gpio.isButtonContactClosed(); });
      if (renderer.frameBufferLoanCount() != loansBefore) {
        requestUpdate();
      }
      if (!built) {
        LOG_ERR("ERS", "Background section build failed");
        // The error would likely recur: from now on this spine is built only as far as the
        // reader goes, and the pages already built stay readable.
        backgroundBuildFailedSpine = currentSpineIndex;
        nextPageNumber = section->currentPage;
        section.reset();
        requestUpdate();
      } else if (section->isBuildComplete() && applyDeferredReposition()) {
        // The chapter re-paginated since the saved progress (settings changed): we now know the
        // real page count, so re-render at the remapped page. No-op for an unchanged resume.
        requestUpdate();
      }
    }
  }

  // Second chance at the deferred remap.
  //
  // The only other call is inside the background-build tick above, which only
  // sees completion when the tick itself finishes the build. When the render
  // path finishes it instead (a synchronous build to the page being shown), the
  // tick never observes isBuildComplete() and the remap would never fire: the
  // user would land on the old page NUMBER after a font/size change instead of
  // the proportionally equivalent page. (Before upstream f8936ba67 the tick also
  // stopped five pages ahead, which made that the usual case.)
  //
  // applyDeferredReposition() self-disarms (sets cachedChapterTotalPageCount = 0)
  // and no-ops when pagination is unchanged, so this cannot double-apply or
  // disturb a plain resume. Takes the lock because it mutates
  // section->currentPage, which the render task reads.
  {
    RenderLock lock(RenderLock::Mode::Try);
    if (lock.ownsLock() && section && !section->isBuilding() && cachedChapterTotalPageCount != 0 &&
        applyDeferredReposition()) {
      requestUpdate();
    }
  }

  // End-of-Book screen reached (currentSpineIndex == spine count) means the book is
  // finished. Two independent finished-book features key off this same condition.
  const bool atEndOfBook = currentSpineIndex > 0 && currentSpineIndex >= epub->getSpineItemsCount();

  // Drop this book from the Recent Books list; if the reader then pages back into the book,
  // re-add it. So removal only sticks if the reader leaves while still on the End-of-Book
  // screen. Acts only on the transition (guarded by recentsEntryRemoved) — no per-frame writes.
  if (SETTINGS.removeReadBooksFromRecents) {
    if (atEndOfBook && !recentsEntryRemoved) {
      // Only treat the book as "removed by us" if it was actually in the list, so the
      // re-add branch below doesn't insert a book the feature never removed.
      recentsEntryRemoved = RECENT_BOOKS.removeByPath(epub->getPath());
    } else if (!atEndOfBook && recentsEntryRemoved) {
      // Re-add (goes to front of the list via addBook — accepted ordering side effect).
      RECENT_BOOKS.addBook(epub->getPath(), epub->getTitle(), epub->getAuthor(), epub->getThumbBmpPath());
      recentsEntryRemoved = false;
    }
  }

  // Arm the move here so ANY exit path (Back, Home, file browser) relocates the book into
  // /Read/ in onExit(); paging back off the end screen disarms it (book not actually
  // finished). If removeReadBooksFromRecents also fired, RecentBooksStore::updatePath in the
  // move path becomes a safe no-op since the entry was already removed.
  if (atEndOfBook) {
    pendingReadFolderMove = SETTINGS.moveFinishedToReadFolder && !isInReadFolder(epub->getPath());
  } else {
    pendingReadFolderMove = false;
  }

  // Host shake -> step the reading font family (owner 2026-08-22: "change
  // reader font on shake in zen mode"). SIGNED since 2026-08-29: the host can
  // ask for the PREVIOUS family too, which is an assignable gesture action on
  // iOS. The sign is passed straight to cycleReaderFontFamily, which has always
  // taken a delta -- the held side button calls it with -1 at :601. A host-capability channel like the keyboard
  // one: on device consumeFontFamilyStep() is an inline constant-zero no-op
  // (lib/hal/HalGPIO.h) and this branch folds away; the simulator implements
  // it for real (iOS shake while zen is on, SHAKE in a desktop input script).
  // Polled here and nowhere else — the reader is the one place a family step
  // means something — and routed through the SAME cycle the held side button
  // uses, so persistence, position preservation and repagination are that
  // path's, not a second copy. On the device HAL the stub returns a constant
  // 0, so cppcheck reads the condition as always false; the simulator's HAL
  // is where it is live (B-041, the readAloudCaptureWanted precedent).
  // cppcheck-suppress knownConditionTrueFalse
  if (const int step = gpio.consumeFontFamilyStep(); step != 0) {
    LOG_DBG("ERS", "Host font-family step (%s)", step < 0 ? "previous" : "next");
    cycleReaderFontFamily(step);
    return;
  }

  const auto touch =
      ReaderUtils::detectTouchPageTurn(renderer, mappedInput, ReaderUtils::isRtlBookLanguage(epub->getLanguage()));

  // ---- CONFIRM AS A MODIFIER KEY (Confirm held + side button tap = line spacing) ----
  //
  // Read here, ahead of every Confirm and side-button handler below, because a chord must
  // produce exactly ONE action. Three of the reader's existing gestures overlap it and are
  // gated off in three different places:
  //   1. chapter select on Confirm RELEASE — suppressed through the existing
  //      ignoreNextConfirmRelease latch, set where the chord acts;
  //   3. the side button's own gestures — font SIZE on tap, font FAMILY on hold, and the page
  //      turn from detectPageTurn() — all skipped by the chord block further down, for the
  //      press AND for the release that ends it.
  //
  // Cross-group chord, so the hardware really can see it: freeink-sdk
  // InputManager::getState() reads the FRONT group (BACK/CONFIRM/LEFT/RIGHT) off ADC pin 1 as
  // `state |= (1 << button1)` and UP/DOWN off a SECOND ADC as `state |= (1 << (button2 + 4))`
  // (InputManager.cpp:133-145). Two buttons in the SAME resistor ladder collapse to one
  // voltage and one index, which is why the modifier must be a FRONT button paired with a
  // SIDE button and not, say, Confirm + front Left.
  //
  // Nothing in the chord may be timed with getHeldTime(): applyStateChange() stamps
  // buttonPressStart only when `pressedEvents > 0 && currentState == 0`
  // (InputManager.cpp:242-248), i.e. once per whole chord, and never restamps per button. So
  // during a chord getHeldTime() reports the time since CONFIRM went down. Measured in the
  // simulator before this gate existed: Confirm down at t=12.0s, a 300ms side tap at t=13.0s
  // reported held=1000 on the very frame the side button went down — already past
  // SKIP_HOLD_MS, so the family-hold branch fired and changed the font family (observed:
  // sdFontFamilyName InknutAntiqua62 -> LibreCaslonText) while the Confirm release then also
  // opened the menu. The modifier is therefore read as isPressed() STATE and the trigger as a
  // press EDGE.
  const bool confirmModifierDown = mappedInput.isPressed(MappedInputManager::Button::Confirm);
  const auto sideHeldNow = ReaderUtils::detectHeldSideDirection(mappedInput);
  if (!confirmModifierDown) {
    confirmModifierUsed = false;  // hold is over: re-arm for the next chord
  }

  // Chapter select on short-press Confirm or a downward swipe from the top edge. There is no
  // reader menu — jumping to a chapter is the one thing Confirm does.
  // On the end-of-book screen Confirm goes home instead.
  //
  // A long-press that fired a bound function (KOReader sync) sets ignoreNextConfirmRelease so
  // the release ending the hold does not also open chapter select; so does a line-spacing chord.
  if (mappedInput.wasReleased(MappedInputManager::Button::Confirm) || ReaderUtils::isTouchMenuGesture(mappedInput)) {
    if (ignoreNextConfirmRelease) {
      ignoreNextConfirmRelease = false;
    } else if (atEndOfBook) {
      onGoHome();
      return;
    } else {
      openChapterSelection();
    }
  }

  // Note sideHeldNow follows ReaderUtils::sideFontButtons(), so it is live even when
  // SETTINGS.sideButtonLayout is SIDE_BUTTONS_DISABLED — that setting withdraws side PAGING,
  // not the side buttons themselves, and the chord has to be reachable wherever the font
  // gestures are.
  // On the end-of-book screen Back goes home (same as Confirm and PageForward).
  if (atEndOfBook && mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    onGoHome();
    return;
  }
  // Back restores position when viewing a footnote (takes priority over navigation)
  if (footnoteDepth > 0 && mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    restoreSavedPosition();
    return;
  }

  if (ReaderUtils::handleBackNavigation(mappedInput, activityManager, epub ? epub->getPath().c_str() : "",
                                        {this, [](void* ctx) { static_cast<EpubReaderActivity*>(ctx)->onGoHome(); }})) {
    return;
  }

  // auto [prevTriggered, nextTriggered] = ReaderUtils::detectPageTurn(mappedInput);

  // Handle short power button press for footnotes
  if (SETTINGS.shortPwrBtn == CrossPointSettings::SHORT_PWRBTN::FOOTNOTES &&
      mappedInput.wasReleased(MappedInputManager::Button::Power) &&
      !mappedInput.wasReleased(MappedInputManager::Button::Down)) {
    if (footnoteDepth > 0) {
      restoreSavedPosition();
    } else {
      if (currentPageFootnotes.size() == 1) {
        navigateToHref(currentPageFootnotes[0].href, true);
      } else if (currentPageFootnotes.size() > 1) {
        startActivityForResult(
            std::make_unique<EpubReaderFootnotesActivity>(renderer, mappedInput, currentPageFootnotes),
            [this](const ActivityResult& result) {
              if (!result.isCancelled) {
                const auto& footnoteResult = std::get<FootnoteResult>(result.data);
                navigateToHref(footnoteResult.href, true);
              }
              requestUpdate();
            });
      }
    }
    return;
  }

  // Side buttons whose press a chord already consumed: swallow the remainder of the gesture.
  // This has to sit ahead of BOTH the font block and detectPageTurn(), because both of them
  // are RELEASE-triggered whenever longPressButtonBehavior != OFF (the font tap branch reads
  // detectSideRelease; detectPageTurn's side-button edge is release unless the setting is OFF — see
  // ReaderUtils.h; the front buttons turn on press and are not part of the chord). An
  // unswallowed release is therefore a second action from one press, which
  // is the exact "one edge consumed by two handlers" failure this feature had to avoid.
  if (sideChordConsumed) {
    if (sideHeldNow.any()) {
      return;  // still down: this press belongs to the chord and to nobody else
    }
    sideChordConsumed = false;  // both side buttons up: gesture over, re-arm
    // Clear the FONT block's latch too. It is set when a hold cycles the family
    // (below) and is only ever cleared by a side RELEASE reaching the font-tap
    // branch — but the return below eats exactly that release. Ordering that
    // reaches here: hold a side button past the threshold (family cycles, latch
    // set), press Confirm while still holding, then release the side button. The
    // latch would survive and silently swallow the user's NEXT plain font-size
    // tap. Both latches describe "this gesture is spent", so they must retire
    // together.
    suppressNextSideRelease = false;
    if (ReaderUtils::detectSideRelease(mappedInput).any()) {
      return;  // consume the release edge that ended it
    }
  }

  // THE CHORD: Confirm held + a side button PRESS steps SETTINGS.lineSpacing.
  //
  // Acting on the press rather than the release is both the modifier-key convention and what
  // makes the reflow start while the button is still down — the same reasoning that moved the
  // font-family hold off the release edge below.
  if (confirmModifierDown) {
    const auto sidePress = ReaderUtils::detectSidePress(mappedInput);
    if (sidePress.any()) {
      confirmModifierUsed = true;       // no long-press Confirm function for the rest of this hold
      sideChordConsumed = true;         // no font tap and no page turn from this press or release
      ignoreNextConfirmRelease = true;  // and no reader menu when Confirm is let go
      // PageForward widens, PageBack tightens: `next` = "more", matching the font-size ramp
      // where a `next` tap goes larger. Routed through PageBack/PageForward, so the user's
      // sideButtonLayout swap applies here too.
      stepReaderLineSpacing(sidePress.next ? +1 : -1);
      return;
    }
    if (sideHeldNow.any()) {
      // A side button was already down when Confirm arrived. There is no press edge left to
      // act on, but while Confirm is down the side buttons belong to the modifier, so this
      // must not become a font-family hold or a page turn either. Mark the press spent: the
      // gesture ends with no action rather than with the wrong one.
      sideChordConsumed = true;
      return;
    }
  }

  // SIDE BUTTONS ARE THE FONT CONTROLS while this setting is on:
  //   hold  = next / previous font FAMILY, cycling at both ends
  //   tap   = font SIZE step
  // Page turning therefore moves entirely to the FRONT Left/Right buttons (and
  // the power button when configured for it) — detectPageTurn still provides those below.
  // This is a deliberate trade the device owner asked for, not an oversight: the side
  // buttons no longer turn pages while longPressButtonBehavior == FONT_SIZE_STEP.
  //
  // The hold branch reads the HELD state rather than an edge, which is why it sits ahead of
  // detectPageTurn: it must not be gated behind "an edge fired this frame". Acting at the
  // threshold instead of on release also means the reflow starts while the button is still
  // down, and it uses the isPressed()+getHeldTime() shape, which reports a real duration on
  // both device and host (the wasReleased() shape does not — see
  // tools/patches/0001-crosspoint-simulator-halgpio-completed-hold.patch).
  if (SETTINGS.longPressButtonBehavior == SETTINGS.FONT_SIZE_STEP) {
    const auto held = ReaderUtils::detectHeldSideDirection(mappedInput);
    if (!held.any()) {
      // Gesture finished (or never started): re-arm for the next hold.
      sideHoldFired = false;
    } else if (!sideHoldFired && mappedInput.getHeldTime() >= ReaderUtils::SKIP_HOLD_MS) {
      // One family step per hold. Holding longer does not auto-repeat — lift and hold again
      // — so a lean on the button cannot race through the whole font list, each step of
      // which costs an SD load and a full re-paginate.
      sideHoldFired = true;
      // Mark the release this hold will end with, so the tap branch below does not then
      // read it as a size step.
      suppressNextSideRelease = true;
      // `next` wins if both are somehow down: getHeldTime() is a single global chord timer
      // (freeink-sdk InputManager stamps it only when everything was up), so a two-button
      // hold has no per-button duration to disambiguate with.
      cycleReaderFontFamily(held.next ? +1 : -1);
      return;
    }

    // Tap: the release of a side button that never crossed the hold threshold.
    const auto sideTap = ReaderUtils::detectSideRelease(mappedInput);
    if (sideTap.any()) {
      if (suppressNextSideRelease) {
        suppressNextSideRelease = false;  // this release belonged to a hold we already acted on
        return;
      }
      stepReaderFontSize(sideTap.next ? +1 : -1);
      return;
    }
  }

  auto [prevTriggered, nextTriggered] = ReaderUtils::detectPageTurn(mappedInput);
  prevTriggered = prevTriggered || touch.prev;
  nextTriggered = nextTriggered || touch.next;
  if (!prevTriggered && !nextTriggered) {
    return;
  }

  // At end of the book: forward goes home, back returns to last page
  if (currentSpineIndex > 0 && currentSpineIndex >= epub->getSpineItemsCount()) {
    if (nextTriggered) {
      onGoHome();
    } else {
      currentSpineIndex = epub->getSpineItemsCount() - 1;
      nextPageNumber = 0;
      pendingPageJump = std::numeric_limits<uint16_t>::max();
      requestUpdate();
    }
    return;
  }

  // Chapter skip (long-press page-turn -> jump a whole chapter) was retired
  // 2026-09-01 (owner ruling, docs/hold-gestures.md). Page turning below is
  // now unconditional on hold duration.

  // NOTE: the font-size step is handled ABOVE, on the held state, before detectPageTurn.
  // It used to live here keyed off the release edge; that is what made it feel laggy.

  // Queued for the render task, which also handles "no section yet" (it drops
  // the turn and builds the section, as this used to by asking for a render).
  pageTurn(!prevTriggered);
}

// Translate an absolute percent into a spine index plus a normalized position
// within that spine so we can jump after the section is loaded.
void EpubReaderActivity::stepReaderFontSize(const int delta) {
  // The selectable sizes are the point sizes the active family actually ships
  // (the same list buildFontSizeSetting() and FontSelectionActivity offer), so a
  // step walks that list. Clamped at the ends rather than wrapped, for the same
  // "the end of the range must be perceptible" reason
  // ReaderUtils::steppedLineSpacing clamps.
  // Steps the SLOT. Mirrors FontSelectionActivity::changeFontSize so a side-button
  // hold and the Reader Font control walk the same ramp.
  const std::vector<uint8_t> sizes = readerFontPointSizes(&sdFontSystem.registry(), SETTINGS.sdFontFamilyName);
  if (sizes.empty()) return;
  int nextSlot = static_cast<int>(SETTINGS.fontSizeSlot) + delta;
  if (nextSlot < 0) nextSlot = 0;
  if (nextSlot >= static_cast<int>(sizes.size())) nextSlot = static_cast<int>(sizes.size()) - 1;
  const uint8_t next = sizes[nextSlot];

  if (nextSlot == static_cast<int>(SETTINGS.fontSizeSlot)) {
    // At an end of the ramp: nothing to persist (Resource Protocol 8 — no settings write
    // without a value change) and nothing to re-paginate. Return without requesting an
    // update: there is no longer a popup to draw, so a refresh here would spend a full
    // e-ink pass redrawing a page that has not changed.
    return;
  }

  {
    // Everything below has to be atomic with respect to the render task, which is why this
    // is one lock and not three. ActivityManager::loop() calls us holding NO lock by design
    // ("the loop() method must be responsible for acquire one if needed",
    // ActivityManager.cpp), so the render task can be inside render() right now.
    RenderLock lock(*this);

    // Preserve the reading position across the reflow, exactly as the retired
    // the retired applyOrientation() did before its own section.reset(). Without these three lines the position is
    // simply lost: nextPageNumber is never written by an intra-chapter page turn, so the
    // rebuild lands on whatever page the CHAPTER was entered at and render() then persists
    // that wrong page. They also re-arm applyDeferredReposition(), which bails on
    // cachedChapterTotalPageCount == 0 — i.e. the proportional remap onto the new
    // pagination happens only because the count is captured here.
    if (section) {
      cachedSpineIndex = currentSpineIndex;
      cachedChapterTotalPageCount = section->pageCount;
      // Capture a paragraph anchor while the OLD section is still alive. A page
      // index cannot survive a reflow; a paragraph index can, and the LUT that
      // resolves it is already written to every section file. The proportional
      // remap in applyDeferredReposition() stays as the fallback for chapters
      // whose LUT is degenerate (no <p> elements -> paragraph 0 on every page).
      pendingParagraphAnchor = section->getParagraphIndexForPage(static_cast<uint16_t>(section->currentPage));
      pendingWordAnchor = section->getFirstWordAnchorForPage(static_cast<uint16_t>(section->currentPage));
      LOG_DBG("ERS", "Capture: page %d para %d word %ld", section->currentPage,
              pendingParagraphAnchor ? static_cast<int>(*pendingParagraphAnchor) : -1,
              pendingWordAnchor ? static_cast<long>(*pendingWordAnchor) : -1L);
      nextPageNumber = section->currentPage;
    }

    // Drop the section BEFORE ensureLoaded(), never after: Section caches the font ID it
    // was built with and its destructor still runs suspendBuild(), while ensureLoaded ->
    // SdCardFontManager::unloadAll() does removeFont(id) / delete lf.font and frees exactly
    // those glyph tables. Same ordering, same reason, as the TEXT_SETTINGS case.
    section.reset();

    SETTINGS.fontSizeSlot = static_cast<uint8_t>(nextSlot);
    SETTINGS.fontPointSize = next;
    // Guarded by the no-change early-return above, so this only ever runs on a real
    // change — the SPIFFS/SD write is not repeated by leaning on the button at the end of
    // the ramp.
    SETTINGS.saveToFile();

    // An SD card family keeps only ONE point size resident, so the new size has to be
    // loaded before the chapter can be re-paginated or drawn at it; a built-in face just
    // resolves to a different font ID. Called under the lock because unloadAll() frees
    // glyph tables the render task may be mid-draw with.
    sdFontSystem.ensureLoaded(renderer);
  }
  // Outside the lock: requestUpdate() only sets a deferred flag / notifies the render task.
  // requestUpdateAndWait() would deadlock (ActivityManager asserts on a held lock).
  requestUpdate();
}

void EpubReaderActivity::stepReaderLineSpacing(const int delta) {
  const uint8_t current = SETTINGS.lineSpacing;
  const uint8_t next = ReaderUtils::steppedLineSpacing(current, delta);

  if (next == current) {
    // At an end of the ramp: nothing to persist (Resource Protocol 8 — no settings
    // write without a value change) and nothing to re-paginate. Deliberately no
    // requestUpdate() either: a full e-ink pass to redraw an identical page is exactly the
    // flash the owner asked to be removed from the font-resize path.
    return;
  }

  {
    // One lock for the whole mutation, for the same reason as stepReaderFontSize:
    // ActivityManager::loop() calls activities with NO lock held by design, so the render task
    // may be inside render() right now — and render() reads SETTINGS.lineSpacing on every
    // build/load path via SETTINGS.getReaderLineCompression() (lines 1188 / 1232 / 1293 /
    // 1372 here). Mutating the setting and dropping the section have to be atomic against it.
    RenderLock lock(*this);

    // Position preservation, copied from stepReaderFontSize above (see the long comment
    // there): capture BEFORE section.reset(). Without these three lines the place is simply
    // lost — nextPageNumber is never written by an intra-chapter page turn, so the rebuild
    // lands on whatever page the CHAPTER was entered at and render() then persists that wrong
    // page. They are also what re-arms applyDeferredReposition(), which bails on
    // cachedChapterTotalPageCount == 0, so the proportional remap onto the new (re-leaded)
    // pagination happens only because the count is captured here.
    if (section) {
      cachedSpineIndex = currentSpineIndex;
      cachedChapterTotalPageCount = section->pageCount;
      // Capture a paragraph anchor while the OLD section is still alive. A page
      // index cannot survive a reflow; a paragraph index can, and the LUT that
      // resolves it is already written to every section file. The proportional
      // remap in applyDeferredReposition() stays as the fallback for chapters
      // whose LUT is degenerate (no <p> elements -> paragraph 0 on every page).
      pendingParagraphAnchor = section->getParagraphIndexForPage(static_cast<uint16_t>(section->currentPage));
      pendingWordAnchor = section->getFirstWordAnchorForPage(static_cast<uint16_t>(section->currentPage));
      LOG_DBG("ERS", "Capture: page %d para %d word %ld", section->currentPage,
              pendingParagraphAnchor ? static_cast<int>(*pendingParagraphAnchor) : -1,
              pendingWordAnchor ? static_cast<long>(*pendingWordAnchor) : -1L);
      nextPageNumber = section->currentPage;
    }
    section.reset();

    SETTINGS.lineSpacing = next;
    // Guarded by the next == current early return above, so repeated presses at either end of
    // the ramp do not repeat the write (Resource Protocol 8).
    SETTINGS.saveToFile();

    // No sdFontSystem.ensureLoaded() here, unlike stepReaderFontSize and
    // cycleReaderFontFamily: line spacing changes neither the font family nor its point size,
    // so no glyph table is loaded or freed and there is nothing for the render task to be
    // mid-draw with. The re-pagination instead comes from Section::loadSectionFile rejecting
    // the cached .bin on the lineCompression mismatch (lib/Epub/Epub/Section.cpp:156).
  }
  LOG_DBG("ERS", "Line spacing slot %u -> %u (chord)", current, next);
  // Outside the lock: requestUpdate() only sets a deferred flag / notifies the render task.
  // requestUpdateAndWait() would deadlock (ActivityManager asserts on a held lock).
  requestUpdate();
}

void EpubReaderActivity::cycleReaderFontFamily(const int delta) {
  // Mirror FontSelectionActivity's list EXACTLY -- both the SET and the ORDER, which are
  // two separate promises this code has broken separately. That list is: the installed SD families
  // if there are any, and ONLY otherwise the two built-in Noto faces
  // (FontSelectionActivity.cpp, onEnter).
  //
  // THE WRITING-ONLY FILTER IS PART OF THAT LIST and was missing here. The picker skips
  // editor faces that are not also reading faces (FontSelectionActivity.cpp, the
  // isWritingOnlyFamily continue); this cycle walked the raw registry, so holding a side
  // button stepped onto Space Mono, IBM Plex Mono and the iA monos -- families Reader
  // Font will not list, and therefore cannot show you as current or let you leave by
  // the same route you arrived. NOTE: that screen is called READER FONT since
  // 2026-08-24; the quotes in this file keep the words the owner used.
  // Owner bug report 2026-08-11: "only fonts in Text Settings
  // list should be selected."
  //
  // Indices into the registry, not a copy of the names: SETTINGS.sdFontFamilyName resolves
  // against registry position elsewhere, so renumbering here would re-point it.
  const auto& families = sdFontSystem.registry().getFamilies();
  std::vector<int> readable;
  readable.reserve(families.size());
  for (int i = 0; i < static_cast<int>(families.size()); i++) {
    if (!readingfonts::offeredForReading(families[i].name.c_str())) continue;
    // ...AND SKIP THE ONES THE OWNER SWITCHED OFF. This is the point of the
    // whole deactivation feature: shortening THIS cycle without deleting
    // megabytes of .cpfont that would have to be downloaded again. It is
    // asked here and NOT inside offeredForReading, because the picker must go
    // on listing a deactivated family -- it is the only place to turn one back
    // on (src/FontActivation.h).
    //
    // The currently applied family is included even if deactivated, so a card
    // whose settings were edited by hand cannot leave the cycle unable to step
    // off the font it is on.
    if (fontactivation::isDeactivated(SETTINGS.fontsOff, families[i].name.c_str()) &&
        strcmp(SETTINGS.sdFontFamilyName, families[i].name.c_str()) != 0) {
      continue;
    }
    readable.push_back(i);
  }
  // ...AND IN THE PICKER'S ORDER, which is the half that was still wrong after
  // the 2026-08-11 fix matched the SETS. This walked raw registry order --
  // whatever order the card was scanned in -- while Reader Font shows newest
  // lineage first, so a step landed on a face several rows from the one the
  // picker sits next to. Owner 2026-08-23: "make sure font change order always
  // follows Text Settings order." The comparator is readingfonts::sortsBefore
  // rather than a copy of the picker's lambda, because two copies is how the
  // orders diverged in the first place.
  //
  // Sorts the INDICES, so SETTINGS.sdFontFamilyName still resolves against
  // registry position and nothing is re-pointed by the reordering.
  std::sort(readable.begin(), readable.end(), [&families](const int a, const int b) {
    return readingfonts::sortsBefore(families[a].name.c_str(), families[b].name.c_str());
  });
  const int sdCount = static_cast<int>(readable.size());

  // Cycles at both ends, as asked: the modulo is written to work for delta = -1 too, since
  // (-1 % n) is negative in C++.
  const auto wrap = [](const int index, const int count) { return ((index % count) + count) % count; };

  {
    RenderLock lock(*this);

    // Same position-preservation and same ordering as stepReaderFontSize: capture before the
    // reset, reset before ensureLoaded. See the comments there — the reasons are identical
    // and the failure modes (lost place, freed glyph tables mid-draw) are the same.
    if (section) {
      cachedSpineIndex = currentSpineIndex;
      cachedChapterTotalPageCount = section->pageCount;
      // Capture a paragraph anchor while the OLD section is still alive. A page
      // index cannot survive a reflow; a paragraph index can, and the LUT that
      // resolves it is already written to every section file. The proportional
      // remap in applyDeferredReposition() stays as the fallback for chapters
      // whose LUT is degenerate (no <p> elements -> paragraph 0 on every page).
      pendingParagraphAnchor = section->getParagraphIndexForPage(static_cast<uint16_t>(section->currentPage));
      pendingWordAnchor = section->getFirstWordAnchorForPage(static_cast<uint16_t>(section->currentPage));
      LOG_DBG("ERS", "Capture: page %d para %d word %ld", section->currentPage,
              pendingParagraphAnchor ? static_cast<int>(*pendingParagraphAnchor) : -1,
              pendingWordAnchor ? static_cast<long>(*pendingWordAnchor) : -1L);
      nextPageNumber = section->currentPage;
    }
    section.reset();

    if (sdCount == 0) {
      const int count = static_cast<int>(CrossPointSettings::BUILTIN_FONT_COUNT);
      const int current = SETTINGS.fontFamily < count ? SETTINGS.fontFamily : 0;
      SETTINGS.fontFamily = static_cast<uint8_t>(wrap(current + delta, count));
      SETTINGS.sdFontFamilyName[0] = '\0';
    } else {
      // An empty sdFontFamilyName means a built-in is selected while SD fonts exist (the
      // picker does not list built-ins then), so start from the first SD family.
      // A family that is no longer offered -- a writing-only face the reader was already
      // sitting on from before this filter existed -- matches nothing here, so `current`
      // stays 0 and the step lands on a listed family. That is the wanted behaviour: the
      // first move off an unlisted font brings you back into the list.
      int current = 0;
      if (SETTINGS.sdFontFamilyName[0] != '\0') {
        for (int i = 0; i < sdCount; i++) {
          if (families[readable[i]].name == SETTINGS.sdFontFamilyName) {
            current = i;
            break;
          }
        }
      }
      const std::string& picked = families[readable[wrap(current + delta, sdCount)]].name;
      strncpy(SETTINGS.sdFontFamilyName, picked.c_str(), sizeof(SETTINGS.sdFontFamilyName) - 1);
      SETTINGS.sdFontFamilyName[sizeof(SETTINGS.sdFontFamilyName) - 1] = '\0';
    }

    SETTINGS.saveToFile();
    sdFontSystem.ensureLoaded(renderer);
  }
  requestUpdate();
}

int EpubReaderActivity::currentTocIndex() const {
  if (!epub) return 0;
  if (section) return std::max(0, section->getTocIndexForPage(section->currentPage));
  // No live section (released or not built yet): its saved anchor map is still readable.
  Section cachedSection(epub, currentSpineIndex, renderer);
  return std::max(0, cachedSection.getTocIndexForPage(nextPageNumber));
}

void EpubReaderActivity::openChapterSelection() {
  const int spineIdx = currentSpineIndex;
  int tocIndex;
  {
    // The render task can replace the section; read it, and the anchor map it points at, under the lock.
    RenderLock lock;
    tocIndex = currentTocIndex();
  }
  const std::string path = epub->getPath();
  // Position through the whole book (0..1) for the chapter screen's progress
  // bar: the byte-weighted progress the reader already tracks, at the page the
  // reader is on right now.
  float bookProgress = 0.0f;
  if (section && section->pageCount > 0) {
    const float frac = static_cast<float>(section->currentPage) / static_cast<float>(section->pageCount);
    bookProgress = epub->calculateProgress(spineIdx, frac);
  } else {
    bookProgress = epub->calculateProgress(spineIdx, 0.0f);
  }
  startActivityForResult(
      std::make_unique<EpubReaderChapterSelectionActivity>(renderer, mappedInput, epub, path, tocIndex, bookProgress),
      [this](const ActivityResult& result) {
        if (result.isCancelled) return;
        if (const auto* find = std::get_if<FindQueryResult>(&result.data)) {
          startFind(find->query);
          return;
        }
        if (const auto* chapter = std::get_if<ChapterResult>(&result.data)) {
          const auto& chapterResult = *chapter;
          RenderLock lock(*this);

          LOG_DBG("ERS", "Chapter pick: spine %d anchor '%s'", chapterResult.spineIndex, chapterResult.anchor.c_str());

          clearDeferredReposition();
          currentSpineIndex = chapterResult.spineIndex;

          // If anchor is not empty, it will be used later to calculate the page number.
          pendingAnchor = chapterResult.anchor;

          // Otherwise page 0 will be used.
          nextPageNumber = 0;

          section.reset();
        }
      });
}

void EpubReaderActivity::startFind(const std::string& query) {
  // Prefill for the next prompt; a write only when the query actually changed
  // (Resource Protocol 8), atomic like every other state.json save.
  if (APP_STATE.lastFindQuery != query) {
    APP_STATE.lastFindQuery = query;
    APP_STATE.saveToFile();
  }

  const int startSpine = currentSpineIndex;
  uint16_t startPage = 0;
  int32_t startOffset = findtext::kPageStart;
  {
    RenderLock lock(*this);
    const int page = section ? section->currentPage : nextPageNumber;
    startPage = static_cast<uint16_t>(page < 0 ? 0 : page);
    // "Find next": still on the page of the last hit, with the same query, so
    // start after that hit -- which may be a second match on this same page.
    if (lastFindHit.spine == startSpine && lastFindHit.page == startPage && lastFindHit.query == query &&
        lastFindHit.bookPath == epub->getPath()) {
      startOffset = lastFindHit.offset;
    }
    // Release the reader's section so Find's layout never holds a second build
    // working set beside it. An unfinished build is suspended into a partial
    // file by the destructor; the next render reloads the same page from the
    // card, which is also how a cancel or a miss leaves the position unchanged.
    if (section) {
      nextPageNumber = section->currentPage;
      section.reset();
    }
    findInFlight = true;
  }

  const ReaderRenderSpec spec = SETTINGS.readerRenderSpec(buildViewportWidth, buildViewportHeight);
  LOG_DBG("ERS", "Find from spine %d page %u offset %d", startSpine, startPage, static_cast<int>(startOffset));
  startActivityForResult(
      std::make_unique<EpubReaderFindActivity>(renderer, mappedInput, epub, spec, SETTINGS.getReaderFontId(), query,
                                               startSpine, startPage, startOffset),
      [this, query](const ActivityResult& result) {
        RenderLock lock(*this);
        findInFlight = false;
        if (result.isCancelled) return;  // cancel or not found: position unchanged
        const auto* hit = std::get_if<FindResult>(&result.data);
        if (!hit) return;
        LOG_DBG("ERS", "Find landed: spine %d page %u offset %d", hit->spineIndex, hit->page,
                static_cast<int>(hit->offset));
        lastFindHit.bookPath = epub->getPath();
        lastFindHit.query = query;
        lastFindHit.spine = hit->spineIndex;
        lastFindHit.page = hit->page;
        lastFindHit.offset = hit->offset;
        // Open the hit's page through the ordinary page jump: the section Find
        // laid out used this same render spec, so its page numbers are the
        // reader's. Every other pending reposition is dropped, or it would
        // move the reader off the page it was just sent to.
        currentSpineIndex = hit->spineIndex;
        pendingPageJump = hit->page;
        nextPageNumber = 0;
        pendingAnchor.clear();
        pendingWordAnchor.reset();
        pendingParagraphAnchor.reset();
        pendingPercentJump = false;
        cachedChapterTotalPageCount = 0;
        // A footnote return stack from before the jump would send Back to a
        // place the reader has left, and onExit() would persist that place
        // instead of this one -- losing the very position Find was for.
        footnoteDepth = 0;
        section.reset();
      });
}

bool EpubReaderActivity::pageTurn(bool isForwardTurn) {
  queuedTurns.fetch_add(isForwardTurn ? 1 : -1);
  requestUpdate();
  // Already requested: the EPUB reader's own loop() calls this, not the base's.
  return false;
}

void EpubReaderActivity::applyQueuedTurnsLocked() {
  int turns = queuedTurns.exchange(0);
  // No section: the turn is dropped and this render builds one, which is what
  // loop() did before turns were queued. A cross-chapter step resets it too, so
  // a second turn queued behind that one is dropped the same way.
  while (turns != 0 && section) {
    stepPageLocked(turns > 0);
    turns += turns > 0 ? -1 : 1;
  }
}

void EpubReaderActivity::stepPageLocked(bool isForwardTurn) {
  // A page turn is authoritative: do not let a resume/reflow position captured
  // at session start snap the reader back after the incremental build completes.
  // The render lock is already held (renderBook), so no lock here.
  if (cachedChapterTotalPageCount != 0 || pendingWordAnchor || pendingParagraphAnchor) {
    clearDeferredReposition();
  }
  if (isForwardTurn) {
    // Advance within the section while there are (or may still be) more pages: either a built
    // page ahead, or the section is still building (windowed), in which case more pages exist
    // beyond the current watermark and render()'s ensure-built pump will lay them out. Only when
    // the section is fully built AND we're on its last page do we move to the next spine -- using
    // the live pageCount alone would mistake the build watermark for the end of a giant spine.
    if (section->currentPage < section->pageCount - 1 || section->isBuilding()) {
      section->currentPage++;
    } else {
      nextPageNumber = 0;
      currentSpineIndex++;
      section.reset();
    }
  } else {
    if (section->currentPage > 0) {
      section->currentPage--;
    } else if (currentSpineIndex > 0) {
      nextPageNumber = 0;
      pendingPageJump = std::numeric_limits<uint16_t>::max();
      currentSpineIndex--;
      section.reset();
    }
  }
  // A jump that lands one page off is indistinguishable, from the outside, from a
  // correct jump followed by a stray backward turn. This line separates them.
  LOG_DBG("ERS", "Page turn %s -> spine %d page %d", isForwardTurn ? "fwd" : "back", currentSpineIndex,
          section ? section->currentPage : -1);
}

// TODO: Failure handling
// Not ReaderActivity::render(): Find and the deferred gray pass must run before
// the end-of-book check, which renderBook() makes itself (same screen, via
// renderEndOfBook()).
void EpubReaderActivity::render(RenderLock&& lock) { renderBook(std::move(lock)); }

void EpubReaderActivity::renderBook(RenderLock&& lock) {
  if (!epub || findInFlight) {
    // findInFlight: the section was released for Find; see the header.
    return;
  }

  // Input's page turns land here, under the lock (the header says why). First,
  // so the gray pass and the page drawn below are the page the reader asked for.
  applyQueuedTurnsLocked();

  if (grayPassRequested) {
    grayPassRequested = false;
    if (runDeferredGrayPass()) return;
    // The page moved (or the section changed) since the pass was asked for:
    // this render is for the new state, so fall through to it.
  }

  // A section build failure (e.g. an invalid/corrupt EPUB that fails XML parsing) leaves the
  // "Indexing" popup on screen with no way forward. Surface an explicit error instead of hanging.
  // clearScreen first so the error popup doesn't overlay the stale "Indexing" popup.
  const auto showBuildError = [this]() {
    gpio.publishTurnedPage(false);
    renderer.clearScreen();
    const auto labels = mappedInput.mapLabels(tr(STR_BACK), "", "", "");
    GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
    GUI.drawPopup(renderer, tr(STR_INDEX_FAILED));
  };

  // edge case handling for sub-zero spine index
  if (currentSpineIndex < 0) {
    currentSpineIndex = 0;
  }
  // based bounds of book, show end of book screen
  if (currentSpineIndex > epub->getSpineItemsCount()) {
    currentSpineIndex = epub->getSpineItemsCount();
  }

  // Show end of book screen
  if (currentSpineIndex == epub->getSpineItemsCount()) {
    gpio.publishTurnedPage(false);
    renderEndOfBook();
    return;
  }

  // Apply screen viewable areas and additional padding
  int orientedMarginTop, orientedMarginRight, orientedMarginBottom, orientedMarginLeft;
  renderer.getOrientedViewableTRBL(&orientedMarginTop, &orientedMarginRight, &orientedMarginBottom,
                                   &orientedMarginLeft);
  orientedMarginTop += SETTINGS.screenMargin;
  orientedMarginLeft += SETTINGS.screenMargin;
  orientedMarginRight += SETTINGS.screenMargin;
  // Space below the text is twice the space above it (owner, 2026-11-08: "the
  // space above text on a page is 1 unit and below is 2 units"). The unit is
  // the screen margin: the viewable margins are panel pixels hidden behind the
  // bezel, so the white a reader sees above the first line's cap is exactly
  // screenMargin. docs/page-space-2026-11-08.md.
  orientedMarginBottom += 2 * SETTINGS.screenMargin;

  const uint16_t viewportWidth = renderer.getScreenWidth() - orientedMarginLeft - orientedMarginRight;
  const uint16_t viewportHeight = renderer.getScreenHeight() - orientedMarginTop - orientedMarginBottom;
  // Capture for loop()'s lazy partial-extension start (must match this render's layout params).
  buildViewportWidth = viewportWidth;
  buildViewportHeight = viewportHeight;

  // Publish the reader's FINAL text-block insets — top AFTER the cap-ink trim
  // renderContents applies at paint time — in FRAMEBUFFER pixels (logical px
  // times the active render scale). Inline no-op on device (lib/hal/HalGPIO.h,
  // same seam as the read-aloud channel); the simulator stores them so a host
  // laying paper around the panel (the iOS zen sheet) can place the page from
  // the real ink insets instead of calibrated constants. 2026-08-22 layout
  // exactness pass; research in crosspoint-simulator/docs/zen-page-margins.md.
  {
    const int s = cp::renderScale();
    const int paintTop = orientedMarginTop - renderer.getCapInkTrim(SETTINGS.getReaderFontId());
    gpio.publishReaderTextInsets(paintTop * s, orientedMarginRight * s, orientedMarginBottom * s,
                                 orientedMarginLeft * s);
  }

  const ReaderRenderSpec renderSpec = SETTINGS.readerRenderSpec(viewportWidth, viewportHeight);
  // A font, size, spacing or orientation change invalidates every layout-scope
  // book note, for the same reason it invalidates the section cache. Costs one
  // compare when nothing moved, which is every render but the first after a
  // settings change.
  booknotes::current().setLayoutFingerprint(renderSpec.layoutFingerprint());

  if (!section) {
    const auto filepath = epub->getSpineItem(currentSpineIndex).href;
    LOG_DBG("ERS", "Loading file: %s, index: %d", filepath.c_str(), currentSpineIndex);
    section = makeUniqueNoThrow<Section>(epub, currentSpineIndex, renderer);
    ++sectionGeneration;
    if (!section) {
      // render() already returns early in two other places; do the same rather
      // than carry a null section into the build below. The next render retries,
      // by which time whatever was holding the heap may have let go.
      LOG_ERR("ERS", "OOM: Section for spine index %d", currentSpineIndex);
      return;
    }
    // Fresh section, fresh chance: a failed lazy extension start in a previous
    // section must not suppress watermark-triggered rebuilds for this one.
    partialRebuildStartFailed = false;

    // A finalized cache serves every page as-is. A partial cache (suspended build from a
    // previous session) serves its pages instantly too, but a build must still run to lay
    // out the rest -- it re-parses from the top in the background (HTML already cached,
    // pages are deterministic) and finalizes, so the partial machinery retires itself.
    const bool cacheLoaded = section->loadSectionFile(renderSpec);
    if (cacheLoaded) {
      // Matching render params means identical pagination, so the saved page number is valid
      // as-is: consume any pending settings-change reposition. Without this, a chapter total
      // saved while the section was still building (i.e. a watermark, not the real count)
      // would remap the resume page against the finalized count and teleport the reader.
      cachedChapterTotalPageCount = 0;
    }
    const bool cacheComplete = cacheLoaded && !section->isPartial();
    if (!cacheComplete) {
      if (section->isPartial()) {
        LOG_DBG("ERS", "Partial cache found (%d pages), resuming build...", section->pageCount);
      } else {
        LOG_DBG("ERS", "Cache not found, building...");
      }

      // Jumps that need the final pagination or the anchor map -- explicit page jumps,
      // fragment anchors, percent jumps, and cross-setting progress repositioning -- can't
      // resolve their landing page until the whole chapter is laid out, so they take the full
      // (blocking) build with the indexing popup. Everything else -- plain forward reads, resume,
      // and explicit page jumps -- only needs a specific page, so it builds incrementally to that
      // page and finishes the rest in loop(). The settings-change reposition (cachedChapterTotal*)
      // is NOT a full-build trigger: it's deferred to applyDeferredReposition() once the real page
      // count is known, so it never blocks the first page.
      // Only a percent jump truly needs the whole chapter up front (percent -> page needs the final
      // page count). Anchor jumps (TOC / chapter select / footnotes) resolve incrementally below --
      // the anchor is recorded as its page is laid out, so a chapter-top anchor lands on page 0
      // without indexing the whole chapter.
      const bool needsFullBuild = pendingPercentJump;
      if (needsFullBuild) {
        gpio.publishTurnedPage(false);  // an upright popup over the page (finding 2)
        GUI.drawPopup(renderer, tr(STR_INDEXING));
        // The popup's own refresh is a plain FAST, so force the page that replaces it onto the HALF
        // ghost-cleanup path -- otherwise the "INDEXING" text ghosts under the rendered page.
        pagesUntilFullRefresh = 1;
        // No popup redraws while the framebuffer is lent to the build below;
        // the panel holds the popup displayed above (e-ink is persistent).
        const auto popupFn = [this]() {
          if (renderer.hasFrameBuffer()) GUI.drawPopup(renderer, tr(STR_INDEXING));
        };
        // Lend the framebuffer's 48 KB to the blocking full build; restored
        // (white) at scope exit, and the page render below redraws everything.
        GfxRenderer::FrameBufferLoan loan(renderer);
        if (!section->createSectionFile(renderSpec, popupFn)) {
          LOG_ERR("ERS", "Failed to persist page data to SD");
          section.reset();
          loan.end();  // restore before anything draws
          showBuildError();
          return;
        }
        loan.end();
      } else {
        // Lay out just enough to show the landing page; loop() builds the rest behind it. Show the
        // indexing popup up front only when the build will actually be slow: a large spine (its
        // whole HTML must be inflated before page 1 can lay out -- the giant single-spine case), or
        // a deep resume/jump that must lay out many pages to reach the landing page. Tiny sections
        // build in a blink and stay popup-free.
        const int target = pendingPageJump.has_value() ? *pendingPageJump : (nextPageNumber < 0 ? 0 : nextPageNumber);
        const bool anchorJump = !pendingAnchor.empty();

        // Landing well inside a partial: the page (or anchor, via the on-disk map) is already
        // servable, so don't restart the extension build now -- it re-lays out the WHOLE chapter
        // from page 0 (minutes of background CPU + SD writes on a giant spine), pure waste when
        // the reader never nears the watermark this session. loop() starts it lazily once the
        // reader is within PARTIAL_REBUILD_START_MARGIN pages of the watermark.
        if (section->isPartial() &&
            (anchorJump ? section->getPageForAnchor(pendingAnchor).has_value()
                        : target + PARTIAL_REBUILD_START_MARGIN < static_cast<int>(section->pageCount))) {
          LOG_DBG("ERS", "Partial covers target %d of %d; deferring extension build", target, section->pageCount);
        } else {
          const size_t spineBytes =
              epub->getCumulativeSpineItemSize(currentSpineIndex) -
              (currentSpineIndex > 0 ? epub->getCumulativeSpineItemSize(currentSpineIndex - 1) : 0);
          // Decided by elapsed time alone (showBuildPopup), so nothing is drawn up front
          // and nothing has to predict how slow this build will be.
          buildPopupPending = true;
          buildStartMs = millis();
          bool started;
          {
            // Lend the framebuffer's 48 KB to startBuild only (the spine HTML
            // inflation peak). The chunk loop below runs without it so the popup
            // can draw mid-build; background chunks never had the loan either.
            GfxRenderer::FrameBufferLoan loan(renderer);
            started = section->startBuild(renderSpec, [this] { showBuildPopup(); });
          }
          if (!started) {
            LOG_ERR("ERS", "Failed to start section build");
            section.reset();
            buildPopupPending = false;
            buildStartMs = 0;
            showBuildError();
            return;
          }
          while (!section->isBuildComplete() &&
                 (anchorJump
                      ? !section->findAnchor(pendingAnchor)
                      : (static_cast<int>(section->pageCount) <= target ||
                         (pendingParagraphAnchor && !section->getPageForParagraphIndex(*pendingParagraphAnchor))))) {
            // Anchor jump: build until the anchor's page is laid out (usually page 0), checking a
            // partial's on-disk anchor map too so an already-indexed anchor resolves immediately.
            // Otherwise: build until the target page exists. loop() builds the rest behind it.
            if (buildPopupPending) {
              // The predictive gates guessed fast but the build blew the silent budget.
              showBuildPopup();
            }
            if (!section->buildSomeMore(BUILD_PAGES_PER_CHUNK)) {
              LOG_ERR("ERS", "Failed during incremental section build");
              section.reset();
              buildPopupPending = false;
              showBuildError();
              return;
            }
          }
          buildPopupPending = false;
          buildStartMs = 0;
        }
      }
    } else {
      LOG_DBG("ERS", "Cache found, skipping build...");
    }

    if (pendingPageJump.has_value()) {
      section->currentPage = *pendingPageJump;
      pendingPageJump.reset();
    } else {
      section->currentPage = nextPageNumber;
      if (section->currentPage < 0) {
        section->currentPage = 0;
      }
    }

    // Resolve pending anchors here, on the same footing as a named anchor,
    // rather than waiting for applyDeferredReposition(). That runs only once
    // the section has finished building, but the build-to-target loop above
    // stops as soon as the target page exists, so on a font or size change the
    // reader would otherwise be shown — and would then PERSIST — the old page
    // index on the new pagination, losing the position for good.
    //
    // Word anchor first, and the paragraph anchor stays GATED while it is
    // armed: in a chapter without <p> elements the paragraph LUT resolves
    // every page to paragraph 0, so letting the paragraph path run first
    // would "successfully" consume the reposition to page 0 — the exact
    // rewind this anchor exists to fix. While the build has not yet laid out
    // past the word anchor, getPageForWordAnchor refuses, the anchor stays
    // armed, and the completion-time applyDeferredReposition() finishes the
    // job (cachedChapterTotalPageCount is deliberately left non-zero).
    // The spine guard is the same one applyDeferredReposition() carries: an anchor
    // captured in another chapter resolves to *some* page here rather than failing,
    // so applying it across a chapter change silently rewinds to a heading or page 0.
    // Leave it armed instead — it becomes valid again if that chapter is re-entered.
    if (pendingWordAnchor && currentSpineIndex == cachedSpineIndex) {
      if (const auto page = section->getPageForWordAnchor(*pendingWordAnchor)) {
        LOG_DBG("ERS", "Reposition by word anchor %u: page %d -> %u", *pendingWordAnchor, section->currentPage, *page);
        section->currentPage = static_cast<int>(*page);
        pendingWordAnchor.reset();
        pendingParagraphAnchor.reset();
        cachedChapterTotalPageCount = 0;  // consumed: don't also apply the proportional remap
      } else if (!section->isBuilding()) {
        // Fully laid out and still unresolved (pre-v35 cache without a word
        // LUT) — drop to the paragraph anchor below.
        LOG_DBG("ERS", "Word anchor %u did not resolve; trying paragraph", *pendingWordAnchor);
        pendingWordAnchor.reset();
      }
    }
    if (!pendingWordAnchor && pendingParagraphAnchor && currentSpineIndex == cachedSpineIndex) {
      if (const auto page = section->getPageForParagraphIndex(*pendingParagraphAnchor)) {
        LOG_DBG("ERS", "Reposition by paragraph %u: page %d -> %u", *pendingParagraphAnchor, section->currentPage,
                *page);
        section->currentPage = *page;
        pendingParagraphAnchor.reset();
        cachedChapterTotalPageCount = 0;  // consumed: don't also apply the proportional remap
      } else if (!section->isBuilding()) {
        // The whole chapter is laid out and the paragraph still does not resolve
        // (no <p> elements, or a degenerate LUT) — leave the proportional remap armed.
        LOG_DBG("ERS", "Paragraph %u did not resolve; leaving proportional remap armed", *pendingParagraphAnchor);
        pendingParagraphAnchor.reset();
      }
    }

    if (!pendingAnchor.empty()) {
      // Resolve from the pages laid out so far and/or the on-disk map (finalized or partial).
      const auto page = section->findAnchor(pendingAnchor);
      if (page) {
        section->currentPage = *page;
        // Consumed, exactly as the two anchor branches above do it. A named
        // anchor is an EXACT position: rescaling it afterwards can only move it
        // off the chapter it names, and applyDeferredReposition()'s proportional
        // remap (which still runs below, and again from loop()) truncates, so it
        // moves EARLIER. Reachable when the chapter was entered with the remap
        // still armed -- a settings change captured a page and the rebuilt
        // section has not consumed it yet -- and the pick names the same spine,
        // which is every jump inside a multi-chapter file.
        cachedChapterTotalPageCount = 0;
        LOG_DBG("ERS", "Resolved anchor '%s' to page %d", pendingAnchor.c_str(), *page);
      } else {
        LOG_DBG("ERS", "Anchor '%s' not found in section %d", pendingAnchor.c_str(), currentSpineIndex);
      }
      pendingAnchor.clear();
    }

    if (pendingPercentJump && section->pageCount > 0) {
      // Apply the pending percent jump now that we know the new section's page count.
      int newPage = static_cast<int>(pendingSpineProgress * static_cast<float>(section->pageCount));
      if (newPage >= section->pageCount) {
        newPage = section->pageCount - 1;
      }
      section->currentPage = newPage;
      pendingPercentJump = false;
    }
  }

  // Extend the build to the requested page if needed (for partials and in-progress builds).
  // This runs every render, so it covers both the first page and any forward turn that gets
  // ahead of the background builder; pages already built do no work here.
  //
  // Crossing a partial's watermark before the extension rebuild has caught up means a
  // synchronous wait spanning the remaining prefix re-layout -- potentially tens of
  // seconds on a giant spine. Show the indexing popup so it isn't a silent freeze
  // (the page that replaces it takes the HALF ghost-cleanup path). Ordinary window
  // catch-ups on a non-partial build are a page or two and stay popup-free.
  if (section->isPartial() && section->currentPage >= static_cast<int>(section->pageCount)) {
    gpio.publishTurnedPage(false);  // an upright popup over the page (finding 2)
    GUI.drawPopup(renderer, tr(STR_INDEXING));
    pagesUntilFullRefresh = 1;
  }
  while (section->isPartial() && section->currentPage >= static_cast<int>(section->pageCount)) {
    // Start a build to extend a partial toward the requested page.
    if (!section->isBuilding() && !section->startBuild(renderSpec)) {
      LOG_ERR("ERS", "Failed to start partial extension build");
      section.reset();
      showBuildError();
      return;
    }
    // Extend until either the target page exists or the build completes.
    while (!section->isBuildComplete() && section->currentPage >= static_cast<int>(section->pageCount)) {
      if (!section->buildSomeMore(BUILD_PAGES_PER_CHUNK)) {
        LOG_ERR("ERS", "Failed during incremental section build");
        section.reset();
        showBuildError();
        return;
      }
    }
  }
  // For an in-progress incremental build, make sure the page we're about to show has been laid out.
  if (section->isBuilding()) {
    while (!section->isBuildComplete() && section->currentPage >= static_cast<int>(section->pageCount)) {
      if (!section->buildSomeMore(BUILD_PAGES_PER_CHUNK)) {
        LOG_ERR("ERS", "Failed during incremental section build");
        section.reset();
        showBuildError();
        return;
      }
    }
  }

  // The requested page is now as built as it will get. If it still lands past the end,
  // clamp to the last real page: the UINT16_MAX "last page" sentinel from backward chapter
  // navigation, an explicit jump beyond a finished chapter, or a stale saved position.
  // Guarded on !isBuilding() because a still-building section's pageCount is only the current
  // watermark (not the final count) and has already been driven far enough by the loops above.
  // Apply a deferred settings-change reposition FIRST, before the clamp below.
  //
  // Order matters and getting it backwards loses the reader's place when pagination
  // SHRINKS (tightening the line spacing, or a smaller font). The remap divides the
  // target page by the OLD page count, so it must see the pre-clamp target. Clamping
  // first fed it an already-truncated value and compounded the error: page 20 of 21
  // tightened to 18 pages clamped to 17, then 17/21 = 0.81 -> page 14 of 18 (~78%)
  // instead of the chapter end (~95%) — a silent 3-page jump backwards.
  //
  // Safe in this order: applyDeferredReposition() no-ops unless the spine matches and
  // the page count actually changed, it clamps its own result to pageCount - 1, and it
  // is disarmed (cachedChapterTotalPageCount == 0) on a plain resume — so the
  // UINT16_MAX "last page" sentinel still falls through to the clamp below.
  applyDeferredReposition();

  // clamp to the last real page: the UINT16_MAX sentinel from backward chapter navigation,
  // an explicit jump beyond a finished chapter, or a stale saved position.
  if (!section->isBuilding() && section->pageCount > 0 &&
      section->currentPage >= static_cast<int>(section->pageCount)) {
    section->currentPage = section->pageCount - 1;
  }

  renderer.clearScreen();

  if (section->pageCount == 0) {
    LOG_DBG("ERS", "No pages to render");
    gpio.publishTurnedPage(false);  // an upright screen replaces the page
    renderer.drawCenteredText(UI_12_FONT_ID, 300, tr(STR_EMPTY_CHAPTER), true, EpdFontFamily::BOLD);
    renderer.displayBuffer();
    return;
  }

  if (section->currentPage < 0 || section->currentPage >= section->pageCount) {
    LOG_DBG("ERS", "Page out of bounds: %d (max %d)", section->currentPage, section->pageCount);
    gpio.publishTurnedPage(false);  // an upright screen replaces the page
    renderer.drawCenteredText(UI_12_FONT_ID, 300, tr(STR_OUT_OF_BOUNDS), true, EpdFontFamily::BOLD);
    renderer.displayBuffer();
    return;
  }

  {
    // Unified page read: the in-progress build's in-RAM table if it has reached the page,
    // otherwise the on-disk file (finalized section, or a partial from a previous session).
    auto p = section->loadPage(section->currentPage);
    if (!p) {
      LOG_ERR("ERS", "Failed to load page from SD - clearing section cache");
      // Retrying rebuilds a transiently corrupt section and usually recovers, but a page that keeps
      // failing would loop forever on a blank screen, so bound the retries before giving up.
      const bool giveUp = ++pageLoadRetryCount > MAX_PAGE_LOAD_RETRIES;
      // Abandon (not suspend) any active build BEFORE clearing: clearCache deletes the files,
      // and the destructor's suspend would otherwise commit tables into a deleted handle.
      section->abandonBuild();
      section->clearCache();
      section.reset();
      if (giveUp) {
        LOG_ERR("ERS", "Page load retry limit reached, aborting");
        pageLoadRetryCount = 0;         // Reset so a later user-initiated navigation can try afresh
        gpio.publishTurnedPage(false);  // an upright screen replaces the page
        renderer.clearScreen();
        renderer.drawCenteredText(UI_12_FONT_ID, 300, tr(STR_PAGE_LOAD_ERROR), true, EpdFontFamily::BOLD);
        renderer.displayBuffer();
        return;
      }
      requestUpdate();  // Try again after clearing cache
      return;
    }
    pageLoadRetryCount = 0;  // Reset the retry counter once a page loads cleanly

    // Collect footnotes from the loaded page
    currentPageFootnotes = std::move(p->footnotes);

    const auto start = millis();
    renderContents(std::move(p), orientedMarginTop, orientedMarginRight, orientedMarginBottom, orientedMarginLeft);
    LOG_DBG("ERS", "Rendered spine %d page %d/%d in %dms", currentSpineIndex, section->currentPage,
            static_cast<int>(section->pageCount), static_cast<int>(millis() - start));
    lastRenderCompleteMs = millis();
    markPageRendered();
  }
  // Only persist when the position actually changed. render() also runs on re-renders that
  // do not move the position, and writeAtomic is several FAT ops for 6 bytes.
  // Every real page turn changes currentPage, so progress durability is unaffected.
  // Compare against what was saved: lastSavedPageCount holds the ESTIMATE, so
  // comparing it to pageCount rewrote progress.bin on every render while the
  // estimate and the built count differed.
  const int estimatedTotalPages = section->estimatedTotalPages();
  if (currentSpineIndex != lastSavedSpineIndex || section->currentPage != lastSavedPage ||
      estimatedTotalPages != lastSavedPageCount) {
    if (saveProgress(currentSpineIndex, section->currentPage, estimatedTotalPages)) {
      lastSavedSpineIndex = currentSpineIndex;
      lastSavedPage = section->currentPage;
      lastSavedPageCount = estimatedTotalPages;
    }
  }
}

bool EpubReaderActivity::applyDeferredReposition() {
  if (cachedChapterTotalPageCount == 0 || !section || section->isBuilding()) {
    return false;
  }
  bool changed = false;
  // Most exact path first: the source position of the first word the owner was
  // looking at, resolved onto the new pagination via the word-anchor LUT. This
  // is what keeps the place in chapters where the paragraph LUT is degenerate
  // (poems: no <p> elements, so every page maps to paragraph 0 and the
  // paragraph path "successfully" rewinds to page 0).
  if (pendingWordAnchor && currentSpineIndex == cachedSpineIndex) {
    if (const auto page = section->getPageForWordAnchor(*pendingWordAnchor)) {
      LOG_DBG("ERS", "Reposition by word anchor %u: page %d -> %u", *pendingWordAnchor, section->currentPage, *page);
      if (static_cast<int>(*page) != section->currentPage) {
        section->currentPage = static_cast<int>(*page);
        changed = true;
      }
      pendingWordAnchor.reset();
      pendingParagraphAnchor.reset();
      cachedChapterTotalPageCount = 0;  // consumed
      return changed;
    }
    // No word LUT (pre-v35 file) or build not yet past the anchor while the
    // callers only invoke this on a complete build — fall back to paragraph.
    LOG_DBG("ERS", "Word anchor %u did not resolve; trying paragraph", *pendingWordAnchor);
    pendingWordAnchor.reset();
  }
  // The paragraph the owner was reading, resolved onto the new pagination. Only
  // the proportional remap below needs a page COUNT, so this works even when
  // the count is an estimate.
  if (pendingParagraphAnchor && currentSpineIndex == cachedSpineIndex) {
    if (const auto page = section->getPageForParagraphIndex(*pendingParagraphAnchor)) {
      LOG_DBG("ERS", "Reposition by paragraph %u: page %d -> %u", *pendingParagraphAnchor, section->currentPage, *page);
      if (static_cast<int>(*page) != section->currentPage) {
        section->currentPage = static_cast<int>(*page);
        changed = true;
      }
      pendingParagraphAnchor.reset();
      cachedChapterTotalPageCount = 0;  // consumed
      return changed;
    }
    // LUT absent or degenerate for this chapter — fall through to the estimate.
    LOG_DBG("ERS", "Paragraph %u did not resolve; using proportional remap", *pendingParagraphAnchor);
    pendingParagraphAnchor.reset();
  }
  // Only remap when the chapter actually re-paginated (e.g. after a settings change). A plain
  // resume has identical pagination, so section->pageCount == cachedChapterTotalPageCount and
  // nothing moves.
  if (currentSpineIndex == cachedSpineIndex && section->pageCount != cachedChapterTotalPageCount) {
    const float progress = static_cast<float>(section->currentPage) / static_cast<float>(cachedChapterTotalPageCount);
    int newPage = static_cast<int>(progress * static_cast<float>(section->pageCount));
    if (newPage < 0) newPage = 0;
    if (section->pageCount > 0 && newPage >= static_cast<int>(section->pageCount)) {
      newPage = section->pageCount - 1;
    }
    if (newPage != section->currentPage) {
      section->currentPage = newPage;
      changed = true;
    }
  }
  cachedChapterTotalPageCount = 0;  // consumed; don't read cached progress again
  return changed;
}

void EpubReaderActivity::clearDeferredReposition() {
  cachedChapterTotalPageCount = 0;
  pendingWordAnchor.reset();
  pendingParagraphAnchor.reset();
}

bool EpubReaderActivity::saveProgress(int spineIndex, int currentPage, int pageCount) {
  // Record the paragraph alongside the page so a later font/size change can land
  // on the same text rather than the same page number. Unavailable mid-build or
  // for a chapter with no <p> elements, in which case this writes the 6-byte form.
  int paragraphIndex = -1;
  int64_t wordAnchor = -1;
  if (section) {
    // Asked unconditionally, including mid-build: getProgressAnchorsForPage()
    // consults the in-RAM build LUT first, and progress is routinely saved while
    // the section is still building.
    std::optional<uint16_t> p;
    std::optional<uint32_t> a;
    section->getProgressAnchorsForPage(static_cast<uint16_t>(currentPage), p, a);
    if (p) paragraphIndex = static_cast<int>(*p);
    if (a) wordAnchor = static_cast<int64_t>(*a);
  }
  return EpubReaderUtils::saveProgress(*epub, spineIndex, currentPage, pageCount, paragraphIndex, wordAnchor);
}

namespace {
// Read-aloud capture: walk the display list of the page being shown and
// publish its logical text plus per-word rects over the HAL channel. Called
// only from renderContents — the one site that renders the DISPLAYED page —
// never from Page::render itself, which the idle prewarm also runs against
// the NEXT page ("scan only, no pixels") and which would capture the wrong
// text. On device readAloudCaptureWanted() is inline false and this whole
// function folds away. Contract: the simulator's src/ReadAloudChannel.h.
//
// The grouping itself — glue runs, hyphen joins, byte offsets, and the guards
// that keep a non-resident font from collapsing the page — lives in
// ReadAloudCapture.h so it can be host-tested (test/read_aloud_capture). This
// adapter only reads the display list and measures each token's advance.

// A line height to stamp on rects when the reader font is not resident, so a
// font-less page still yields rects with a real height instead of the
// zero-height sliver getLineHeight() returns for an absent font. Borrowed from
// a built-in reader face nearest the current point size: main.cpp registers
// those at boot and never evicts them (getReaderFontId() falls back to the same
// family), so this is a real height even when the SD reader font is gone.
int fallbackReaderLineHeight(const GfxRenderer& renderer) {
  struct BuiltinReader {
    uint8_t pt;
    int id;
  };
  static const BuiltinReader kBuiltins[] = {{12, LIBREFRANKLIN_READER_12_FONT_ID},
                                            {14, LIBREFRANKLIN_READER_14_FONT_ID},
                                            {16, LIBREFRANKLIN_READER_16_FONT_ID},
                                            {18, LIBREFRANKLIN_READER_18_FONT_ID}};
  const int wantPt = SETTINGS.fontPointSize;
  // Nearest built-in size that actually reports a height. OMIT_FONTS builds
  // register only the 14 pt cut, so a plain nearest-by-size pick could land on a
  // size that is not present and report 0 — skip those.
  int best = 0;
  int bestDelta = 1000;
  for (const auto& b : kBuiltins) {
    const int h = renderer.getLineHeight(b.id);
    if (h <= 0) continue;
    const int d = b.pt > wantPt ? b.pt - wantPt : wantPt - b.pt;
    if (d < bestDelta) {
      bestDelta = d;
      best = h;
    }
  }
  return best > 0 ? best : 24;  // 24 px: an absolute backstop if no built-in is resident
}

void captureReadAloudPage(const Page& page, const GfxRenderer& renderer, const int fontId, const int xOffset,
                          const int yOffset) {
  // Correctly always-true on a device build: HalGPIO::readAloudCaptureWanted()
  // is a hard `return false` in lib/hal/HalGPIO.h, by architecture -- capture
  // is a simulator/iOS-only feature, and this HAL entry point exists so the
  // firmware compiles the same code path on every platform. Not a bug.
  // cppcheck-suppress knownConditionTrueFalse
  if (!gpio.readAloudCaptureWanted()) return;

  // Flatten the display list into the pure grouping's inputs (PageTextCapture.h,
  // shared with whole-book Find so both read the same text).
  readaloud::PageCaptureScratch scratch;
  readaloud::flattenPage(page, renderer, fontId, xOffset, yOffset, scratch);
  const auto& lines = scratch.lines;

  readaloud::CaptureMetrics metrics;
  metrics.lineHeight = renderer.getLineHeight(fontId);
  metrics.spaceWidth = renderer.getSpaceWidth(fontId);
  metrics.fallbackLineHeight = fallbackReaderLineHeight(renderer);

  std::string text;
  std::vector<ReadAloudWordRect> rects;
  readaloud::buildCapture(lines.data(), lines.size(), metrics, text, rects);
  gpio.publishReadAloudPage(text.c_str(), text.size(), rects.data(), rects.size());
}

// The reading-usage ledger's page record. Same seam and same one-shot
// guarantee as captureReadAloudPage above -- renderContents IS the commitment
// that this page is the one being displayed -- and deliberately NOT folded
// into it: that function is gated on readAloudCaptureWanted() and does not run
// at all unless something is speaking, while this must run on every page.
//
// It is one walk of an already-laid-out element list with no measurement, no
// allocation past the two vectors it does not build, and no string work. A
// no-op on device: the publish below compiles to nothing (lib/hal/HalGPIO.h),
// but the WALK does not, so it is skipped there.
//
// THE SWITCH IS `SIMULATOR`, NOT `CROSSPOINT_EMULATED`. The latter reads like
// the right one and is a trap: it was DEFINED NOWHERE, so
// `#if CROSSPOINT_EMULATED == 0` was true on every build there has ever been.
// A guard written with it would compile this out in the simulator too, which
// is the one place it has to run, and nothing would say so. Its use in
// lib/hal/HalGPIO.h was deleted 2026-08-25 as vestigial; the simulator's own
// src/HalGPIO.h still tests it, so the trap is still live.
void publishReadingSample(const Page& page, const Epub& book, const int spineIndex, const int pageInSpine) {
#ifndef SIMULATOR
  (void)page;
  (void)book;
  (void)spineIndex;
  (void)pageInSpine;
#else
  pagemetrics::Counter counter;
  for (const auto& el : page.elements) {
    if (el->getTag() != TAG_PageLine) continue;
    const auto& line = static_cast<const PageLine&>(*el);
    const auto* block = line.getBlock();
    if (!block || !block->valid() || block->wordCount() == 0) continue;
    counter.beginLine();
    const uint16_t n = block->wordCount();
    for (uint16_t i = 0; i < n; i++) counter.addToken(block->wordText(i));
    counter.endLine();
  }
  const pagemetrics::Counts counts = counter.result();

  ReadingPageSample sample;
  sample.bookKey = readerBookKey(book.getPath());
  sample.spineIndex = static_cast<int32_t>(spineIndex);
  sample.pageInSpine = static_cast<int32_t>(pageInSpine);
  sample.format = "epub";
  sample.words = counts.words;
  sample.chars = counts.chars;
  sample.lines = counts.lines;
  sample.fontFamily = SETTINGS.sdFontFamilyName;
  sample.fontPointSize = SETTINGS.fontPointSize;
  sample.fontSizeSlot = SETTINGS.fontSizeSlot;
  sample.lineSpacing = SETTINGS.lineSpacing;
  sample.lineGridEnabled = SETTINGS.lineGridEnabled;
  sample.justifyThresholdChars = SETTINGS.justifyThresholdChars;
  sample.ligaturesEnabled = SETTINGS.ligaturesEnabled;
  sample.ligaturesOff = SETTINGS.ligaturesOff;
  sample.lineBreakMode = SETTINGS.hyphenationEnabled;
  sample.screenMargin = SETTINGS.screenMargin;
  gpio.publishReadingPage(sample);
#endif
}
}  // namespace

void EpubReaderActivity::renderContents(std::unique_ptr<Page> page, const int orientedMarginTop,
                                        const int orientedMarginRight, const int orientedMarginBottom,
                                        const int orientedMarginLeft) {
  const auto t0 = millis();
  const int fontId = SETTINGS.getReaderFontId();
  ImageBlock::clearRenderFailures();

  // Cap-ink trim, applied at PAINT time only: shift the whole page body up by
  // the line box's air above cap height, so the first line's cap ink lands
  // exactly at orientedMarginTop (viewable margin + screenMargin) with zero
  // ascent air. Pagination and the section caches never see this — the parser
  // still stacks full line boxes from y=0. 2026-08-22 layout exactness pass;
  // measured 9 px at 18 pt / 6 px at 12 pt in
  // crosspoint-simulator/docs/zen-page-margins.md §2b.
  const int paintMarginTop = orientedMarginTop - renderer.getCapInkTrim(fontId);

  // Read-aloud capture, before any pixel work: the page's element list is
  // already final here, and this function is the commitment that this page is
  // the one being displayed. Uses the SAME trimmed top as the paint passes
  // below, so highlight rects stay glued to the shifted glyphs.
  captureReadAloudPage(*page, renderer, fontId, orientedMarginLeft, paintMarginTop);

  // WHICH PAGE THIS IS, published beside the read-aloud capture and for the
  // same reason: this function IS the commitment that this page is the one
  // being displayed, and it is reached exactly once per displayed page. A no-op
  // on device; the simulator seeds its paper from it, so a page you turn back
  // to is the same sheet (crosspoint-simulator/docs/paper-defects.md).
  //
  // (spineIndex, pageInSpine) is the ordinal -- there is no book-cumulative
  // page number here, only the current Section's pagination, and pageCount is a
  // watermark rather than a count.
  gpio.publishReaderPageIdentity(readerBookKey(epub->getPath()), currentSpineIndex, section ? section->currentPage : 0);

  // ...and whether it is a TURNED page (a wide table turned clockwise, read by
  // turning the device counter-clockwise, [T-021]): an inline no-op on device; the iOS host rotates itself into
  // landscape while one is up. Every other path off the page publishes false
  // (onExit, the end of the book, a build error, the error screens and the
  // Indexing popups). Decided here, PUBLISHED below, after the page's first
  // displayBuffer: the host re-lays out within a millisecond of a change and
  // presents whatever frame it holds, so publishing before the render showed the
  // PREVIOUS page in the new presentation for as long as this one took to draw
  // -- on an iPad held landscape, an upright page turned sideways and fed to the
  // phosphor trail (crosspoint-simulator adversarial review 2026-10-04, finding 5).
  const bool turned = std::any_of(page->elements.begin(), page->elements.end(),
                                  [](const auto& el) { return el && el->getTag() == TAG_PageRotatedText; });
  bool turnedPublished = false;
  const auto publishTurned = [&]() {
    if (turnedPublished) return;
    turnedPublished = true;
    gpio.publishTurnedPage(turned);
  };

  // ...and how much text was on it, plus what it was set to. Beside the
  // identity for the same one-shot reason, a separate channel because it feeds
  // a file rather than the paper (crosspoint-simulator/docs/reading-experiments.md).
  publishReadingSample(*page, *epub, currentSpineIndex, section ? section->currentPage : 0);

  // The image pixel-cache RAM slot lives for exactly one page render (it feeds
  // the BW double-refresh and every grayscale band pass); release it on every
  // exit so nothing stays resident across page turns.
  struct PxcSlotGuard {
    ~PxcSlotGuard() { ImageBlock::releaseRenderCache(); }
  } pxcSlotGuard;

  // The next page drawn ahead while idle (plan 3.1, maybePrerenderNextPage):
  // when it is THIS page with this geometry, the BW frame is a copy and both
  // the scan and the BW render are skipped. Consumed either way -- a stale one
  // must never survive into a later page.
  const bool usePrerender = prerenderValid && prerenderBuf && prerenderGeneration == sectionGeneration && section &&
                            prerenderSpine == currentSpineIndex && prerenderPage == section->currentPage &&
                            prerenderFontId == fontId && prerenderMarginLeft == orientedMarginLeft &&
                            prerenderPaintTop == paintMarginTop && !renderer.isDisplayInverted();
  prerenderValid = false;
  lastPaintMarginLeft = orientedMarginLeft;
  lastPaintTop = paintMarginTop;
  lastPaintValid = true;

  // Font prewarm: scan pass accumulates text, then prewarm, then real render
  //
  // The scope lives to the END of this function, as it did before the
  // prerender: its destructor can free the SD fonts' per-page kern tables under
  // heap pressure (SdCardFont::resetStyleMiniData), and the BW and gray passes
  // below must draw with the kerning layout measured (P0/P1 sweep 2026-11-07).
  std::optional<FontCacheManager::PrewarmScope> scope;
  if (!usePrerender) {
    scope.emplace(renderer.getFontCacheManager()->createPrewarmScope());
    page->render(renderer, fontId, orientedMarginLeft, paintMarginTop);  // scan pass
    scope->endScanAndPrewarm();
  }
  const auto tPrewarm = millis();

  // Black & White images (upstream 5d1142c18): the page turns as plain B/W,
  // images dither in the B/W pass and text keeps its usual anti-aliasing.
  const bool imageGrayscale = SETTINGS.imageRendering != CrossPointSettings::IMAGES_DISPLAY_BW;
  struct DitherScope {
    GfxRenderer& renderer;
    ~DitherScope() { renderer.setDitherImagesInBw(false); }
  } ditherScope{renderer};
  renderer.setDitherImagesInBw(!imageGrayscale);
  const bool pageHasImages = imageGrayscale && page->hasImages();
  const bool pageHasImagesNeedingDecode = pageHasImages && page->hasImagesNeedingDecode();
  const bool manualRefreshPending = forcedRefreshPending;
  forcedRefreshPending = false;
  // The reader starts with zero here, which means the normal refresh cycle
  // would use a HALF refresh for its first page. Keep that same clean base for
  // image pages: their double-FAST path otherwise runs directly over the
  // retained frame after a silent restart (for example, when returning from
  // KOReader sync), leaving the old UI mixed with the image.
  const bool cleanImageBasePending = manualRefreshPending || pagesUntilFullRefresh <= 1;
  const bool needsTextGrayscale = SETTINGS.textAntiAliasing != CrossPointSettings::TEXT_AA_OFF;
  const bool needsAnyGrayscale = needsTextGrayscale || pageHasImages;
  // Pick the glyph-gray -> plane mapping for every grayscale pass below (text
  // only; drawBitmap's image mapping is fixed).
  renderer.setGrayscaleAaStrength(ReaderUtils::textAaStrength());
  // Dark mode antialiasing. The overlay waveform can only lift a BLACK pixel
  // toward gray (GlyphAaPlanes.h), so an inverted page has to leave its
  // antialiased glyph levels ON the black background rather than paint them
  // into the white ink. That changes what the BW base pass draws, which is only
  // safe while the overlay is genuinely coming — hence the flag is scoped to
  // this render and cleared on every exit, including the early ones.
  struct DarkAaScope {
    GfxRenderer& r;
    ~DarkAaScope() { r.setDarkModeAntiAliasing(false); }
  } darkAaScope{renderer};
  renderer.setDarkModeAntiAliasing(needsTextGrayscale && renderer.isDisplayInverted());
  const bool tiledGrayscale = needsAnyGrayscale && renderer.supportsStripGrayscale();
  // Whole-plane buffering only pays when the BW refresh genuinely runs async
  // underneath it; on blocking panels (X3) it would just spend ~50 KB for the
  // identical serial timing. Image pages take the blocking double-FAST path
  // below (no async refresh is ever started), so they'd spend the buffers with
  // nothing in flight to overlap.
  //
  // Deferred anti-aliasing (plan 2.2): a text-only page in light mode on a
  // strip-capable panel shows its BW frame and stops; the gray pass follows
  // once the page has rested (runDeferredGrayPass). Image pages keep their
  // immediate pipeline -- their double-FAST sequence and the forced HALF after
  // it are tuned around the gray pass following at once (#2190). Dark mode
  // keeps it too: its BW base pass already paints the AA levels for an overlay
  // that must then come (DarkAaScope above).
  const bool deferGray = tiledGrayscale && needsTextGrayscale && !pageHasImages && !renderer.isDisplayInverted();
  grayDeferred = false;  // whatever was pending belonged to the frame being replaced
  const bool overlapRefresh = tiledGrayscale && renderer.supportsAsyncRefresh() && !pageHasImages && !deferGray;

  if (pageHasImagesNeedingDecode) {
    page->renderWithImagePlaceholders(renderer, fontId, orientedMarginLeft, paintMarginTop);
    renderer.displayBuffer(HalDisplay::FAST_REFRESH);
    publishTurned();  // this page's first frame is on the glass
    renderer.clearScreen();
  }

  if (usePrerender) {
    memcpy(renderer.getFrameBuffer(), prerenderBuf, renderer.getBufferSize());
  } else {
    page->render(renderer, fontId, orientedMarginLeft, paintMarginTop);
  }
  const auto tBwRender = millis();

  if (pageHasImages) {
    // Double FAST_REFRESH with selective image blanking (pablohc's technique):
    // HALF_REFRESH sets particles too firmly for the grayscale LUT to adjust.
    // Instead, blank only the image area and do two fast refreshes.
    // Step 1: Display page with image area blanked (text appears, image area white)
    // Step 2: Re-render with images and display again (images appear clean)
    int16_t imgX, imgY, imgW, imgH;
    if (page->getImageBoundingBox(imgX, imgY, imgW, imgH)) {
      // Image pages intentionally bypass the regular refresh cadence. Preserve
      // a pending clean base before their double-FAST grayscale pipeline.
      //
      // The clean base is laid with the image area ALREADY blanked: one HALF
      // instead of HALF-then-FAST. The point of the double-FAST technique is
      // that the image itself arrives by FAST (a HALF sets its particles too
      // firmly for the gray LUT); a HALF of the page with the image area white
      // keeps that, and drops a whole ~500 ms waveform from every image page
      // that needed a clean base (docs/lag-reduction-plan-2026-11-07.md, F7).
      renderer.fillRect(imgX + orientedMarginLeft, imgY + paintMarginTop, imgW, imgH, false);
      renderer.displayBuffer(cleanImageBasePending ? HalDisplay::HALF_REFRESH : HalDisplay::FAST_REFRESH);

      // Re-render page content to restore images into the blanked area
      // Status bar is not re-rendered here to avoid reading stale dynamic values (e.g. battery %)
      page->render(renderer, fontId, orientedMarginLeft, paintMarginTop);
      renderer.displayBuffer(HalDisplay::FAST_REFRESH);
    } else {
      renderer.displayBuffer(HalDisplay::HALF_REFRESH);
    }
    // The image's own page is handled above and doesn't count toward the full
    // refresh cadence. But the grayscale pass below leaves gray charge in the
    // image region that a plain fast diff on the *next* page can't clear, so
    // text there ghosts gray (#2190). Force the next ordinary page onto the
    // HALF ghost-cleanup path, which drives every pixel to its target
    // regardless of residue.
    pagesUntilFullRefresh = 1;
  } else {
    // Async form: start the waveform and return so the grayscale plane rendering
    // below overlaps the panel's refresh time instead of following it.
    ReaderUtils::displayWithRefreshCycle(renderer, pagesUntilFullRefresh, overlapRefresh);
  }
  const auto tDisplay = millis();
  publishTurned();  // no-op when the placeholder pass above already did

  if (deferGray) {
    // Deferred anti-aliasing: the BW page above is the whole turn. The gray
    // pass runs later, from loop(), once the page has rested GRAY_DEFER_MS
    // with no input -- so flipping through pages costs one waveform per page
    // instead of two (docs/lag-reduction-plan-2026-11-07.md, plan 2.2). The BW
    // refresh was blocking (overlapRefresh is false here), so controller RAM
    // already holds the differential baseline the next page needs.
    grayDeferred = true;
    grayDeferredGeneration = sectionGeneration;
    grayDeferredSpine = currentSpineIndex;
    grayDeferredPage = section ? section->currentPage : -1;
    grayDeferredMarginLeft = orientedMarginLeft;
    grayDeferredPaintTop = paintMarginTop;
    grayDeferredFrameHash = renderer.frameHash();
    LOG_DBG("ERS", "Page render (gray deferred): prewarm=%lums bw_render=%lums display=%lums total=%lums",
            tPrewarm - t0, tBwRender - tPrewarm, tDisplay - tBwRender, millis() - t0);
    return;
  }
  renderGrayOverlay(*page, fontId, orientedMarginLeft, paintMarginTop, needsTextGrayscale, needsAnyGrayscale,
                    tiledGrayscale, overlapRefresh, {t0, tPrewarm, tBwRender, tDisplay});
}

// The anti-aliasing (gray) pass over a page whose BW frame is already on the
// glass and still in the framebuffer. Runs straight after the BW refresh, or
// later as the deferred pass (runDeferredGrayPass).
void EpubReaderActivity::renderGrayOverlay(Page& page, const int fontId, const int orientedMarginLeft,
                                           const int paintMarginTop, const bool needsTextGrayscale,
                                           const bool needsAnyGrayscale, const bool tiledGrayscale,
                                           const bool overlapRefresh, const GrayPassTimes& times) {
  const auto t0 = times.t0;
  const auto tPrewarm = times.tPrewarm;
  const auto tBwRender = times.tBwRender;
  const auto tDisplay = times.tDisplay;
  auto renderGrayscalePass = [&]() {
    if (needsTextGrayscale) {
      page.render(renderer, fontId, orientedMarginLeft, paintMarginTop);
    } else {
      page.renderImages(renderer, fontId, orientedMarginLeft, paintMarginTop);
    }
  };

  // Tiled grayscale: render each plane band-by-band, leaving the BW
  // framebuffer intact so no full-frame storeBwBuffer is needed; controller
  // RAM is re-synced from the live framebuffer afterward. The page is
  // re-rendered ceil(H/STRIP_ROWS) times per plane, but renderCharImpl culls
  // out-of-band glyphs before decode so the cost stays close to one render.
  // Both text (drawPixel) and images (DirectPixelWriter) honor the active
  // strip target. When the BW refresh above went out async, the plane
  // rendering below overlaps the panel's refresh time; only the controller
  // RAM writes wait for BUSY.
  if (tiledGrayscale) {
    constexpr int STRIP_ROWS = 80;
    const int gh = renderer.getDisplayHeight();
    const int gwBytes = renderer.getDisplayWidthBytes();
    const size_t planeBytes = static_cast<size_t>(gwBytes) * gh;

#if GFX_GRAY_PAIR
    // PSRAM planes (upstream d22703897): when PSRAM holds both, every gray pass
    // takes the buffered tier below -- the deferred pass too, which otherwise
    // re-renders the page once per 80-row band per plane -- and each plane is
    // one whole-height band. A failed allocation leaves grayPlanes null and
    // everything below runs as it did before.
    if (!grayPlanes || grayPlaneCapacity < planeBytes) {
      grayPlanes.reset();
      grayPlaneCapacity = 0;
      grayPlanes = HalMemory::allocatePsram(2 * planeBytes);
      if (grayPlanes) {
        grayPlaneCapacity = planeBytes;
      } else if (!grayPlanesFailLogged) {
        grayPlanesFailLogged = true;  // once per reader: LOG_ERR feeds the crash ring
        LOG_ERR("ERS", "PSRAM gray planes unavailable (%u bytes); using internal RAM",
                static_cast<unsigned>(2 * planeBytes));
      }
    }
    const int stripRows = grayPlanes ? gh : STRIP_ROWS;
#else
    const int stripRows = STRIP_ROWS;
#endif

    // Render one plane band-by-band into a whole-plane buffer without touching
    // the controller, so it can run while the refresh is still in flight.
    auto renderPlaneToBuffer = [&](const bool lsbPlane, uint8_t* buf) {
      renderer.setRenderMode(lsbPlane ? GfxRenderer::GRAYSCALE_LSB : GfxRenderer::GRAYSCALE_MSB);
      for (int y = 0; y < gh; y += stripRows) {
        const int rows = (gh - y < stripRows) ? (gh - y) : stripRows;
        renderer.beginStripTarget(buf + static_cast<size_t>(y) * gwBytes, y, rows);
        renderer.clearScreen(0x00);
        renderGrayscalePass();
        renderer.endStripTarget();
      }
    };

    // Tiered on heap pressure: two plane buffers hide both plane renders
    // inside the refresh wait; one hides the LSB render (its buffer is reused
    // for MSB after streaming); none falls back to the strip-scratch flow with
    // no overlap. Each buffer is only attempted when it leaves ~60 KB free so
    // the pass never starves concurrent allocations: the next page re-render
    // allocates through throwing std::string paths that abort() on OOM under
    // -fno-exceptions, so a plane buffer that "fits" but eats the render
    // headroom is worse than the strip fallback. Blocking panels skip the
    // buffers entirely (nothing to overlap).
    constexpr size_t PLANE_BUF_HEADROOM = 60000;
    // Free-heap alone ignores fragmentation: taking the largest block for a
    // plane can leave only slivers behind even when total headroom looks fine.
    // Require the block to fit the plane with 16 KB contiguous to spare, which
    // also keeps the advance-table batch scratch viable mid-render (same
    // rationale as BACKGROUND_BUILD_MIN_MAX_ALLOC).
    constexpr size_t PLANE_BUF_MAX_ALLOC_RESERVE = 16 * 1024;
    const auto planeBufFits = [planeBytes] {
      return ESP.getFreeHeap() >= planeBytes + PLANE_BUF_HEADROOM &&
             ESP.getMaxAllocHeap() >= planeBytes + PLANE_BUF_MAX_ALLOC_RESERVE;
    };
    uint8_t* lsbPlaneBuf = nullptr;
    uint8_t* msbPlaneBuf = nullptr;
#if GFX_GRAY_PAIR
    bool grayPair = false;
    if (grayPlanes) {
      lsbPlaneBuf = grayPlanes.get();
      msbPlaneBuf = grayPlanes.get() + planeBytes;
      // One render for both planes when only glyphs differ per plane. Image
      // pixels are chosen by render mode (drawBitmap, DirectPixelWriter), so a
      // page with images renders its planes apart, into the same buffers.
      grayPair = needsTextGrayscale && !page.hasImages();
    }
#endif
    auto internalLsb =
        (!lsbPlaneBuf && overlapRefresh && planeBufFits()) ? makeUniqueNoThrow<uint8_t[]>(planeBytes) : nullptr;
    auto internalMsb = (internalLsb && planeBufFits()) ? makeUniqueNoThrow<uint8_t[]>(planeBytes) : nullptr;
    if (internalLsb) {
      lsbPlaneBuf = internalLsb.get();
      msbPlaneBuf = internalMsb.get();
    }

    if (lsbPlaneBuf) {
#if GFX_GRAY_PAIR
      if (grayPair) {
        renderer.setRenderMode(GfxRenderer::GRAYSCALE_LSB);
        renderer.beginGrayPairTarget(lsbPlaneBuf, msbPlaneBuf, gh);
        renderer.clearScreen(0x00);
        renderGrayscalePass();
        renderer.endStripTarget();
      } else
#endif
      {
        renderPlaneToBuffer(true, lsbPlaneBuf);
        if (msbPlaneBuf) renderPlaneToBuffer(false, msbPlaneBuf);
      }
      const auto tGrayRender = millis();

      renderer.waitRefreshComplete();
      const auto tWait = millis();

      renderer.writeGrayscalePlaneStrip(true, lsbPlaneBuf, 0, gh);
      if (msbPlaneBuf) {
        renderer.writeGrayscalePlaneStrip(false, msbPlaneBuf, 0, gh);
      } else {
        renderPlaneToBuffer(false, lsbPlaneBuf);
        renderer.writeGrayscalePlaneStrip(false, lsbPlaneBuf, 0, gh);
      }
      const auto tGrayWrite = millis();

      renderer.setRenderMode(GfxRenderer::BW);
      renderer.displayGrayBuffer();
      const auto tGrayDisplay = millis();

      // BW framebuffer is intact; re-sync controller RAM for the next
      // differential page turn directly from it.
      renderer.cleanupGrayscaleWithFrameBuffer();
      const auto tEnd = millis();

      LOG_DBG("ERS",
              "Page render (tiled async): prewarm=%lums bw_render=%lums display=%lums gray_render=%lums "
              "wait=%lums gray_write=%lums gray_display=%lums cleanup=%lums total=%lums (planes buffered: %d)",
              tPrewarm - t0, tBwRender - tPrewarm, tDisplay - tBwRender, tGrayRender - tDisplay, tWait - tGrayRender,
              tGrayWrite - tWait, tGrayDisplay - tGrayWrite, tEnd - tGrayDisplay, tEnd - t0, msbPlaneBuf ? 2 : 1);
#if GFX_GRAY_PAIR
      // The Picco before/after line (docs/psram-render-2026-12-04.md). INF, so it
      // survives the release env's LOG_LEVEL=1.
      LOG_INF("ERS", "Gray timing: planes=%s gray_render=%lums total=%lums",
              grayPlanes ? (grayPair ? "psram-pair" : "psram") : "internal", tGrayRender - tDisplay, tEnd - t0);
#endif
    } else {
      // Per-strip scratch tier: blocking panels (X3) and the OOM fallback.
      // The strip writes below need the panel idle, so wait out any pending
      // async refresh first (no-op on blocking panels).
      auto scratch = makeUniqueNoThrow<uint8_t[]>(static_cast<size_t>(gwBytes) * STRIP_ROWS);
      renderer.waitRefreshComplete();
      if (!scratch) {
        LOG_ERR("ERS", "OOM: grayscale strip scratch (%d bytes); skipping AA this page", gwBytes * STRIP_ROWS);
        if (overlapRefresh) {
          // The BW refresh ran the shadow-free async path, so controller RAM's
          // differential baseline was never rebuilt. Even with AA skipped it must
          // be re-synced from the intact BW framebuffer, or the next differential
          // update diffs against stale contents.
          renderer.cleanupGrayscaleWithFrameBuffer();
        }
      } else {
        // Bands may be streamed in any order: X4 windows each via setRamArea,
        // X3 via PTL.
        renderer.setRenderMode(GfxRenderer::GRAYSCALE_LSB);
        for (int y = 0; y < gh; y += STRIP_ROWS) {
          const int rows = (gh - y < STRIP_ROWS) ? (gh - y) : STRIP_ROWS;
          renderer.beginStripTarget(scratch.get(), y, rows);
          renderer.clearScreen(0x00);
          renderGrayscalePass();
          renderer.endStripTarget();
          renderer.writeGrayscalePlaneStrip(true, scratch.get(), y, rows);
        }
        const auto tGrayLsb = millis();

        // MSB plane.
        renderer.setRenderMode(GfxRenderer::GRAYSCALE_MSB);
        for (int y = 0; y < gh; y += STRIP_ROWS) {
          const int rows = (gh - y < STRIP_ROWS) ? (gh - y) : STRIP_ROWS;
          renderer.beginStripTarget(scratch.get(), y, rows);
          renderer.clearScreen(0x00);
          renderGrayscalePass();
          renderer.endStripTarget();
          renderer.writeGrayscalePlaneStrip(false, scratch.get(), y, rows);
        }
        const auto tGrayMsb = millis();

        renderer.setRenderMode(GfxRenderer::BW);
        renderer.displayGrayBuffer();
        const auto tGrayDisplay = millis();

        // BW framebuffer is intact; re-sync controller RAM for the next
        // differential page turn directly from it.
        renderer.cleanupGrayscaleWithFrameBuffer();
        const auto tCleanup = millis();

        const auto tEnd = millis();
        LOG_DBG("ERS",
                "Page render (tiled): prewarm=%lums bw_render=%lums display=%lums gray_lsb=%lums "
                "gray_msb=%lums gray_display=%lums cleanup=%lums total=%lums",
                tPrewarm - t0, tBwRender - tPrewarm, tDisplay - tBwRender, tGrayLsb - tDisplay, tGrayMsb - tGrayLsb,
                tGrayDisplay - tGrayMsb, tCleanup - tGrayDisplay, tEnd - t0);
      }
    }
  } else {
    // Fallback path for a controller without strip support. grayscale rendering
    // TODO: Only do this if font supports it
    if (needsAnyGrayscale) {
      // Save the BW frame before the grayscale passes overwrite it, restore
      // after. Only needed when grayscale actually renders.
      if (!renderer.storeBwBuffer()) {
        LOG_ERR("ERS", "Failed to store BW buffer for grayscale render; skipping grayscale this page");
        const auto tEnd = millis();
        LOG_DBG("ERS", "Page render: prewarm=%lums bw_render=%lums display=%lums total=%lums", tPrewarm - t0,
                tBwRender - tPrewarm, tDisplay - tBwRender, tEnd - t0);
        return;
      }
      const auto tBwStore = millis();

      renderer.clearScreen(0x00);
      renderer.setRenderMode(GfxRenderer::GRAYSCALE_LSB);
      renderGrayscalePass();
      renderer.copyGrayscaleLsbBuffers();
      const auto tGrayLsb = millis();

      // Render and copy to MSB buffer
      renderer.clearScreen(0x00);
      renderer.setRenderMode(GfxRenderer::GRAYSCALE_MSB);
      renderGrayscalePass();
      renderer.copyGrayscaleMsbBuffers();
      const auto tGrayMsb = millis();

      // display grayscale part
      renderer.displayGrayBuffer();
      const auto tGrayDisplay = millis();
      renderer.setRenderMode(GfxRenderer::BW);
      renderer.restoreBwBuffer();
      const auto tBwRestore = millis();

      const auto tEnd = millis();
      LOG_DBG("ERS",
              "Page render: prewarm=%lums bw_render=%lums display=%lums bw_store=%lums "
              "gray_lsb=%lums gray_msb=%lums gray_display=%lums bw_restore=%lums total=%lums",
              tPrewarm - t0, tBwRender - tPrewarm, tDisplay - tBwRender, tBwStore - tDisplay, tGrayLsb - tBwStore,
              tGrayMsb - tGrayLsb, tGrayDisplay - tGrayMsb, tBwRestore - tGrayDisplay, tEnd - t0);
    } else {
      // No text AA and no images: BW frame already displayed above, no grayscale
      // to render, so no save/restore.
      const auto tEnd = millis();
      LOG_DBG("ERS", "Page render: prewarm=%lums bw_render=%lums display=%lums total=%lums", tPrewarm - t0,
              tBwRender - tPrewarm, tDisplay - tBwRender, tEnd - t0);
    }
  }
}

// The deferred half of a page turn (plan 2.2). Called from render() when loop()
// asked for it; returns false when the page it was deferred for is no longer
// the one on screen, in which case render() carries on with a normal render.
bool EpubReaderActivity::runDeferredGrayPass() {
  // The framebuffer must still hold exactly the BW page the pass was deferred
  // for -- a child screen, a popup or a polarity flip may have drawn since, and
  // then this render is for THAT (adversarial review 2026-11-07, finding 2).
  // Inverted: the overlay cannot apply (FreeInkDisplay::displayGrayBuffer).
  if (!grayDeferred || !section || sectionGeneration != grayDeferredGeneration ||
      currentSpineIndex != grayDeferredSpine || section->currentPage != grayDeferredPage ||
      renderer.isDisplayInverted() || renderer.frameHash() != grayDeferredFrameHash) {
    grayDeferred = false;
    return false;
  }
  grayDeferred = false;
  auto page = section->loadPage(grayDeferredPage);
  if (!page) return false;
  const auto t0 = millis();
  const int fontId = SETTINGS.getReaderFontId();
  // Prewarm THIS page again: whatever ran since the BW frame (a cache reset
  // under heap pressure, any other page's scan) may have changed the glyph and
  // kern caches, and the gray planes must kern exactly as the BW frame did.
  // A Black & White image page can defer its text gray (it does not count as an
  // image page then); its images must stay out of the gray planes here too.
  struct DitherScope {
    GfxRenderer& renderer;
    ~DitherScope() { renderer.setDitherImagesInBw(false); }
  } ditherScope{renderer};
  renderer.setDitherImagesInBw(SETTINGS.imageRendering == CrossPointSettings::IMAGES_DISPLAY_BW);
  auto scope = renderer.getFontCacheManager()->createPrewarmScope();
  page->render(renderer, fontId, grayDeferredMarginLeft, grayDeferredPaintTop);  // scan pass
  scope.endScanAndPrewarm();
  renderer.setGrayscaleAaStrength(ReaderUtils::textAaStrength());
  renderGrayOverlay(*page, fontId, grayDeferredMarginLeft, grayDeferredPaintTop, /*needsTextGrayscale=*/true,
                    /*needsAnyGrayscale=*/true, /*tiledGrayscale=*/true, /*overlapRefresh=*/false, {t0, t0, t0, t0});
  LOG_DBG("ERS", "Deferred gray pass: spine %d page %d in %lums", currentSpineIndex, section->currentPage,
          millis() - t0);
  return true;
}

// Plan 3.1 (docs/lag-reduction-plan-2026-11-07.md): on a board with PSRAM, draw
// the next page's BW frame while the reader rests, so the turn to it is a 48 KB
// copy instead of a scan pass and a render. Text pages only -- an image page's
// pipeline decodes and refreshes in stages -- and light mode only, whose BW base
// pass does not depend on the AA overlay. Runs on the loop task under the
// RenderLock, after the idle prewarm has loaded the page's glyphs.
void EpubReaderActivity::maybePrerenderNextPage() {
  constexpr unsigned long PRERENDER_IDLE_MS = 450;  // after IDLE_PREWARM_DEBOUNCE_MS
  if (!lastPaintValid || grayDeferred || grayPassRequested || !renderer.hasFrameBuffer() || touchActiveNow() ||
      renderer.isDisplayInverted() || lastRenderCompleteMs == 0 ||
      millis() - lastRenderCompleteMs <= PRERENDER_IDLE_MS) {
    return;
  }
  // Tried, never waited for, and taken before `section` is read (the idle
  // prewarm in loop() says why).
  RenderLock lock(RenderLock::Mode::Try);
  if (!lock.ownsLock() || !section) return;
  const int next = section->currentPage + 1;
  if (next >= static_cast<int>(section->pageCount)) return;
  const int fontId = SETTINGS.getReaderFontId();
  // One attempt per key, valid or not (an image page is attempted and skipped).
  if (prerenderGeneration == sectionGeneration && prerenderSpine == currentSpineIndex && prerenderPage == next &&
      prerenderFontId == fontId && prerenderMarginLeft == lastPaintMarginLeft && prerenderPaintTop == lastPaintTop) {
    return;
  }
  if (!prerenderTried) {
    prerenderTried = true;
#ifdef SIMULATOR
    // The simulator has no PSRAM to fail on; opt in to exercise the path.
    if (std::getenv("CROSSPOINT_SIM_PRERENDER")) {
      prerenderBuf = static_cast<uint8_t*>(malloc(renderer.getBufferSize()));
    }
#else
    prerenderBuf = static_cast<uint8_t*>(heap_caps_malloc(renderer.getBufferSize(), MALLOC_CAP_SPIRAM));
#endif
    LOG_DBG("ERS", "Next-page prerender %s", prerenderBuf ? "on (PSRAM)" : "off (no PSRAM)");
  }
  if (!prerenderBuf) return;
  prerenderValid = false;
  prerenderGeneration = sectionGeneration;
  prerenderSpine = currentSpineIndex;
  prerenderPage = next;
  prerenderFontId = fontId;
  prerenderMarginLeft = lastPaintMarginLeft;
  prerenderPaintTop = lastPaintTop;
  const auto page = section->loadPage(next);
  if (!page || page->hasImages()) return;
  const auto t0 = millis();
  renderer.beginStripTarget(prerenderBuf, 0, renderer.getDisplayHeight());
  renderer.clearScreen();
  page->render(renderer, fontId, lastPaintMarginLeft, lastPaintTop);
  renderer.endStripTarget();
  prerenderValid = true;
  LOG_DBG("ERS", "Prerendered page %d in %lums", next, millis() - t0);
}

void EpubReaderActivity::freePrerender() {
  prerenderValid = false;
  if (!prerenderBuf) return;
#ifdef SIMULATOR
  free(prerenderBuf);
#else
  heap_caps_free(prerenderBuf);
#endif
  prerenderBuf = nullptr;
}

void EpubReaderActivity::navigateToHref(const std::string& hrefStr, const bool savePosition) {
  if (!epub) return;

  // Push current position onto saved stack
  if (savePosition && section && footnoteDepth < MAX_FOOTNOTE_DEPTH) {
    savedPositions[footnoteDepth] = {currentSpineIndex, section->currentPage};
    footnoteDepth++;
    LOG_DBG("ERS", "Saved position [%d]: spine %d, page %d", footnoteDepth, currentSpineIndex, section->currentPage);
  }

  // Extract fragment anchor (e.g. "#note1" or "chapter2.xhtml#note1")
  std::string anchor;
  const auto hashPos = hrefStr.find('#');
  if (hashPos != std::string::npos && hashPos + 1 < hrefStr.size()) {
    anchor = hrefStr.substr(hashPos + 1);
  }

  // Check for same-file anchor reference (#anchor only)
  bool sameFile = !hrefStr.empty() && hrefStr[0] == '#';

  int targetSpineIndex;
  if (sameFile) {
    targetSpineIndex = currentSpineIndex;
  } else {
    targetSpineIndex = epub->resolveHrefToSpineIndex(hrefStr);
  }

  if (targetSpineIndex < 0) {
    LOG_DBG("ERS", "Could not resolve href: %s", hrefStr.c_str());
    if (savePosition && footnoteDepth > 0) footnoteDepth--;  // undo push
    return;
  }

  {
    RenderLock lock(*this);
    clearDeferredReposition();
    pendingAnchor = std::move(anchor);
    currentSpineIndex = targetSpineIndex;
    nextPageNumber = 0;
    section.reset();
  }
  requestUpdate();
  LOG_DBG("ERS", "Navigated to spine %d for href: %s", targetSpineIndex, hrefStr.c_str());
}

void EpubReaderActivity::restoreSavedPosition() {
  if (footnoteDepth <= 0) return;
  footnoteDepth--;
  const auto& pos = savedPositions[footnoteDepth];
  LOG_DBG("ERS", "Restoring position [%d]: spine %d, page %d", footnoteDepth, pos.spineIndex, pos.pageNumber);

  {
    RenderLock lock(*this);
    clearDeferredReposition();
    currentSpineIndex = pos.spineIndex;
    nextPageNumber = pos.pageNumber;
    section.reset();
  }
  requestUpdate();
}
