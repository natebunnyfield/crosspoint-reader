#include "SdCardFont.h"

#include <HalStorage.h>
#include <Logging.h>
#include <Memory.h>
#include <Utf8.h>

#include <algorithm>
#include <climits>
#include <cstring>
#include <memory>

#include "EpdFontFamily.h"
#include "MissingGlyphLedger.h"
#include "SpacedSignWhite.h"

// The bytes a glyph's bitmap MUST hold for its declared geometry at the
// font's bit depth. A card-side .cpfont is untrusted input (a Wi-Fi peer can
// PUT one through WebDAV), and the renderer decodes width*height pixels out
// of a dataLength-sized buffer without ever consulting dataLength: a glyph
// declaring 255x255 with a 1-byte bitmap read ~16 KB past its allocation
// (ASan, crafted-input hunt 2026-09-04). The build-time check in
// scripts/verify_compression.py never sees a file that arrived on the card.
//
// EXACTLY that many, not at least (upstream c1d99e569): the converter writes
// each bitmap packed with no padding (fontconvert_sdcard.py, data_length =
// len(packed)), so any other length is a corrupt entry, e.g. from an
// interrupted copy. A too-LARGE length used to pass here and then ask for a
// huge bitmap buffer or read the neighbors' bytes as pixels.
static bool glyphGeometryFitsData(const EpdGlyph& g, const bool is2Bit) {
  const uint32_t pixels = static_cast<uint32_t>(g.width) * g.height;
  const uint32_t needed = is2Bit ? (pixels * 2u + 7u) / 8u : (pixels + 7u) / 8u;
  return g.dataLength == needed;
}

static_assert(sizeof(EpdGlyph) == 16, "EpdGlyph must be 16 bytes to match .cpfont file layout");
static_assert(sizeof(EpdUnicodeInterval) == 12, "EpdUnicodeInterval must be 12 bytes to match .cpfont file layout");
static_assert(sizeof(EpdKernClassEntry) == 3, "EpdKernClassEntry must be 3 bytes to match .cpfont file layout");
static_assert(sizeof(EpdLigaturePair) == 8, "EpdLigaturePair must be 8 bytes to match .cpfont file layout");

namespace {

// FNV-1a hash for content-based font ID generation
constexpr uint32_t FNV_OFFSET = 2166136261u;
constexpr uint32_t FNV_PRIME = 16777619u;

uint32_t fnv1a(const uint8_t* data, size_t len, uint32_t hash = FNV_OFFSET) {
  for (size_t i = 0; i < len; i++) {
    hash ^= data[i];
    hash *= FNV_PRIME;
  }
  return hash;
}

// .cpfont magic bytes
constexpr char CPFONT_MAGIC[8] = {'C', 'P', 'F', 'O', 'N', 'T', '\0', '\0'};
// CPFONT_VERSION is a #define in SdCardFont.h. It was a #define so it could be
// stringified into FONT_MANIFEST_URL; that URL went with the device-side font
// download (removed 2026-08-10) and the #define is kept only because the
// build tooling's copy in cpfont_version.py must be able to match it.
constexpr uint32_t HEADER_SIZE = 32;
constexpr uint32_t STYLE_TOC_ENTRY_SIZE = 32;

// Helper to read little-endian values from byte buffer
inline uint16_t readU16(const uint8_t* p) { return p[0] | (p[1] << 8); }
inline int16_t readI16(const uint8_t* p) { return static_cast<int16_t>(p[0] | (p[1] << 8)); }
inline uint32_t readU32(const uint8_t* p) { return p[0] | (p[1] << 8) | (p[2] << 16) | (p[3] << 24); }

// Walks a null-terminated UTF-8 string and appends each unique codepoint to
// codepoints[0..cpCount-1] via O(n²) dedup.  Returns true if the buffer
// reached maxCount (cap hit), false if all codepoints fit.
bool collectUniqueCodepoints(const char* text, uint32_t* codepoints, uint32_t& cpCount, uint32_t maxCount) {
  const unsigned char* p = reinterpret_cast<const unsigned char*>(text);
  while (*p) {
    uint32_t cp = utf8NextCodepoint(&p);
    if (cp == 0) break;
    bool found = false;
    for (uint32_t i = 0; i < cpCount; i++) {
      if (codepoints[i] == cp) {
        found = true;
        break;
      }
    }
    if (!found) {
      if (cpCount >= maxCount) return true;
      codepoints[cpCount++] = cp;
    }
  }
  return false;
}

const char* asCStr(const std::string& s) { return s.c_str(); }
const char* asCStr(const char* s) { return s; }

// resetStyleMiniData retention bounds (see the PerStyle comment in the header).
constexpr size_t MINI_RETAIN_MIN_FREE_HEAP = 40 * 1024;
// The companion floor on the LARGEST OBTAINABLE BLOCK. Free heap alone is the
// wrong question on a fragmented device -- what fails is always a contiguous
// request. Set just above the biggest thing this subsystem asks for after the
// framebuffer chunks (the ~10.7 KB mini bitmap arena for Edgar at 18 pt), so
// retention stops as soon as the heap can no longer serve a rebuild.
constexpr size_t MINI_RETAIN_MIN_MAX_ALLOC = 12 * 1024;
constexpr uint8_t MINI_UNDERUSE_RUNS_BEFORE_FREE = 3;
// Working headroom left outside the mini bitmap arena's single contiguous block.
constexpr uint32_t PREWARM_MAX_ALLOC_RESERVE = 4 * 1024;

// Keep-if-fits buffer reuse: only reallocate when the needed size exceeds the
// current capacity. Freeing + reallocating slightly different sizes every page
// turn punches non-coalescing holes in the heap (the freed block rarely fits the
// next page's need), eroding the largest contiguous block all session. With
// reuse, capacities converge on the book's max page after a few turns and page
// turns stop touching the allocator. Only three small instantiations exist
// (interval/glyph/byte arrays), so template bloat is negligible.
// Interval tables are shared by content across every loaded SdCardFont (upstream 4663d1774). The
// styles of one file and the sizes of one family almost always cover the same codepoints, and on a
// broad CJK font each copy is tens of KB (48 KB for a 4000-interval table above the BMP). Fonts
// load and unload on the main loop task only (SdCardFontSystem::ensureLoaded and the activities
// that call it), as SdCardFontManager's own font maps do, so the registry takes no lock.
struct SharedIntervals {
  const void* table = nullptr;
  uint32_t count = 0;
  bool bmp16 = false;
  uint16_t refs = 0;
};
constexpr size_t MAX_SHARED_INTERVALS = 16;
SharedIntervals sharedIntervals[MAX_SHARED_INTERVALS];

template <typename T, typename CapT>
bool ensureArrayCapacity(T*& buf, CapT& capacity, const uint32_t needed) {
  if (buf && capacity >= needed) return true;
  delete[] buf;
  buf = new (std::nothrow) T[needed > 0 ? needed : 1];
  capacity = buf ? static_cast<CapT>(needed) : 0;
  return buf != nullptr;
}

}  // namespace

SdCardFont::~SdCardFont() { freeAll(); }

// --- Per-style free/cleanup ---

void SdCardFont::freeStyleMiniData(PerStyle& s) {
  delete[] s.miniIntervals;
  s.miniIntervals = nullptr;
  delete[] s.miniGlyphs;
  s.miniGlyphs = nullptr;
  delete[] s.miniBitmap;
  s.miniBitmap = nullptr;
  s.miniIntervalCount = 0;
  s.miniGlyphCount = 0;
  s.miniIntervalCapacity = 0;
  s.miniGlyphCapacity = 0;
  s.miniBitmapCapacity = 0;
  s.miniBitmapUsed = 0;
  s.miniUnderuseRuns = 0;
  freeStyleMiniKern(s);
  memset(&s.miniData, 0, sizeof(s.miniData));
  s.epdFont.data = &s.stubData;
}

void SdCardFont::resetStyleMiniData(PerStyle& s) {
  // Retention is a bet that the next scope needs similar data. Don't hold it
  // when the heap is tight: the arenas are rebuildable for one page's worth of
  // allocations, and this floor keeps retained fonts out of the way of section
  // builds and the render path's own floors.
  //
  // Both metrics, not just free heap. The resource that actually fails is a
  // CONTIGUOUS block: this device can sit at ~100 KB free with an 11 KB largest
  // block, which is the state clearPersistentCache's own device measurement
  // below describes, and a free-heap floor never trips there. The background
  // build gate already tests free AND max-alloc; this one did not.
  if (ESP.getFreeHeap() < MINI_RETAIN_MIN_FREE_HEAP || ESP.getMaxAllocHeap() < MINI_RETAIN_MIN_MAX_ALLOC) {
    freeStyleMiniData(s);
    return;
  }
  // Data (intervals/glyphs/bitmaps/kern) deliberately survives the scope: the
  // next prewarm subset-checks against it, which is what lets the idle prewarm
  // of page N+1 serve the actual page turn with zero SD reads.
}

// Defined below, next to the mini-kern builder that is its other caller.
static uint8_t miniLookupKernClass(const EpdKernClassEntry* entries, uint16_t count, uint32_t cp);

void SdCardFont::freeStyleKernLigatureData(PerStyle& s) {
  delete[] s.kernClassAscii;
  s.kernClassAscii = nullptr;
  delete[] s.kernLeftClasses;
  s.kernLeftClasses = nullptr;
  delete[] s.kernRightClasses;
  s.kernRightClasses = nullptr;
  delete[] s.ligaturePairs;
  s.ligaturePairs = nullptr;
  s.kernLigLoaded = false;
  // Both font-data views alias ligaturePairs directly (the stub always, retained miniData
  // when the hysteresis kept it), so clear the mirrors with the array or they dangle. They
  // are re-pointed by the next loadStyleKernLigatureData / applyKernLigaturePointers; until
  // then renders simply see no ligatures.
  s.stubData.ligaturePairs = nullptr;
  s.stubData.ligaturePairCount = 0;
  s.miniData.ligaturePairs = nullptr;
  s.miniData.ligaturePairCount = 0;
}

void SdCardFont::freeStyleMiniKern(PerStyle& s) {
  delete[] s.miniKernLeftClasses;
  s.miniKernLeftClasses = nullptr;
  delete[] s.miniKernRightClasses;
  s.miniKernRightClasses = nullptr;
  delete[] s.miniKernMatrix;
  s.miniKernMatrix = nullptr;
  s.miniKernLeftEntryCount = 0;
  s.miniKernRightEntryCount = 0;
  s.miniKernLeftClassCount = 0;
  s.miniKernRightClassCount = 0;
  s.miniKernLeftCapacity = 0;
  s.miniKernRightCapacity = 0;
  s.miniKernMatrixCapacity = 0;
  s.miniKernBuilt = false;
}

void SdCardFont::freeStyleMeasureKern(PerStyle& s) {
  delete[] s.measureKernRowClasses;
  s.measureKernRowClasses = nullptr;
  delete[] s.measureKernRows;
  s.measureKernRows = nullptr;
  s.measureKernRowCount = 0;
  s.measureKernRowCapacity = 0;
}

void SdCardFont::releaseIntervals(PerStyle& s) {
  const void* table = s.intervalsAreBmp16 ? static_cast<const void*>(s.bmpIntervals) : s.fullIntervals;
  // A table the full registry could not take is this style's alone.
  bool lastReference = true;
  for (auto& entry : sharedIntervals) {
    if (!table || entry.table != table) continue;
    lastReference = --entry.refs == 0;
    if (lastReference) entry = SharedIntervals{};
    break;
  }
  if (lastReference) {
    delete[] s.fullIntervals;
    delete[] s.bmpIntervals;
  }
  s.fullIntervals = nullptr;
  s.bmpIntervals = nullptr;
}

void SdCardFont::freeStyleAll(PerStyle& s) {
  freeStyleMiniData(s);
  // The table may be shared with other styles and other loaded fonts; the last reference frees it.
  releaseIntervals(s);
  s.intervalsAreBmp16 = false;
  freeStyleKernLigatureData(s);
  freeStyleMeasureKern(s);
}

// --- Global free/cleanup ---

void SdCardFont::releaseResidentCaches() {
#if defined(BOARD_HAS_PSRAM) || defined(CROSSPOINT_FORCE_PSRAM_RENDER)
  bitmapReadBuffer_.reset();
#endif
  clearOverflow();
  clearPersistentCache();
  for (uint8_t i = 0; i < MAX_STYLES; i++) {
    if (!hasStyle(i)) continue;
    freeStyleMiniData(styleData(i));  // also frees mini kern and restores the stub EpdFontData
    freeStyleKernLigatureData(styleData(i));
    applyGlyphMissCallback(i);  // keep the on-demand miss path alive on the stub
  }
}

void SdCardFont::freeAll() {
#if defined(BOARD_HAS_PSRAM) || defined(CROSSPOINT_FORCE_PSRAM_RENDER)
  bitmapReadBuffer_.reset();
#endif
  clearOverflow();
  clearPersistentCache();
  for (uint8_t i = 0; i < styleCount_; i++) {
    freeStyleAll(styles_[i]);
  }
  styles_.reset();
  memset(styleSlots_, 0, sizeof(styleSlots_));
  styleCount_ = 0;
  contentHash_ = 0;
  loaded_ = false;
}

void SdCardFont::clearOverflow() {
  for (uint32_t i = 0; i < overflowCount_; i++) {
    delete[] overflow_[i].bitmap;
    overflow_[i].bitmap = nullptr;
    overflow_[i].codepoint = 0;
    overflow_[i].lastUse = 0;
  }
  overflowCount_ = 0;
  overflowUseTick_ = 0;
  overflowLoadsSinceClear_ = 0;
}

// --- Per-style kern/ligature ---

void SdCardFont::applyKernLigaturePointers(PerStyle& s, EpdFontData& data) const {
  // Kern data uses the per-page mini tables (renumbered class IDs). The full
  // kern matrix is never resident — see PerStyle::miniKernMatrix comment.
  data.kernLeftClasses = s.miniKernLeftClasses;
  data.kernRightClasses = s.miniKernRightClasses;
  // Packed class maps and dense matrix, as stored in the .cpfont and mapped in place; the split
  // and sparse forms are built-in only. Set explicitly rather than relying on the caller's
  // initialisation: getKerning() picks the representation by which pointer is non-null.
  data.kernLeftCodepoints = nullptr;
  data.kernLeftClassIds = nullptr;
  data.kernRightCodepoints = nullptr;
  data.kernRightClassIds = nullptr;
  data.kernRowOffsets = nullptr;
  data.kernSparseCols = nullptr;
  data.kernSparseValues = nullptr;
  data.kernMatrix = s.miniKernMatrix;
  data.kernLeftEntryCount = s.miniKernLeftEntryCount;
  data.kernRightEntryCount = s.miniKernRightEntryCount;
  data.kernLeftClassCount = s.miniKernLeftClassCount;
  data.kernRightClassCount = s.miniKernRightClassCount;
  // Ligatures are small (typically < 1KB) so they stay resident.
  data.ligaturePairs = s.ligaturePairs;
  data.ligaturePairCount = s.header.ligaturePairCount;
}

bool SdCardFont::loadStyleKernLigatureData(PerStyle& s) {
  if (s.kernLigLoaded) return true;
  bool hasKern = s.header.kernLeftEntryCount > 0;
  bool hasLig = s.header.ligaturePairCount > 0;
  if (!hasKern && !hasLig) {
    s.kernLigLoaded = true;
    return true;
  }

  HalFile file;
  if (!Storage.openFileForRead("SDCF", filePath_, file)) {
    LOG_ERR("SDCF", "Failed to open .cpfont for kern/lig: %s", filePath_);
    return false;
  }

  if (hasKern) {
    // Load only the small class-lookup tables (~3KB each). The full matrix
    // (~36KB contiguous for Literata) is built per-page from SD in
    // buildMiniKernMatrix().
    s.kernLeftClasses = new (std::nothrow) EpdKernClassEntry[s.header.kernLeftEntryCount];
    s.kernRightClasses = new (std::nothrow) EpdKernClassEntry[s.header.kernRightEntryCount];

    if (!s.kernLeftClasses || !s.kernRightClasses) {
      LOG_ERR("SDCF", "Failed to allocate kern classes (%u+%u bytes)", s.header.kernLeftEntryCount * 3u,
              s.header.kernRightEntryCount * 3u);
      freeStyleKernLigatureData(s);
      return false;
    }

    if (!file.seekSet(s.kernLeftFileOffset)) {
      LOG_ERR("SDCF", "Failed to seek to kern data");
      freeStyleKernLigatureData(s);
      return false;
    }
    size_t leftSz = s.header.kernLeftEntryCount * sizeof(EpdKernClassEntry);
    size_t rightSz = s.header.kernRightEntryCount * sizeof(EpdKernClassEntry);
    if (file.read(reinterpret_cast<uint8_t*>(s.kernLeftClasses), leftSz) != static_cast<int>(leftSz) ||
        file.read(reinterpret_cast<uint8_t*>(s.kernRightClasses), rightSz) != static_cast<int>(rightSz)) {
      LOG_ERR("SDCF", "Failed to read kern classes");
      freeStyleKernLigatureData(s);
      return false;
    }

    // VALIDATE EVERY CLASS ID BEFORE ANYTHING CACHES OR INDEXES WITH IT.
    //
    // The classId byte comes straight off the card and was never checked
    // against the declared class counts. The sanity block later covers the
    // interval, glyph and entry counts only. A right-class id of 255 against
    // kernRightClassCount = 1 read 253 bytes past a 1-byte heap allocation --
    // reproduced under ASan at two sites, measureKernRows[lo*rowBytes + rc-1]
    // and rowBuf[newToOldRight[newR]-1]. A bad LEFT id additionally aims the
    // row seeks at arbitrary file offsets: in-bounds, but silently wrong
    // kerning.
    //
    // Ids are 1-based (0 means "no class"), so the bound is <= count. Refusing
    // the whole font is right: a kern table that indexes outside itself is not
    // something to render half of, and every caller already handles a failed
    // load by falling back to a built-in face.
    for (uint32_t i = 0; i < s.header.kernLeftEntryCount; i++) {
      if (s.kernLeftClasses[i].classId > s.header.kernLeftClassCount) {
        LOG_ERR("SDCF", "Kern left class id %u exceeds declared count %u", s.kernLeftClasses[i].classId,
                s.header.kernLeftClassCount);
        freeStyleKernLigatureData(s);
        return false;
      }
    }
    for (uint32_t i = 0; i < s.header.kernRightEntryCount; i++) {
      if (s.kernRightClasses[i].classId > s.header.kernRightClassCount) {
        LOG_ERR("SDCF", "Kern right class id %u exceeds declared count %u", s.kernRightClasses[i].classId,
                s.header.kernRightClassCount);
        freeStyleKernLigatureData(s);
        return false;
      }
    }

    // ASCII shortcut for getMeasureKern (see SdCardFont.h). Failing to allocate
    // it is not an error: the lookups fall back to the binary search.
    s.kernClassAscii = new (std::nothrow) uint8_t[256];
    if (s.kernClassAscii) {
      for (uint32_t cp = 0; cp < 128; cp++) {
        s.kernClassAscii[cp] = miniLookupKernClass(s.kernLeftClasses, s.header.kernLeftEntryCount, cp);
        s.kernClassAscii[128 + cp] = miniLookupKernClass(s.kernRightClasses, s.header.kernRightEntryCount, cp);
      }
    }
  }

  if (hasLig) {
    s.ligaturePairs = new (std::nothrow) EpdLigaturePair[s.header.ligaturePairCount];
    if (!s.ligaturePairs) {
      LOG_ERR("SDCF", "Failed to allocate ligature pairs");
      freeStyleKernLigatureData(s);
      return false;
    }
    if (!file.seekSet(s.ligatureFileOffset)) {
      LOG_ERR("SDCF", "Failed to seek to ligature data");
      freeStyleKernLigatureData(s);
      return false;
    }
    size_t sz = s.header.ligaturePairCount * sizeof(EpdLigaturePair);
    if (file.read(reinterpret_cast<uint8_t*>(s.ligaturePairs), sz) != static_cast<int>(sz)) {
      LOG_ERR("SDCF", "Failed to read ligature pairs");
      freeStyleKernLigatureData(s);
      return false;
    }
  }

  s.kernLigLoaded = true;

  // Make ligatures visible to the stub (used when no mini data built yet).
  // Kern stays nullptr on the stub — it is only wired in miniData via
  // applyKernLigaturePointers() after buildMiniKernMatrix() runs.
  s.stubData.ligaturePairs = s.ligaturePairs;
  s.stubData.ligaturePairCount = s.header.ligaturePairCount;

  LOG_DBG("SDCF", "Kern classes + lig loaded: kernL=%u, kernR=%u, ligs=%u", s.header.kernLeftEntryCount,
          s.header.kernRightEntryCount, s.header.ligaturePairCount);
  return true;
}

// --- Per-page mini kern matrix ---

// Local copy of EpdFont.cpp's lookupKernClass (that one is file-static there).
// Returns the 1-based class ID for `cp`, or 0 if the codepoint has no kerning class.
static uint8_t miniLookupKernClass(const EpdKernClassEntry* entries, uint16_t count, uint32_t cp) {
  if (!entries || count == 0 || cp > 0xFFFF) return 0;
  const auto target = static_cast<uint16_t>(cp);
  const auto* end = entries + count;
  const auto it =
      std::lower_bound(entries, end, target, [](const EpdKernClassEntry& e, uint16_t v) { return e.codepoint < v; });
  return (it != end && it->codepoint == target) ? it->classId : 0;
}

// Build a small per-page kern matrix containing ONLY the (leftClass, rightClass)
// pairs reachable from codepoints in the current text. Class IDs are renumbered
// to a dense 1..N range so the resulting matrix is usedLeft × usedRight (typical
// Latin page: ~25×25 bytes) instead of the font's full ~180×200 (~36KB).
//
// Correctness: EpdFont::getKerning only touches `kernLeftClasses` /
// `kernRightClasses` / `kernMatrix` / the count fields — we swap all of them to
// the mini versions together in applyKernLigaturePointers, so a codepoint not
// on this page simply returns class 0 (no kerning), which was the pre-existing
// behavior for any codepoint outside the kern classes.
bool SdCardFont::buildMiniKernMatrix(PerStyle& s, const uint32_t* codepoints, uint32_t cpCount) {
  // No freeStyleMiniKern here: it zeroed the capacities, which forced the
  // ensureArrayCapacity calls below to reallocate every page and defeated the
  // buffer reuse. prewarmStyle is the only caller and the success path
  // overwrites the contents and all four counts, so keeping the buffers is
  // safe. The early returns zero the counts (buffers kept) so a page with no
  // applicable kern pairs kerns as none instead of through the previous
  // page's tables.
  const auto resetMiniKernCounts = [&s]() {
    s.miniKernLeftEntryCount = 0;
    s.miniKernRightEntryCount = 0;
    s.miniKernLeftClassCount = 0;
    s.miniKernRightClassCount = 0;
  };
  if (!s.kernLeftClasses || !s.kernRightClasses || s.header.kernLeftEntryCount == 0 ||
      s.header.kernRightEntryCount == 0) {
    resetMiniKernCounts();
    return true;  // font has no kern classes — nothing to build
  }

  // The six 256-entry scratch tables below were stack arrays, which made this
  // frame 1648 bytes (measured with -fstack-usage on the riscv32 target) —
  // 6.4x the 256-byte limit in the Resource Protocol, and the largest frame in
  // the whole font path.
  //
  // That matters because of WHERE it is reached from: the render task has an
  // 8192-byte stack (ActivityManager::begin), and by the time this runs,
  // FontSelectionActivity::render (224) + renderPreviewPane (400) +
  // prewarmCache/prewarm/prewarmStyle (224) are already on it, with the SD and
  // FATFS read frames still to come underneath. A device crash report taken
  // while stepping the font size in the picker ends mid-way through the third
  // style's mini-kern build with an EMPTY panic reason — the signature
  // freeink-ui.md documents for a blown stack.
  //
  // One transient heap block instead, for exactly the reason prewarm() gives
  // for its codepoint buffer (see the comment there): 1536 bytes is fine on the
  // heap and is not fine on this stack. The block is freed on every return path
  // by unique_ptr, including the early ones below.
  static constexpr size_t kScratchTables = 6;
  static constexpr size_t kScratchStride = 256;
  std::unique_ptr<uint8_t[]> scratch(new (std::nothrow) uint8_t[kScratchTables * kScratchStride]());
  if (!scratch) {
    LOG_ERR("SDCF", "Failed to allocate mini kern scratch (%u bytes)",
            static_cast<unsigned>(kScratchTables * kScratchStride));
    return false;
  }
  uint8_t* const usedLeft = scratch.get();
  uint8_t* const usedRight = scratch.get() + kScratchStride;

  // Step 1: mark used left/right classes via a 256-wide bitmap (class IDs are uint8_t).
  for (uint32_t i = 0; i < cpCount; i++) {
    uint8_t lc = miniLookupKernClass(s.kernLeftClasses, s.header.kernLeftEntryCount, codepoints[i]);
    if (lc) usedLeft[lc] = true;
    uint8_t rc = miniLookupKernClass(s.kernRightClasses, s.header.kernRightEntryCount, codepoints[i]);
    if (rc) usedRight[rc] = true;
  }

  // Step 2: build renumber maps (oldClassId -> newClassId, 1-based) and
  // reverse maps (newClassId -> oldClassId) for the SD read step.
  uint8_t* const leftRenumber = scratch.get() + 2 * kScratchStride;
  uint8_t* const rightRenumber = scratch.get() + 3 * kScratchStride;
  uint8_t* const newToOldLeft = scratch.get() + 4 * kScratchStride;
  uint8_t* const newToOldRight = scratch.get() + 5 * kScratchStride;
  uint16_t numLeft = 0, numRight = 0;  // up to 255: a uint8_t loop counter would never end
  for (int i = 1; i < 256; i++) {
    if (usedLeft[i]) {
      numLeft++;
      leftRenumber[i] = static_cast<uint8_t>(numLeft);
      newToOldLeft[numLeft] = static_cast<uint8_t>(i);
    }
    if (usedRight[i]) {
      numRight++;
      rightRenumber[i] = static_cast<uint8_t>(numRight);
      newToOldRight[numRight] = static_cast<uint8_t>(i);
    }
  }
  if (numLeft == 0 || numRight == 0) {
    resetMiniKernCounts();
    return true;  // no kern pairs applicable on this page
  }

  // Step 3: count how many codepoint→classId entries the mini class tables need.
  // Each resident class table has one entry per kerned codepoint in the page.
  uint16_t miniLeftCount = 0;
  uint16_t miniRightCount = 0;
  for (uint32_t i = 0; i < cpCount; i++) {
    if (miniLookupKernClass(s.kernLeftClasses, s.header.kernLeftEntryCount, codepoints[i]) != 0) miniLeftCount++;
    if (miniLookupKernClass(s.kernRightClasses, s.header.kernRightEntryCount, codepoints[i]) != 0) miniRightCount++;
  }

  // Step 4: size the three mini buffers (reused across pages when they fit; the
  // per-page sizes vary by a few entries, which as free+realloc churn was punching
  // non-coalescing holes in the heap every page turn).
  const uint32_t matrixBytes = static_cast<uint32_t>(numLeft) * numRight;
  if (!ensureArrayCapacity(s.miniKernLeftClasses, s.miniKernLeftCapacity, miniLeftCount) ||
      !ensureArrayCapacity(s.miniKernRightClasses, s.miniKernRightCapacity, miniRightCount) ||
      !ensureArrayCapacity(s.miniKernMatrix, s.miniKernMatrixCapacity, matrixBytes)) {
    LOG_ERR("SDCF", "Failed to allocate mini kern (%u+%u+%u bytes)", miniLeftCount * 3u, miniRightCount * 3u,
            matrixBytes);
    freeStyleMiniKern(s);
    return false;
  }

  // Step 5: populate mini class tables. `codepoints` is already sorted (see
  // prewarm()) so the output is sorted by codepoint — required for binary
  // search in lookupKernClass during render.
  uint16_t lIdx = 0, rIdx = 0;
  for (uint32_t i = 0; i < cpCount; i++) {
    uint32_t cp = codepoints[i];
    if (cp > 0xFFFF) continue;  // kern class entries are uint16_t
    uint8_t lc = miniLookupKernClass(s.kernLeftClasses, s.header.kernLeftEntryCount, cp);
    if (lc) {
      s.miniKernLeftClasses[lIdx].codepoint = static_cast<uint16_t>(cp);
      s.miniKernLeftClasses[lIdx].classId = leftRenumber[lc];
      lIdx++;
    }
    uint8_t rc = miniLookupKernClass(s.kernRightClasses, s.header.kernRightEntryCount, cp);
    if (rc) {
      s.miniKernRightClasses[rIdx].codepoint = static_cast<uint16_t>(cp);
      s.miniKernRightClasses[rIdx].classId = rightRenumber[rc];
      rIdx++;
    }
  }

  // Step 6: read the full matrix's rows for each used left class, keep only
  // columns for used right classes. One SD seek + one read per used left class;
  // a row is kernRightClassCount bytes (~200 for Literata).
  HalFile file;
  if (!Storage.openFileForRead("SDCF", filePath_, file)) {
    LOG_ERR("SDCF", "Failed to open .cpfont for mini kern: %s", filePath_);
    freeStyleMiniKern(s);
    return false;
  }

  std::unique_ptr<int8_t[]> rowBuf(new (std::nothrow) int8_t[s.header.kernRightClassCount]);
  if (!rowBuf) {
    LOG_ERR("SDCF", "Failed to allocate row buffer (%u bytes)", s.header.kernRightClassCount);
    freeStyleMiniKern(s);
    return false;
  }

  for (uint16_t newL = 1; newL <= numLeft; newL++) {
    const uint8_t oldL = newToOldLeft[newL];
    const uint32_t rowFileOff = s.kernMatrixFileOffset + (oldL - 1u) * s.header.kernRightClassCount;
    if (!file.seekSet(rowFileOff)) {
      LOG_ERR("SDCF", "Failed to seek to kern row %u", oldL);
      freeStyleMiniKern(s);
      return false;
    }
    if (file.read(reinterpret_cast<uint8_t*>(rowBuf.get()), s.header.kernRightClassCount) !=
        static_cast<int>(s.header.kernRightClassCount)) {
      LOG_ERR("SDCF", "Failed to read kern row %u", oldL);
      freeStyleMiniKern(s);
      return false;
    }
    int8_t* miniRow = s.miniKernMatrix + (newL - 1u) * numRight;
    for (uint16_t newR = 1; newR <= numRight; newR++) {
      miniRow[newR - 1] = rowBuf[newToOldRight[newR] - 1u];
    }
  }

  s.miniKernLeftEntryCount = lIdx;
  s.miniKernRightEntryCount = rIdx;
  s.miniKernLeftClassCount = static_cast<uint8_t>(numLeft);
  s.miniKernRightClassCount = static_cast<uint8_t>(numRight);

  LOG_DBG("SDCF", "Built mini kern: %u×%u matrix (%u bytes, full was %u×%u = %u bytes)", numLeft, numRight, matrixBytes,
          s.header.kernLeftClassCount, s.header.kernRightClassCount,
          static_cast<uint32_t>(s.header.kernLeftClassCount) * s.header.kernRightClassCount);
  return true;
}

// --- Measure-time kern rows (2026-08-22, punctuation-kerning audit P0) -----
//
// Layout used to measure SD fonts with NO kerning while drawText kerned, so a
// word ending "r." in LibreFranklin 16 measured 2.75 px wider than it drew and
// justified gaps absorbed the error; GfxRenderer::getKerning meanwhile read a
// mini matrix that was null or stale from a previously RENDERED page. These
// rows are the deterministic source for layout: full kern-matrix rows for the
// left classes the advance-table codepoints reach, loaded on the same pass
// that builds the advance table, kept with the same lifetime, looked up
// through the resident full class tables. Original class IDs — no renumbering
// — so rows accumulate across paragraphs exactly like the advance table does.

void SdCardFont::loadMeasureKernRows(PerStyle& s, const uint32_t* codepoints, const uint32_t cpCount) {
  if (s.header.kernLeftEntryCount == 0 || s.header.kernRightClassCount == 0) return;
  if (!loadStyleKernLigatureData(s) || !s.kernLeftClasses) return;

  // Which left classes do these codepoints reach that we do not yet have rows
  // for? 256-bit bitmap: class IDs are uint8_t. 32 bytes of stack.
  uint8_t needed[32] = {};
  uint32_t neededCount = 0;
  for (uint32_t i = 0; i < cpCount; i++) {
    const uint8_t lc = miniLookupKernClass(s.kernLeftClasses, s.header.kernLeftEntryCount, codepoints[i]);
    if (lc == 0) continue;
    if (needed[lc >> 3] & (1u << (lc & 7))) continue;
    bool have = false;
    for (uint16_t r = 0; r < s.measureKernRowCount; r++) {
      if (s.measureKernRowClasses[r] == lc) {
        have = true;
        break;
      }
    }
    if (have) continue;
    needed[lc >> 3] |= static_cast<uint8_t>(1u << (lc & 7));
    neededCount++;
  }
  if (neededCount == 0) return;

  const uint32_t rowBytes = s.header.kernRightClassCount;
  const uint32_t newCount = s.measureKernRowCount + neededCount;
  if (newCount * rowBytes > MEASURE_KERN_ARENA_LIMIT) {
    // Pathological font: pairs beyond the cap measure unkerned (old behavior).
    LOG_ERR("SDCF", "Measure-kern arena cap hit (%u rows x %u B); extra pairs measure unkerned",
            static_cast<unsigned>(newCount), static_cast<unsigned>(rowBytes));
    return;
  }

  // Grow both arrays (row count is small — shipped faces top out at 48).
  uint8_t* newClasses = new (std::nothrow) uint8_t[newCount];
  int8_t* newRows = new (std::nothrow) int8_t[newCount * rowBytes];
  if (!newClasses || !newRows) {
    delete[] newClasses;
    delete[] newRows;
    LOG_ERR("SDCF", "Failed to allocate measure-kern rows (%u bytes)",
            static_cast<unsigned>(newCount * (rowBytes + 1)));
    return;
  }

  HalFile file;
  if (!Storage.openFileForRead("SDCF", filePath_, file)) {
    delete[] newClasses;
    delete[] newRows;
    return;
  }

  // Merge: walk class IDs ascending, copying resident rows and reading new
  // ones, so the class array stays sorted for the binary search in
  // getMeasureKern.
  uint16_t out = 0;
  uint16_t oldIdx = 0;
  for (uint32_t lc = 1; lc < 256 && out < newCount; lc++) {
    const bool isNeeded = (needed[lc >> 3] & (1u << (lc & 7))) != 0;
    const bool isResident = oldIdx < s.measureKernRowCount && s.measureKernRowClasses[oldIdx] == lc;
    if (!isNeeded && !isResident) continue;
    newClasses[out] = static_cast<uint8_t>(lc);
    if (isResident) {
      memcpy(newRows + static_cast<uint32_t>(out) * rowBytes,
             s.measureKernRows + static_cast<uint32_t>(oldIdx) * rowBytes, rowBytes);
      oldIdx++;
    } else {
      const uint32_t rowFileOff = s.kernMatrixFileOffset + (lc - 1u) * rowBytes;
      if (!file.seekSet(rowFileOff) ||
          file.read(reinterpret_cast<uint8_t*>(newRows + static_cast<uint32_t>(out) * rowBytes), rowBytes) !=
              static_cast<int>(rowBytes)) {
        LOG_ERR("SDCF", "Failed to read measure-kern row %u", static_cast<unsigned>(lc));
        delete[] newClasses;
        delete[] newRows;
        return;  // keep the old rows; unloaded pairs measure unkerned
      }
    }
    out++;
  }

  delete[] s.measureKernRowClasses;
  delete[] s.measureKernRows;
  s.measureKernRowClasses = newClasses;
  s.measureKernRows = newRows;
  s.measureKernRowCount = out;
  s.measureKernRowCapacity = out;
}

int8_t SdCardFont::getMeasureKern(const uint32_t leftCp, const uint32_t rightCp, uint8_t styleIdx) const {
  styleIdx &= (MAX_STYLES - 1);
  if (!hasStyle(styleIdx)) return 0;
  const PerStyle& s = styleData(styleIdx);
  if (s.measureKernRowCount == 0 || !s.kernLeftClasses || !s.kernRightClasses) return 0;
  const uint8_t lc = (s.kernClassAscii && leftCp < 128)
                         ? s.kernClassAscii[leftCp]
                         : miniLookupKernClass(s.kernLeftClasses, s.header.kernLeftEntryCount, leftCp);
  if (lc == 0) return 0;
  const uint8_t rc = (s.kernClassAscii && rightCp < 128)
                         ? s.kernClassAscii[128 + rightCp]
                         : miniLookupKernClass(s.kernRightClasses, s.header.kernRightEntryCount, rightCp);
  if (rc == 0) return 0;
  // Binary search the sorted row-class array.
  uint16_t lo = 0, hi = s.measureKernRowCount;
  while (lo < hi) {
    const uint16_t mid = lo + (hi - lo) / 2;
    if (s.measureKernRowClasses[mid] < lc) {
      lo = mid + 1;
    } else {
      hi = mid;
    }
  }
  if (lo >= s.measureKernRowCount || s.measureKernRowClasses[lo] != lc) return 0;
  return s.measureKernRows[static_cast<uint32_t>(lo) * s.header.kernRightClassCount + (rc - 1u)];
}

// --- Glyph miss callback ---

void SdCardFont::applyGlyphMissCallback(uint8_t styleIdx) {
  overflowCtx_[styleIdx].self = this;
  overflowCtx_[styleIdx].styleIdx = styleIdx;

  auto& s = styleData(styleIdx);
  s.stubData.glyphMissHandler = &SdCardFont::onGlyphMiss;
  s.stubData.glyphMissCtx = &overflowCtx_[styleIdx];
  s.stubData.coverageHandler = &SdCardFont::onCoverageQuery;
}

bool SdCardFont::onCoverageQuery(void* ctx, const uint32_t codepoint) {
  const auto* octx = static_cast<OverflowContext*>(ctx);
  const PerStyle& s = octx->self->styleData(octx->styleIdx);
  if (!s.fullIntervals && !s.bmpIntervals) return false;  // coverage index freed/never loaded
  return octx->self->findGlobalGlyphIndex(s, codepoint) >= 0;
}

// --- Compute per-style file offsets from a base data offset ---

void SdCardFont::computeStyleFileOffsets(PerStyle& s, uint32_t baseOffset) {
  s.intervalsFileOffset = baseOffset;
  s.glyphsFileOffset = s.intervalsFileOffset + s.header.intervalCount * sizeof(EpdUnicodeInterval);
  s.kernLeftFileOffset = s.glyphsFileOffset + s.header.glyphCount * sizeof(EpdGlyph);
  s.kernRightFileOffset = s.kernLeftFileOffset + s.header.kernLeftEntryCount * sizeof(EpdKernClassEntry);
  s.kernMatrixFileOffset = s.kernRightFileOffset + s.header.kernRightEntryCount * sizeof(EpdKernClassEntry);
  s.ligatureFileOffset =
      s.kernMatrixFileOffset + static_cast<uint32_t>(s.header.kernLeftClassCount) * s.header.kernRightClassCount;
  s.bitmapFileOffset = s.ligatureFileOffset + s.header.ligaturePairCount * sizeof(EpdLigaturePair);
}

// --- Load ---

bool SdCardFont::load(const char* path) {
  freeAll();
  if (strlen(path) >= sizeof(filePath_)) {
    LOG_ERR("SDCF", "Path too long (%zu bytes, max %zu)", strlen(path), sizeof(filePath_) - 1);
    return false;
  }
  strncpy(filePath_, path, sizeof(filePath_) - 1);
  filePath_[sizeof(filePath_) - 1] = '\0';

  HalFile file;
  if (!Storage.openFileForRead("SDCF", path, file)) {
    LOG_ERR("SDCF", "Failed to open .cpfont: %s", path);
    return false;
  }

  // Read and validate global header
  uint8_t headerBuf[HEADER_SIZE];
  if (file.read(headerBuf, HEADER_SIZE) != HEADER_SIZE) {
    LOG_ERR("SDCF", "Failed to read header");
    return false;
  }

  if (memcmp(headerBuf, CPFONT_MAGIC, 8) != 0) {
    LOG_ERR("SDCF", "Invalid magic bytes");
    return false;
  }

  uint16_t fileVersion = readU16(headerBuf + 8);
  if (fileVersion != CPFONT_VERSION) {
    LOG_ERR("SDCF", "Unsupported version: %u (expected %u)", fileVersion, CPFONT_VERSION);
    return false;
  }

  // Begin content hash: accumulate global header
  uint32_t hash = fnv1a(headerBuf, HEADER_SIZE);

  bool is2Bit = (readU16(headerBuf + 10) & 1) != 0;

  uint8_t styleCount = headerBuf[12];
  if (styleCount == 0 || styleCount > MAX_STYLES) {
    LOG_ERR("SDCF", "Invalid style count: %u", styleCount);
    return false;
  }

  styles_ = makeUniqueNoThrow<PerStyle[]>(styleCount);
  if (!styles_) {
    LOG_ERR("SDCF", "Failed to allocate %zu bytes for style records", styleCount * sizeof(PerStyle));
    return false;
  }
  styleCount_ = styleCount;

  // Read style TOC
  for (uint8_t i = 0; i < styleCount; i++) {
    uint8_t tocBuf[STYLE_TOC_ENTRY_SIZE];
    if (file.read(tocBuf, STYLE_TOC_ENTRY_SIZE) != STYLE_TOC_ENTRY_SIZE) {
      LOG_ERR("SDCF", "Failed to read style TOC entry %u", i);
      freeAll();
      return false;
    }

    // Accumulate TOC entry into content hash
    hash = fnv1a(tocBuf, STYLE_TOC_ENTRY_SIZE, hash);

    uint8_t styleId = tocBuf[0];
    if (styleId >= MAX_STYLES) {
      LOG_ERR("SDCF", "Invalid styleId %u in TOC", styleId);
      file.close();
      freeAll();
      return false;
    }

    if (hasStyle(styleId)) {
      LOG_ERR("SDCF", "Duplicate styleId %u in TOC", styleId);
      freeAll();
      return false;
    }
    styleSlots_[styleId] = i + 1;
    auto& s = styleData(styleId);
    s.header.intervalCount = readU32(tocBuf + 4);
    s.header.glyphCount = readU32(tocBuf + 8);
    s.header.advanceY = tocBuf[12];
    s.header.ascender = readI16(tocBuf + 13);
    s.header.descender = readI16(tocBuf + 15);
    s.header.kernLeftEntryCount = readU16(tocBuf + 17);
    s.header.kernRightEntryCount = readU16(tocBuf + 19);
    s.header.kernLeftClassCount = tocBuf[21];
    s.header.kernRightClassCount = tocBuf[22];
    s.header.ligaturePairCount = tocBuf[23];
    s.header.is2Bit = is2Bit;

    // Sanity-check counts to reject malformed files before allocating.
    // Kern class counts are uint8 (bounded by type). Entry counts are uint16
    // but in practice a sane font has far fewer than 4096 per-side kern entries.
    static constexpr uint32_t MAX_INTERVALS = 4096;
    static constexpr uint32_t MAX_GLYPHS = 65536;
    static constexpr uint32_t MAX_KERN_ENTRIES = 4096;
    if (s.header.intervalCount > MAX_INTERVALS || s.header.glyphCount > MAX_GLYPHS ||
        s.header.kernLeftEntryCount > MAX_KERN_ENTRIES || s.header.kernRightEntryCount > MAX_KERN_ENTRIES) {
      LOG_ERR("SDCF", "Style %u: unreasonable counts (iv=%u, gl=%u, kL=%u, kR=%u)", styleId, s.header.intervalCount,
              s.header.glyphCount, s.header.kernLeftEntryCount, s.header.kernRightEntryCount);
      file.close();
      freeAll();
      return false;
    }

    uint32_t dataOffset = readU32(tocBuf + 24);
    computeStyleFileOffsets(s, dataOffset);
  }

  contentHash_ = hash;

  // Load full intervals into RAM for each present style. BMP-only fonts with
  // fewer than 65536 glyphs use a compact 6-byte interval table instead of the
  // on-disk 12-byte table; large sparse CJK subsets otherwise keep tens of KB
  // of always-resident heap just for lookup metadata.
  for (uint8_t i = 0; i < MAX_STYLES; i++) {
    if (!hasStyle(i)) continue;
    auto& s = styleData(i);

    if (!file.seekSet(s.intervalsFileOffset)) {
      LOG_ERR("SDCF", "Failed to seek to intervals for style %u", i);
      freeAll();
      return false;
    }

    // Validate interval contents before any later code (findGlobalGlyphIndex,
    // glyph reads) trusts them. A malformed file could otherwise drive
    // out-of-range glyph indices into bogus on-disk reads.
    bool canUseBmp16 = s.header.glyphCount <= UINT16_MAX;
    uint32_t expectedOffset = 0;
    uint32_t prevLast = 0;
    EpdUnicodeInterval iv{};

    // A loaded table with this exact content -- another style of this file, or another size of
    // this family -- is shared instead of copied (see SharedIntervals). That saves the PEAK too:
    // allocating first and de-duplicating afterwards would still need both tables at once, which
    // is what fails on a tight heap. The comparison rides along with the validation read below,
    // so it costs no second pass and no buffer. A table stays a candidate only while it has
    // matched every record so far.
    uint16_t shareCandidates = 0;
    for (size_t k = 0; k < MAX_SHARED_INTERVALS; k++) {
      if (sharedIntervals[k].table && sharedIntervals[k].count == s.header.intervalCount) {
        shareCandidates |= static_cast<uint16_t>(1u << k);
      }
    }
    for (uint32_t j = 0; j < s.header.intervalCount; ++j) {
      if (file.read(reinterpret_cast<uint8_t*>(&iv), sizeof(iv)) != sizeof(iv)) {
        LOG_ERR("SDCF", "Failed to read interval %u for style %u", j, i);
        freeAll();
        return false;
      }
      if (iv.first > iv.last) {
        LOG_ERR("SDCF", "Style %u: invalid interval %u (first 0x%lX > last 0x%lX)", i, j,
                static_cast<unsigned long>(iv.first), static_cast<unsigned long>(iv.last));
        file.close();
        freeAll();
        return false;
      }
      const uint32_t span = iv.last - iv.first + 1;
      const bool overlapsPrev = (j > 0 && iv.first <= prevLast);
      const bool spanTooBig = (span > s.header.glyphCount);
      const bool offsetMismatch = (iv.offset != expectedOffset);
      const bool offsetOverruns = (iv.offset > s.header.glyphCount - span);
      if (overlapsPrev || spanTooBig || offsetMismatch || offsetOverruns) {
        LOG_ERR("SDCF", "Style %u: invalid interval layout at %u (overlap=%d span=%u offMis=%d offOver=%d)", i, j,
                overlapsPrev, span, offsetMismatch, offsetOverruns);
        file.close();
        freeAll();
        return false;
      }
      if (iv.first > UINT16_MAX || iv.last > UINT16_MAX || iv.offset > UINT16_MAX) {
        canUseBmp16 = false;
      }
      for (size_t k = 0; k < MAX_SHARED_INTERVALS && shareCandidates != 0; k++) {
        if ((shareCandidates & (1u << k)) == 0) continue;
        const auto& shared = sharedIntervals[k];
        // Compared by value, so an above-BMP record never equals a compact one and drops out here.
        bool same;
        if (shared.bmp16) {
          const auto& r = static_cast<const PerStyle::BmpInterval16*>(shared.table)[j];
          same = r.first == iv.first && r.last == iv.last && r.offset == iv.offset;
        } else {
          const auto& r = static_cast<const EpdUnicodeInterval*>(shared.table)[j];
          same = r.first == iv.first && r.last == iv.last && r.offset == iv.offset;
        }
        if (!same) shareCandidates &= static_cast<uint16_t>(~(1u << k));
      }
      expectedOffset += span;
      prevLast = iv.last;
    }

    // Survived every record: share that table instead of allocating a copy.
    bool shared = false;
    for (size_t k = 0; k < MAX_SHARED_INTERVALS && shareCandidates != 0; k++) {
      if ((shareCandidates & (1u << k)) == 0) continue;
      auto& entry = sharedIntervals[k];
      // Identical content can still be held in the other resident form when the two fonts
      // disagree on glyph count; aliasing across forms would misread the table.
      if (entry.bmp16 != canUseBmp16) continue;
      // The tables are never written after loading, hence the const_cast.
      if (entry.bmp16) {
        s.bmpIntervals = static_cast<PerStyle::BmpInterval16*>(const_cast<void*>(entry.table));
      } else {
        s.fullIntervals = static_cast<EpdUnicodeInterval*>(const_cast<void*>(entry.table));
      }
      s.intervalsAreBmp16 = entry.bmp16;
      entry.refs++;
      shared = true;
      LOG_DBG("SDCF", "Style %u: sharing a loaded %u-interval table (%u B not allocated)", i, s.header.intervalCount,
              s.header.intervalCount * (canUseBmp16 ? 6u : static_cast<uint32_t>(sizeof(EpdUnicodeInterval))));
      break;
    }

    // Only the allocate-and-read path below needs the records again; a shared style is done.
    if (!shared && !file.seekSet(s.intervalsFileOffset)) {
      LOG_ERR("SDCF", "Failed to seek back to intervals for style %u", i);
      freeAll();
      return false;
    }

    if (shared) {
      // Aliased above; fall through to the stub/metadata setup without touching the table.
    } else if (canUseBmp16) {
      s.bmpIntervals = new (std::nothrow) PerStyle::BmpInterval16[s.header.intervalCount];
      if (!s.bmpIntervals) {
        LOG_ERR("SDCF", "Failed to allocate compact intervals for style %u", i);
        freeAll();
        return false;
      }
      for (uint32_t j = 0; j < s.header.intervalCount; ++j) {
        if (file.read(reinterpret_cast<uint8_t*>(&iv), sizeof(iv)) != sizeof(iv)) {
          LOG_ERR("SDCF", "Failed to read compact interval %u for style %u", j, i);
          freeAll();
          return false;
        }
        s.bmpIntervals[j] = {static_cast<uint16_t>(iv.first), static_cast<uint16_t>(iv.last),
                             static_cast<uint16_t>(iv.offset)};
      }
      s.intervalsAreBmp16 = true;
    } else {
      s.fullIntervals = new (std::nothrow) EpdUnicodeInterval[s.header.intervalCount];
      if (!s.fullIntervals) {
        LOG_ERR("SDCF", "Failed to allocate %u intervals for style %u", s.header.intervalCount, i);
        freeAll();
        return false;
      }
      size_t intervalsBytes = s.header.intervalCount * sizeof(EpdUnicodeInterval);
      if (file.read(reinterpret_cast<uint8_t*>(s.fullIntervals), intervalsBytes) != static_cast<int>(intervalsBytes)) {
        LOG_ERR("SDCF", "Failed to read intervals for style %u", i);
        freeAll();
        return false;
      }
    }
    if (!shared) {
      // Offer the complete table to later loads. With the registry full it stays private.
      for (auto& entry : sharedIntervals) {
        if (entry.table) continue;
        entry.table = s.intervalsAreBmp16 ? static_cast<const void*>(s.bmpIntervals) : s.fullIntervals;
        entry.count = s.header.intervalCount;
        entry.bmp16 = s.intervalsAreBmp16;
        entry.refs = 1;
        break;
      }
    }

    // Initialize stub data
    memset(&s.stubData, 0, sizeof(s.stubData));
    s.stubData.advanceY = s.header.advanceY;
    s.stubData.ascender = s.header.ascender;
    s.stubData.descender = s.header.descender;
    s.stubData.is2Bit = s.header.is2Bit;

    s.epdFont.data = &s.stubData;
    applyGlyphMissCallback(i);
  }

  loaded_ = true;

  LOG_DBG("SDCF", "Loaded: %s (v%u, %u styles)", path, CPFONT_VERSION, styleCount_);
  for (uint8_t i = 0; i < MAX_STYLES; i++) {
    if (!hasStyle(i)) continue;
    const auto& h = styleData(i).header;
    LOG_DBG("SDCF", "  style[%u]: %u intervals, %u glyphs, advY=%u, asc=%d, desc=%d, kernL=%u, kernR=%u, ligs=%u", i,
            h.intervalCount, h.glyphCount, h.advanceY, h.ascender, h.descender, h.kernLeftEntryCount,
            h.kernRightEntryCount, h.ligaturePairCount);
  }
  return true;
}

// --- Codepoint lookup ---

SdCardFont::DrawnBox SdCardFont::getDrawnBox(const uint32_t codepoint, const uint8_t styleIdx, uint16_t* advanceX,
                                             int* drawnLeft, int* drawnWidth) const {
  if (!loaded_ || styleIdx >= MAX_STYLES || !hasStyle(styleIdx)) return DrawnBox::Failed;
  const auto& s = styleData(styleIdx);
  if (!s.fullIntervals && !s.bmpIntervals) return DrawnBox::Failed;  // coverage index freed/never loaded
  const int32_t globalIdx = findGlobalGlyphIndex(s, codepoint);
  if (globalIdx < 0) return DrawnBox::NotCarried;

  HalFile file;
  if (!Storage.openFileForRead("SDCF", filePath_, file)) return DrawnBox::Failed;
  EpdGlyph g = {};
  if (!file.seekSet(s.glyphsFileOffset + static_cast<uint32_t>(globalIdx) * sizeof(EpdGlyph)) ||
      file.read(reinterpret_cast<uint8_t*>(&g), sizeof(EpdGlyph)) != sizeof(EpdGlyph) ||
      !glyphGeometryFitsData(g, s.header.is2Bit)) {
    file.close();
    return DrawnBox::Failed;
  }
  int first = 0, last = -1;
  if (g.dataLength > 0) {
    std::unique_ptr<uint8_t[]> bitmap(new (std::nothrow) uint8_t[g.dataLength]);
    if (!bitmap || !file.seekSet(s.bitmapFileOffset + g.dataOffset) ||
        file.read(bitmap.get(), g.dataLength) != static_cast<int>(g.dataLength)) {
      file.close();
      return DrawnBox::Failed;
    }
    spacedsign::drawnColumns(bitmap.get(), g.width, g.height, s.header.is2Bit, first, last);
  }
  file.close();
  if (last < 0) return DrawnBox::Blank;
  if (advanceX) *advanceX = g.advanceX;
  if (drawnLeft) *drawnLeft = g.left + first;
  if (drawnWidth) *drawnWidth = last - first + 1;
  return DrawnBox::Drawn;
}

int32_t SdCardFont::findGlobalGlyphIndex(const PerStyle& s, uint32_t codepoint) const {
  int left = 0;
  int right = static_cast<int>(s.header.intervalCount) - 1;
  while (left <= right) {
    int mid = left + (right - left) / 2;
    const uint32_t first = s.intervalsAreBmp16 ? s.bmpIntervals[mid].first : s.fullIntervals[mid].first;
    const uint32_t last = s.intervalsAreBmp16 ? s.bmpIntervals[mid].last : s.fullIntervals[mid].last;
    if (codepoint < first) {
      right = mid - 1;
    } else if (codepoint > last) {
      left = mid + 1;
    } else {
      const uint32_t offset = s.intervalsAreBmp16 ? s.bmpIntervals[mid].offset : s.fullIntervals[mid].offset;
      return static_cast<int32_t>(offset + (codepoint - first));
    }
  }
  return -1;
}

// --- Prewarm ---

namespace {
const char* singleTextGetter(const void* ctx, uint32_t) { return static_cast<const char*>(ctx); }
}  // namespace

int SdCardFont::prewarm(const char* utf8Text, uint8_t styleMask, bool metadataOnly, bool loadKernLig, bool accumulate) {
  return prewarm(&singleTextGetter, utf8Text, 1, styleMask, metadataOnly, loadKernLig, accumulate);
}

int SdCardFont::prewarm(TextGetter getter, const void* ctx, uint32_t textCount, uint8_t styleMask, bool metadataOnly,
                        bool loadKernLig, bool accumulate) {
  if (!loaded_ || getter == nullptr) return -1;
  styleMask = resolveStyleMask(styleMask);
  if (styleMask == 0) return 0;

  unsigned long startMs = millis();

  // Cap the unique-codepoint budget by what the heap can actually hold as a
  // full mini arena (glyph structs + bitmaps, working headroom left over).
  // Multi-string batches only: a several-hundred-chapter CJK table of
  // contents would otherwise extract up to MAX_PAGE_GLYPHS and fail the whole
  // arena allocation — better to load the first screens' worth and let
  // scrolling union-in the rest page by page. Per-string requests are small
  // and already bounded by the union gate in prewarmStyle (running the check
  // there would also log per draw call); metadata-only prewarms load no
  // bitmaps. Bytes/glyph prefers the measured average from the resident mini:
  // Hangul ink boxes run well under the advanceY-squared em estimate, which
  // otherwise roughly halves the usable budget.
  uint32_t cpBudget = MAX_PAGE_GLYPHS;
  if (!metadataOnly && textCount > 1) {
    uint8_t refStyle = MAX_STYLES;
    for (uint8_t si = 0; si < MAX_STYLES && refStyle == MAX_STYLES; si++) {
      if ((styleMask & (1 << si)) && hasStyle(si)) refStyle = si;
    }
    if (refStyle < MAX_STYLES) {
      const auto& s = styleData(refStyle);
      const uint32_t bpp = s.header.is2Bit ? 2 : 1;
      uint32_t bitmapPerGlyph = (static_cast<uint32_t>(s.header.advanceY) * s.header.advanceY * bpp) / 8 + 4;
      if (s.miniGlyphCount > 0 && s.miniBitmapUsed > 0) {
        bitmapPerGlyph = s.miniBitmapUsed / s.miniGlyphCount;
      }
      const uint32_t perGlyph = bitmapPerGlyph + sizeof(EpdGlyph);
      constexpr uint32_t PREWARM_HEAP_HEADROOM = 16 * 1024;
      const uint32_t freeHeap = ESP.getFreeHeap();
      const uint32_t budgetBytes = freeHeap > PREWARM_HEAP_HEADROOM ? freeHeap - PREWARM_HEAP_HEADROOM : 0;
      const uint32_t budgetGlyphs = budgetBytes / (perGlyph > 0 ? perGlyph : 1);
      if (budgetGlyphs < cpBudget) {
        cpBudget = budgetGlyphs;
      }
    }
  }
  if (cpBudget == 0) return -1;

  // Step 1: Extract unique codepoints from the UTF-8 texts (shared across all styles).
  // Dedup uses O(n^2) linear scan — worst case is MAX_PAGE_GLYPHS (512) unique codepoints
  // = ~131K comparisons, but in practice pages contain far fewer unique codepoints so the
  // actual cost is much lower. This is dwarfed by SD I/O that follows. Alternatives (hash
  // set, bitmap) exceed the 256-byte stack limit or add template bloat.
  // Heap-allocated: MAX_PAGE_GLYPHS * 4 = 2048 bytes, too large for stack (limit < 256 bytes)
  std::unique_ptr<uint32_t[]> codepoints(new (std::nothrow) uint32_t[MAX_PAGE_GLYPHS]);
  if (!codepoints) {
    LOG_ERR("SDCF", "Failed to allocate codepoint buffer (%u bytes)", MAX_PAGE_GLYPHS * 4);
    return -1;
  }
  uint32_t cpCount = 0;

  for (uint32_t ti = 0; ti < textCount && cpCount < cpBudget; ti++) {
    const char* text = getter(ctx, ti);
    if (text == nullptr) continue;
    const unsigned char* p = reinterpret_cast<const unsigned char*>(text);
    while (*p && cpCount < cpBudget) {
      uint32_t cp = utf8NextCodepoint(&p);
      if (cp == 0) break;

      bool found = false;
      for (uint32_t i = 0; i < cpCount; i++) {
        if (codepoints[i] == cp) {
          found = true;
          break;
        }
      }
      if (!found) {
        codepoints[cpCount++] = cp;
      }
    }
  }

  // Always include the replacement character
  {
    bool hasReplacement = false;
    for (uint32_t i = 0; i < cpCount; i++) {
      if (codepoints[i] == REPLACEMENT_GLYPH) {
        hasReplacement = true;
        break;
      }
    }
    if (!hasReplacement && cpCount < MAX_PAGE_GLYPHS) {
      codepoints[cpCount++] = REPLACEMENT_GLYPH;
    }
  }

  // Add ligature output codepoints from all styles being prewarmed.
  // Skip during metadata-only prewarm (layout measurement) to avoid loading
  // kern/lig data for all styles upfront (~22KB per style). Kern/lig is
  // loaded per-style in prewarmStyle() during the full render prewarm instead.
  if (!metadataOnly && loadKernLig) {
    for (uint8_t si = 0; si < MAX_STYLES; si++) {
      if (!(styleMask & (1 << si)) || !hasStyle(si)) continue;
      auto& s = styleData(si);

      loadStyleKernLigatureData(s);
      if (s.ligaturePairs && s.header.ligaturePairCount > 0) {
        for (uint8_t li = 0; li < s.header.ligaturePairCount && cpCount < MAX_PAGE_GLYPHS; li++) {
          uint32_t leftCp = s.ligaturePairs[li].pair >> 16;
          uint32_t rightCp = s.ligaturePairs[li].pair & 0xFFFF;
          uint32_t outCp = s.ligaturePairs[li].ligatureCp;

          bool hasLeft = false, hasRight = false;
          for (uint32_t i = 0; i < cpCount; i++) {
            if (codepoints[i] == leftCp) hasLeft = true;
            if (codepoints[i] == rightCp) hasRight = true;
            if (hasLeft && hasRight) break;
          }
          if (!hasLeft || !hasRight) continue;

          bool hasOut = false;
          for (uint32_t i = 0; i < cpCount; i++) {
            if (codepoints[i] == outCp) {
              hasOut = true;
              break;
            }
          }
          if (!hasOut) {
            codepoints[cpCount++] = outCp;
          }
        }
      }
    }
  }

  // Sort codepoints for ordered interval building
  std::sort(codepoints.get(), codepoints.get() + cpCount);

  // Prewarm each requested style
  int totalMissed = 0;
  for (uint8_t si = 0; si < MAX_STYLES; si++) {
    if (!(styleMask & (1 << si)) || !hasStyle(si)) continue;
    int missedForStyle = prewarmStyle(si, codepoints.get(), cpCount, metadataOnly, loadKernLig, accumulate);
    if (missedForStyle == PREWARM_ARENA_TOO_LARGE) {
      // The arena is one contiguous block, so a fragmented heap can fail it with
      // ample free bytes. Retry with the estimated largest prefix, backing off
      // if variable-size glyphs made that estimate too large.
      const uint32_t perGlyph = styleData(si).measuredBytesPerGlyph > 0 ? styleData(si).measuredBytesPerGlyph : 1;
      const uint32_t maxAlloc = ESP.getMaxAllocHeap();
      const uint32_t arenaBytes = maxAlloc > PREWARM_MAX_ALLOC_RESERVE ? maxAlloc - PREWARM_MAX_ALLOC_RESERVE : 0;
      uint32_t fit = arenaBytes / perGlyph;
      if (fit > cpCount) fit = cpCount;
      while (fit > 0) {
        LOG_DBG("SDCF", "Arena retry: %u -> %u glyphs (%uB/glyph, maxAlloc=%u)", cpCount, fit, perGlyph, maxAlloc);
        missedForStyle = prewarmStyle(si, codepoints.get(), fit, metadataOnly, loadKernLig, accumulate);
        if (missedForStyle != PREWARM_ARENA_TOO_LARGE) break;
        fit /= 2;
      }
      if (missedForStyle == PREWARM_ARENA_TOO_LARGE) {
        missedForStyle = static_cast<int>(cpCount);  // nothing resident
      } else {
        missedForStyle += static_cast<int>(cpCount - fit);  // the dropped suffix is absent too
      }
    }
    totalMissed += missedForStyle;
  }

  stats_.prewarmTotalMs = millis() - startMs;
  return totalMissed;
}

int SdCardFont::prewarmStyle(uint8_t styleIdx, const uint32_t* codepoints, uint32_t cpCount, bool metadataOnly,
                             bool loadKernLig, bool accumulate) {
  auto& s = styleData(styleIdx);

  // Idle-prewarm hit: mini data persists across PrewarmScopes (resetStyleMiniData
  // keeps it), so when the previous scope -- typically the idle prewarm of this
  // exact page -- already loaded every requested codepoint the font covers, this
  // page needs zero SD reads. A mini built metadata-only cannot serve a full
  // request (no bitmaps). Any uncovered codepoint falls through to the rebuild.
  if (s.miniGlyphCount > 0 && !(s.miniMetadataOnly && !metadataOnly)) {
    bool covered = true;
    int missedInMini = 0;
    for (uint32_t i = 0; i < cpCount && covered; i++) {
      const uint32_t cp = codepoints[i];
      bool inMini = false;
      for (uint32_t iv = 0; iv < s.miniIntervalCount; iv++) {
        if (cp < s.miniIntervals[iv].first) break;  // intervals sorted ascending
        if (cp <= s.miniIntervals[iv].last) {
          inMini = true;
          break;
        }
      }
      if (inMini) continue;
      if (findGlobalGlyphIndex(s, cp) < 0) {
        missedInMini++;  // not in font coverage: the rebuild couldn't load it either
      } else {
        covered = false;
      }
    }
    if (covered) {
      // A kern-wanting request (reader path) can subset-hit a mini that a
      // kern-free UI prewarm built: top up the kern matrix and ligatures
      // without re-reading any glyphs. The matrix covers every resident glyph
      // so later subset hits can skip it; a request-only matrix would leave
      // them to rebuild (upstream f1d0af1af, bugs 1 and 5). Runs for fonts
      // without kern classes too: it is also what attaches their ligatures,
      // and the matrix build returns at once for them.
      if (!metadataOnly && loadKernLig && !s.miniKernBuilt) {
        auto resident = makeUniqueNoThrow<uint32_t[]>(s.miniGlyphCount);
        uint32_t residentCount = 0;
        if (resident) {
          for (uint32_t iv = 0; iv < s.miniIntervalCount; iv++) {
            for (uint32_t cp = s.miniIntervals[iv].first;
                 cp <= s.miniIntervals[iv].last && residentCount < s.miniGlyphCount; cp++) {
              resident[residentCount++] = cp;
            }
          }
        } else {
          LOG_ERR("SDCF", "OOM: resident kern codepoints (%u) for style %u", s.miniGlyphCount, styleIdx);
        }
        const uint32_t* kernCps = resident ? resident.get() : codepoints;
        const uint32_t kernCount = resident ? residentCount : cpCount;
        if (loadStyleKernLigatureData(s)) {
          // Request-only coverage (no list) leaves the flag unset so the next request builds again.
          s.miniKernBuilt = buildMiniKernMatrix(s, kernCps, kernCount) && resident != nullptr;
          applyKernLigaturePointers(s, s.miniData);
        }
      } else if (!metadataOnly && loadKernLig && !s.kernLigLoaded && s.header.ligaturePairCount > 0) {
        // The kern matrix is still resident but the ligature table is not:
        // clearPersistentCache() (which prewarmStyle's bitmap reservation calls
        // under heap pressure) frees every style's kern/lig class maps and
        // nulls the ligature views, and nothing re-pointed a style whose mini
        // survived, so it drew without ligatures until its mini was rebuilt
        // (adversarial review 2026-11-08, F2). Reload the small table and
        // re-point the views.
        if (loadStyleKernLigatureData(s)) applyKernLigaturePointers(s, s.miniData);
      }
      return missedInMini;
    }
  }

  // Trim oversized buffers only on a cache miss. Trimming when a scope closes
  // would discard a freshly prefetched page before its actual draw. Count each
  // rebuild once, retaining the arena until several pages use less than 3/4.
  if (s.miniHysteresisPending && s.miniBitmapCapacity > 0 && s.miniBitmapUsed > 0) {
    s.miniHysteresisPending = false;
    if (s.miniBitmapUsed < s.miniBitmapCapacity - s.miniBitmapCapacity / 4) {
      if (++s.miniUnderuseRuns >= MINI_UNDERUSE_RUNS_BEFORE_FREE) {
        LOG_DBG("SDCF", "mini release (underuse): used=%u cap=%u", s.miniBitmapUsed, s.miniBitmapCapacity);
        freeStyleMiniData(s);
      }
    } else {
      s.miniUnderuseRuns = 0;
    }
  }

  // Incremental callers merge the resident mini's codepoints so the rebuild below
  // accumulates instead of replacing. Screens draw several distinct fallback
  // strings per refresh (file browser rows, chapter lists, the reader status
  // bar after the page scope); replacing meant every string evicted every
  // other string's glyphs, so each measure/draw re-hit the SD forever. With
  // the union, residency converges after one pass and redraws are RAM-only.
  // Over MAX_PAGE_GLYPHS the union is abandoned (request-only rebuild), which
  // bounds mini RAM to the same worst case as a single dense page.
  std::unique_ptr<uint32_t[]> unionCps;
  if (accumulate && s.miniGlyphCount > 0 && s.miniIntervalCount > 0 && ESP.getFreeHeap() < MINI_RETAIN_MIN_FREE_HEAP) {
    // Heap-tight (e.g. a chapter list stacked over an open book). Size-aware:
    // a small union (a UI screen's worth of titles, a few KB) is exactly what
    // stops per-string eviction from re-reading the SD on every repaint, so
    // allow it as long as the estimated arena leaves headroom. Only when the
    // union would crowd the remaining heap (page-scale arenas) drop the
    // retained data and rebuild request-only below: bounded like the
    // pre-merge behavior, and the freed arena gives the small alloc room.
    const uint32_t unionMaxCount = s.miniGlyphCount + cpCount;  // pre-dedup upper bound
    const uint32_t avgBitmapBytes =
        (s.miniBitmapUsed > 0 && s.miniGlyphCount > 0) ? s.miniBitmapUsed / s.miniGlyphCount : 64;
    const uint32_t estArenaBytes = unionMaxCount * (static_cast<uint32_t>(sizeof(EpdGlyph)) + avgBitmapBytes);
    constexpr uint32_t UNION_PRESSURE_HEADROOM = 12 * 1024;
    if (estArenaBytes + UNION_PRESSURE_HEADROOM > ESP.getFreeHeap()) {
      freeStyleMiniData(s);
    }
  }
  if (accumulate && s.miniGlyphCount > 0 && s.miniIntervalCount > 0) {
    const uint32_t unionMax = s.miniGlyphCount + cpCount;
    unionCps.reset(new (std::nothrow) uint32_t[unionMax]);
    if (unionCps) {
      // Two-way sorted merge: resident stream walks the mini intervals
      // (ascending), request stream is the caller's sorted codepoint array.
      uint32_t n = 0;
      uint32_t ivIdx = 0;
      uint32_t ivCp = s.miniIntervals[0].first;
      bool ivActive = true;
      uint32_t ri = 0;
      while ((ivActive || ri < cpCount) && n < unionMax) {
        uint32_t next;
        if (ivActive && (ri >= cpCount || ivCp <= codepoints[ri])) {
          next = ivCp;
          if (ri < cpCount && codepoints[ri] == ivCp) ri++;
          if (ivCp < s.miniIntervals[ivIdx].last) {
            ivCp++;
          } else if (++ivIdx < s.miniIntervalCount) {
            ivCp = s.miniIntervals[ivIdx].first;
          } else {
            ivActive = false;
          }
        } else {
          next = codepoints[ri++];
        }
        unionCps[n++] = next;
      }
      if (!ivActive && ri >= cpCount && n <= MAX_PAGE_GLYPHS) {
        // A full mini must stay full: a metadata-only request may not drop
        // bitmaps other strings are still rendering from.
        metadataOnly = metadataOnly && s.miniMetadataOnly;
        codepoints = unionCps.get();
        cpCount = n;
      } else {
        unionCps.reset();
      }
    }
  }

  // Map codepoints to global glyph indices for this style
  struct CpGlyphMapping {
    uint32_t codepoint;
    int32_t globalIndex;
  };
  auto mappings = makeUniqueNoThrow<CpGlyphMapping[]>(cpCount);
  if (!mappings) {
    LOG_ERR("SDCF", "Failed to allocate mapping array for style %u", styleIdx);
    return static_cast<int>(cpCount);
  }

  uint32_t validCount = 0;
  for (uint32_t i = 0; i < cpCount; i++) {
    int32_t idx = findGlobalGlyphIndex(s, codepoints[i]);
    if (idx >= 0) {
      mappings[validCount].codepoint = codepoints[i];
      mappings[validCount].globalIndex = idx;
      validCount++;
    }
  }
  int missed = static_cast<int>(cpCount - validCount);

  if (validCount == 0) {
    freeStyleMiniData(s);
    s.epdFont.data = &s.stubData;
    return missed;
  }

  // Build mini intervals from sorted codepoints. Reset counts and fall back to the
  // stub until the rebuild completes, but KEEP the existing buffers (keep-if-fits
  // reuse) — the free-and-realloc-per-page pattern here was a primary fragmenter.
  s.miniIntervalCount = 0;
  s.miniGlyphCount = 0;
  s.miniKernLeftEntryCount = 0;
  s.miniKernRightEntryCount = 0;
  s.miniKernLeftClassCount = 0;
  s.miniKernRightClassCount = 0;
  memset(&s.miniData, 0, sizeof(s.miniData));
  s.epdFont.data = &s.stubData;

  if (!ensureArrayCapacity(s.miniIntervals, s.miniIntervalCapacity, validCount)) {
    LOG_ERR("SDCF", "Failed to allocate mini intervals for style %u", styleIdx);
    return static_cast<int>(cpCount);
  }

  s.miniIntervalCount = 0;
  uint32_t rangeStart = 0;
  for (uint32_t i = 1; i <= validCount; i++) {
    if (i == validCount || mappings[i].codepoint != mappings[i - 1].codepoint + 1) {
      s.miniIntervals[s.miniIntervalCount].first = mappings[rangeStart].codepoint;
      s.miniIntervals[s.miniIntervalCount].last = mappings[i - 1].codepoint;
      s.miniIntervals[s.miniIntervalCount].offset = rangeStart;
      s.miniIntervalCount++;
      rangeStart = i;
    }
  }

  // Mini glyph array (reused across pages when it fits)
  if (!ensureArrayCapacity(s.miniGlyphs, s.miniGlyphCapacity, validCount)) {
    LOG_ERR("SDCF", "Failed to allocate mini glyphs for style %u", styleIdx);
    freeStyleMiniData(s);
    return static_cast<int>(cpCount);
  }
  s.miniGlyphCount = validCount;

  // Build sorted read order for sequential I/O
  auto readOrder = makeUniqueNoThrow<uint32_t[]>(validCount);
  if (!readOrder) {
    LOG_ERR("SDCF", "Failed to allocate read order for style %u", styleIdx);
    freeStyleMiniData(s);
    return static_cast<int>(cpCount);
  }
  for (uint32_t i = 0; i < validCount; i++) readOrder[i] = i;
  std::sort(readOrder.get(), readOrder.get() + validCount,
            [&](uint32_t a, uint32_t b) { return mappings[a].globalIndex < mappings[b].globalIndex; });

  HalFile file;
  if (!Storage.openFileForRead("SDCF", filePath_, file)) {
    LOG_ERR("SDCF", "Failed to reopen .cpfont for prewarm (style %u)", styleIdx);
    freeStyleMiniData(s);
    return static_cast<int>(cpCount);
  }

  unsigned long sdStart = millis();
  uint32_t seekCount = 0;

  // Read glyph metadata. lastReadIndex tracks sequential reads to skip redundant
  // seeks; INT32_MIN guarantees the first iteration always seeks to the correct
  // offset (otherwise when gIdx == 0, the "gIdx != lastReadIndex + 1" check would
  // be false and we'd read from the file's current position — the header — which
  // decodes to a garbage EpdGlyph with a massive advanceX, inflating any word
  // containing that codepoint beyond page width).
  int32_t lastReadIndex = INT32_MIN;
  for (uint32_t i = 0; i < validCount; i++) {
    uint32_t mapIdx = readOrder[i];
    int32_t gIdx = mappings[mapIdx].globalIndex;

    uint32_t fileOff = s.glyphsFileOffset + static_cast<uint32_t>(gIdx) * sizeof(EpdGlyph);
    if (gIdx != lastReadIndex + 1) {
      if (!file.seekSet(fileOff)) {
        LOG_ERR("SDCF", "Prewarm: failed to seek to glyph %d (style %u)", gIdx, styleIdx);
        file.close();
        freeStyleMiniData(s);
        return static_cast<int>(cpCount);
      }
      seekCount++;
    }
    if (file.read(reinterpret_cast<uint8_t*>(&s.miniGlyphs[mapIdx]), sizeof(EpdGlyph)) != sizeof(EpdGlyph)) {
      LOG_ERR("SDCF", "Prewarm: short glyph read (style %u, glyph %d)", styleIdx, gIdx);
      freeStyleMiniData(s);
      return static_cast<int>(cpCount);
    }
    if (!glyphGeometryFitsData(s.miniGlyphs[mapIdx], s.header.is2Bit)) {
      // Blank the glyph rather than fail the page: width/height 0 makes the
      // decode a no-op and dataLength 0 means no bitmap is read for it.
      LOG_ERR("SDCF", "Prewarm: glyph %d style %u declares %ux%u px in %u bytes -- blanked", gIdx, styleIdx,
              s.miniGlyphs[mapIdx].width, s.miniGlyphs[mapIdx].height, s.miniGlyphs[mapIdx].dataLength);
      s.miniGlyphs[mapIdx].width = 0;
      s.miniGlyphs[mapIdx].height = 0;
      s.miniGlyphs[mapIdx].dataLength = 0;
    }
    lastReadIndex = gIdx;
  }

  // Mapping is no longer needed once glyph metadata has been read.
  mappings.reset();
  uint32_t totalBitmapSize = 0;

  if (!metadataOnly) {
    // Compute total bitmap size
    for (uint32_t i = 0; i < validCount; i++) {
      totalBitmapSize += s.miniGlyphs[i].dataLength;
    }

    // Rounded up: the retry multiplies this back out to size a glyph set, and a
    // floored figure can yield an arena that still does not fit.
    if (validCount > 0) s.measuredBytesPerGlyph = (totalBitmapSize + validCount - 1) / validCount;

    // Release temporary allocations before replacing the large bitmap so their
    // holes can coalesce with the old arena. Recreate only the small read order.
    if (totalBitmapSize > s.miniBitmapCapacity) {
      readOrder.reset();
      delete[] s.miniBitmap;
      s.miniBitmap = nullptr;
      s.miniBitmapCapacity = 0;
      if (ESP.getMaxAllocHeap() < totalBitmapSize) {
        // Growing metadata can split the old bitmap's free region. Reserve the
        // bitmap before rebuilding that metadata; the reserved capacity makes
        // this a single extra pass, with no recursive growth on the next pass.
        freeStyleMiniData(s);
        file = HalFile{};
        bool bitmapReady = ensureArrayCapacity(s.miniBitmap, s.miniBitmapCapacity, totalBitmapSize);
        if (!bitmapReady && hasAdvanceTable()) {
          // Layout advances are rebuildable; release them before falling back to fewer glyphs.
          const uint32_t largestBefore = ESP.getMaxAllocHeap();
          clearPersistentCache();
          LOG_DBG("SDCF", "Retrying bitmap after advance-cache release: maxAlloc=%u -> %u", largestBefore,
                  ESP.getMaxAllocHeap());
          bitmapReady = ensureArrayCapacity(s.miniBitmap, s.miniBitmapCapacity, totalBitmapSize);
        }
        if (!bitmapReady) {
          LOG_ERR("SDCF", "Failed to reserve mini bitmap (%u bytes) for style %u", totalBitmapSize, styleIdx);
          return PREWARM_ARENA_TOO_LARGE;
        }
        LOG_DBG("SDCF", "Reserved bitmap before metadata rebuild (%u bytes)", totalBitmapSize);
        stats_.sdReadTimeMs += millis() - sdStart;
        stats_.seekCount += seekCount;
        return prewarmStyle(styleIdx, codepoints, cpCount, metadataOnly, loadKernLig, accumulate);
      }
    }
    if (!ensureArrayCapacity(s.miniBitmap, s.miniBitmapCapacity, totalBitmapSize)) {
      LOG_ERR("SDCF", "Failed to allocate mini bitmap (%u bytes) for style %u", totalBitmapSize, styleIdx);
      freeStyleMiniData(s);
      return PREWARM_ARENA_TOO_LARGE;
    }
    s.miniBitmapUsed = totalBitmapSize;  // underuse-hysteresis signal for the next cache miss

    if (!readOrder) {
      readOrder = makeUniqueNoThrow<uint32_t[]>(validCount);
      if (!readOrder) {
        LOG_ERR("SDCF", "Failed to allocate bitmap read order for style %u", styleIdx);
        freeStyleMiniData(s);
        return static_cast<int>(cpCount);
      }
      for (uint32_t i = 0; i < validCount; i++) readOrder[i] = i;
    }

    // Read bitmap data sorted by file offset
    std::sort(readOrder.get(), readOrder.get() + validCount,
              [&](uint32_t a, uint32_t b) { return s.miniGlyphs[a].dataOffset < s.miniGlyphs[b].dataOffset; });

#if defined(BOARD_HAS_PSRAM) || defined(CROSSPOINT_FORCE_PSRAM_RENDER)
    if (!bitmapReadBuffer_ && validCount > 1) {
      bitmapReadBuffer_ = HalMemory::allocatePsram(BITMAP_READ_BYTES);
      if (!bitmapReadBuffer_) LOG_ERR("SDCF", "PSRAM read staging unavailable; reading glyph by glyph");
    }
    uint32_t batchStart = 0;
    uint32_t batchEnd = 0;
#endif
    uint32_t miniBitmapOffset = 0;
    uint32_t lastBitmapEnd = UINT32_MAX;
    for (uint32_t i = 0; i < validCount; i++) {
      uint32_t mapIdx = readOrder[i];
      EpdGlyph& glyph = s.miniGlyphs[mapIdx];

      if (glyph.dataLength == 0) {
        glyph.dataOffset = miniBitmapOffset;
        continue;
      }

      uint32_t fileOff = s.bitmapFileOffset + glyph.dataOffset;
#if defined(BOARD_HAS_PSRAM) || defined(CROSSPOINT_FORCE_PSRAM_RENDER)
      if (bitmapReadBuffer_ && glyph.dataLength <= BITMAP_READ_BYTES) {
        if (fileOff < batchStart || static_cast<uint64_t>(fileOff) + glyph.dataLength > batchEnd) {
          batchStart = fileOff;
          batchEnd = fileOff + glyph.dataLength;
          // Read nearby glyphs together, without pulling large unused font regions from SD.
          for (uint32_t next = i + 1; next < validCount; ++next) {
            const auto& candidate = s.miniGlyphs[readOrder[next]];
            if (!candidate.dataLength) continue;
            const uint64_t start = static_cast<uint64_t>(s.bitmapFileOffset) + candidate.dataOffset;
            const uint64_t end = start + candidate.dataLength;
            if (start > static_cast<uint64_t>(batchEnd) + 1024 ||
                end > static_cast<uint64_t>(batchStart) + BITMAP_READ_BYTES)
              break;
            batchEnd = std::max(batchEnd, static_cast<uint32_t>(end));
          }
          if (batchStart != lastBitmapEnd) {
            if (!file.seekSet(batchStart)) {
              LOG_ERR("SDCF", "Prewarm: failed to seek bitmap batch (style %u)", styleIdx);
              file.close();
              freeStyleMiniData(s);
              return static_cast<int>(cpCount);
            }
            seekCount++;
          }
          const size_t bytes = batchEnd - batchStart;
          if (file.read(bitmapReadBuffer_.get(), bytes) != static_cast<int>(bytes)) {
            LOG_ERR("SDCF", "Prewarm: short bitmap batch (style %u)", styleIdx);
            freeStyleMiniData(s);
            return static_cast<int>(cpCount);
          }
          lastBitmapEnd = batchEnd;
        }
        memcpy(s.miniBitmap + miniBitmapOffset, bitmapReadBuffer_.get() + (fileOff - batchStart), glyph.dataLength);
      } else
#endif
      {
        if (fileOff != lastBitmapEnd) {
          if (!file.seekSet(fileOff)) {
            LOG_ERR("SDCF", "Prewarm: failed to seek to bitmap (style %u)", styleIdx);
            file.close();
            freeStyleMiniData(s);
            return static_cast<int>(cpCount);
          }
          seekCount++;
        }
        if (file.read(s.miniBitmap + miniBitmapOffset, glyph.dataLength) != static_cast<int>(glyph.dataLength)) {
          LOG_ERR("SDCF", "Prewarm: short bitmap read (style %u)", styleIdx);
          freeStyleMiniData(s);
          return static_cast<int>(cpCount);
        }
        lastBitmapEnd = fileOff + glyph.dataLength;
      }

      glyph.dataOffset = miniBitmapOffset;
      miniBitmapOffset += glyph.dataLength;
    }
  }

  uint32_t sdTime = millis() - sdStart;
  readOrder.reset();

  // Full render prewarm: load the persistent kern classes + ligatures (one-time
  // per style, small — the big matrix is NOT loaded here) and then build the
  // per-page mini kern matrix restricted to class pairs reachable from this
  // page's codepoints. Skip during metadata-only prewarm — layout only needs
  // advanceX and the mini kern would be thrown away before rendering. (Layout
  // measurement gets its kerning from the measure-kern rows built alongside
  // the advance table — see loadMeasureKernRows — not from this mini matrix.)
  bool tablesOk = false;
  bool kernOk = false;
  if (!metadataOnly && loadKernLig) {
    tablesOk = loadStyleKernLigatureData(s);
    if (tablesOk) kernOk = buildMiniKernMatrix(s, codepoints, cpCount);
  }

  // Populate miniData and swap
  s.miniMetadataOnly = metadataOnly;
  s.miniKernBuilt = kernOk;
  s.miniHysteresisPending = !metadataOnly;  // one hysteresis evaluation per rebuild
  memset(&s.miniData, 0, sizeof(s.miniData));
  // A METADATA-ONLY PREWARM MUST NOT PUBLISH A BITMAP BASE.
  //
  // The rebase of glyph.dataOffset from a file offset into the mini arena
  // happens only inside `if (!metadataOnly)` above, so in metadata-only mode
  // every dataOffset is still the glyph's raw byte offset in the .cpfont --
  // tens of KB. Publishing s.miniBitmap alongside those made
  // GfxRenderer::getGlyphBitmap compute &bitmap[dataOffset] far out of bounds
  // (reproduced against a 1-byte arena), and with no prior full prewarm
  // miniBitmap is null anyway.
  //
  // Null here is the honest value: metadata-only means widths and metrics, not
  // pixels. getGlyphBitmap returns null for it rather than doing arithmetic on
  // it, and the draw path already forces a full rebuild before drawing
  // (SdCardFont.cpp's !(miniMetadataOnly && !metadataOnly) guard).
  s.miniData.bitmap = metadataOnly ? nullptr : s.miniBitmap;
  s.miniData.glyph = s.miniGlyphs;
  s.miniData.intervals = s.miniIntervals;
  s.miniData.intervalCount = s.miniIntervalCount;
  s.miniData.advanceY = s.header.advanceY;
  s.miniData.ascender = s.header.ascender;
  s.miniData.descender = s.header.descender;
  s.miniData.is2Bit = s.header.is2Bit;
  if (tablesOk) {
    // A failed kern build leaves the mini kern empty, so the page keeps its ligatures and kerns as none.
    applyKernLigaturePointers(s, s.miniData);
  }
  s.miniData.glyphMissHandler = &SdCardFont::onGlyphMiss;
  s.miniData.glyphMissCtx = &overflowCtx_[styleIdx];
  s.miniData.coverageHandler = &SdCardFont::onCoverageQuery;

  s.epdFont.data = &s.miniData;

  // Accumulate stats
  stats_.sdReadTimeMs += sdTime;
  stats_.seekCount += seekCount;
  stats_.uniqueGlyphs += validCount;
  stats_.bitmapBytes += totalBitmapSize;

  return missed;
}

// --- Cache management ---

void SdCardFont::clearCache() {
  clearOverflow();
  // Note: advance table is intentionally preserved here. It persists across
  // layout passes so repeated section indexing amortizes SD reads. Use
  // clearPersistentCache() to wipe it.
  for (uint8_t i = 0; i < MAX_STYLES; i++) {
    if (!hasStyle(i)) continue;
    resetStyleMiniData(styleData(i));
    applyGlyphMissCallback(i);
  }
}

// --- Advance table ---

void SdCardFont::clearPersistentCache() {
  // Clearing the cache is the one moment the heap is demonstrably better than
  // it was when the advance table was refused, so give it another chance.
  advanceTableOom_ = false;
  for (uint8_t i = 0; i < MAX_STYLES; i++) {
    delete[] advanceTable_[i];
    advanceTable_[i] = nullptr;
    advanceTableSize_[i] = 0;
  }
  // The kern/ligature class maps are the same kind of persistent measurement cache (~3KB per
  // loaded style) and reload from SD with one seek+read on the next ensure. Critically, they
  // load lazily DURING reading, which plants them in the middle of the region the font pages
  // and glyph slab occupy -- a later emergency release then frees around them and the two
  // freed halves cannot coalesce. Measured on device: the same releaseAllFontMemory that
  // lifts maxAlloc 61428 -> 102388 at book-open time (kern not yet loaded) moves it by ZERO
  // mid-read with kern resident. Every use site null-checks or re-ensures, so freeing here
  // is safe at any point outside an in-flight measurement.
  for (uint8_t i = 0; i < styleCount_; i++) {
    freeStyleKernLigatureData(styles_[i]);
    // The measure-kern rows share the advance table's lifetime: both exist to
    // serve layout measurement and both reload beside it on the next ensure.
    freeStyleMeasureKern(styles_[i]);
  }
}

bool SdCardFont::advanceTableLookup(uint8_t styleIdx, uint32_t codepoint, uint16_t* outAdvance) const {
  const AdvanceEntry* table = advanceTable_[styleIdx];
  const uint32_t size = advanceTableSize_[styleIdx];
  if (!table || size == 0) return false;
  uint32_t lo = 0, hi = size;
  while (lo < hi) {
    uint32_t mid = lo + (hi - lo) / 2;
    if (table[mid].codepoint < codepoint) {
      lo = mid + 1;
    } else {
      hi = mid;
    }
  }
  if (lo < size && table[lo].codepoint == codepoint) {
    if (outAdvance) *outAdvance = table[lo].advanceX;
    return true;
  }
  return false;
}

void SdCardFont::mergeIntoAdvanceTable(uint8_t styleIdx, const AdvanceEntry* sortedNew, uint32_t newCount) {
  if (newCount == 0) return;
  const uint32_t oldSize = advanceTableSize_[styleIdx];
  if (oldSize >= ADVANCE_CACHE_LIMIT) return;  // already full

  // Cap the merged size at ADVANCE_CACHE_LIMIT. Anything past the cap is
  // dropped from the tail of the sorted merge — a deterministic, bounded loss
  // that doesn't bias which codepoints get cached on subsequent passes.
  uint32_t mergedCap = oldSize + newCount;
  if (mergedCap > ADVANCE_CACHE_LIMIT) mergedCap = ADVANCE_CACHE_LIMIT;

  AdvanceEntry* merged = new (std::nothrow) AdvanceEntry[mergedCap];
  if (!merged) {
    LOG_ERR("SDCF", "mergeIntoAdvanceTable: alloc failed (%u entries) style %u", mergedCap, styleIdx);
    return;
  }

  const AdvanceEntry* a = advanceTable_[styleIdx];
  const AdvanceEntry* b = sortedNew;
  uint32_t i = 0, j = 0, k = 0;
  while (k < mergedCap && (i < oldSize || j < newCount)) {
    if (i < oldSize && (j >= newCount || a[i].codepoint <= b[j].codepoint)) {
      merged[k++] = a[i++];
    } else {
      merged[k++] = b[j++];
    }
  }

  delete[] advanceTable_[styleIdx];
  advanceTable_[styleIdx] = merged;
  advanceTableSize_[styleIdx] = k;
}

bool SdCardFont::hasAdvanceTable() const {
  for (uint8_t i = 0; i < MAX_STYLES; i++) {
    if (advanceTable_[i]) return true;
  }
  return false;
}

uint16_t SdCardFont::getAdvance(uint32_t codepoint, uint8_t style) const {
  style &= (MAX_STYLES - 1);
  if (!advanceTable_[style]) return 0;
  const AdvanceEntry* table = advanceTable_[style];
  const uint32_t size = advanceTableSize_[style];
  // Binary search sorted by codepoint
  uint32_t lo = 0, hi = size;
  while (lo < hi) {
    uint32_t mid = lo + (hi - lo) / 2;
    if (table[mid].codepoint < codepoint) {
      lo = mid + 1;
    } else {
      hi = mid;
    }
  }
  if (lo < size && table[lo].codepoint == codepoint) {
    return table[lo].advanceX;
  }
  return 0;
}

// Given a sorted array of unique codepoints, resolve glyph indices per style,
// batch-read advanceX from SD, and merge into the persistent advance table.
// Caller owns the codepoints buffer.
int SdCardFont::fetchAdvancesForCodepoints(uint32_t* codepoints, uint32_t cpCount, uint8_t styleMask) {
  int totalMissed = 0;
  for (uint8_t si = 0; si < MAX_STYLES; si++) {
    if (!(styleMask & (1 << si)) || !hasStyle(si)) continue;
    const auto& s = styleData(si);

    // Stop fetching once the cache is full — further inserts would be dropped
    // by the merge anyway. The renderer fast path tolerates missing entries
    // (returns 0); the slow path is still correct for those codepoints.
    if (advanceTableSize_[si] >= ADVANCE_CACHE_LIMIT) continue;

    // For each codepoint in `codepoints`, skip those already cached, then
    // resolve to a glyph index. Build a parallel array sorted by glyph index
    // for sequential SD reads.
    struct CpIdx {
      uint32_t codepoint;
      int32_t glyphIndex;
    };
    std::unique_ptr<CpIdx[]> mappings(new (std::nothrow) CpIdx[cpCount]);
    if (!mappings) {
      LOG_ERR("SDCF", "buildAdvanceTable: failed to allocate mappings for style %u", si);
      totalMissed += cpCount;
      continue;
    }

    uint32_t needCount = 0;
    uint32_t missedThisStyle = 0;
    const int32_t replacementIdx = findGlobalGlyphIndex(s, REPLACEMENT_GLYPH);
    for (uint32_t i = 0; i < cpCount; i++) {
      const uint32_t cp = codepoints[i];
      if (advanceTableLookup(si, cp, nullptr)) continue;  // already cached
      int32_t idx = findGlobalGlyphIndex(s, cp);
      if (idx < 0) {
        // The SECOND choke point for "this face cannot draw that", and the one
        // that matters on a shipped card. An SD reading font substitutes the
        // replacement glyph's ADVANCE here, so getTextAdvanceX finds a cached
        // advance and never reaches EpdFont::getGlyph -- where the other note()
        // lives. Without this line the ledger stays at zero for every book read
        // in an SD font, which is every book read as the device ships.
        missingglyphs::current().note(cp);
        if (replacementIdx < 0) {
          missedThisStyle++;
          continue;
        }
        idx = replacementIdx;
      }
      mappings[needCount].codepoint = cp;
      mappings[needCount].glyphIndex = idx;
      needCount++;
    }
    totalMissed += static_cast<int>(missedThisStyle);

    if (needCount == 0) continue;

    // Sort by glyph index so SD reads are mostly sequential.
    std::sort(mappings.get(), mappings.get() + needCount,
              [](const CpIdx& a, const CpIdx& b) { return a.glyphIndex < b.glyphIndex; });

    // Open file once and read advanceX for each needed glyph.
    HalFile file;
    if (!Storage.openFileForRead("SDCF", filePath_, file)) {
      LOG_ERR("SDCF", "buildAdvanceTable: failed to open .cpfont for style %u", si);
      continue;
    }

    std::unique_ptr<AdvanceEntry[]> staged(new (std::nothrow) AdvanceEntry[needCount]);
    if (!staged) {
      LOG_ERR("SDCF", "buildAdvanceTable: failed to allocate staging for style %u", si);
      file.close();
      continue;
    }

    uint32_t fetched = 0;
    EpdGlyph tempGlyph;
    int32_t lastReadIndex = INT32_MIN;
    for (uint32_t i = 0; i < needCount; i++) {
      int32_t gIdx = mappings[i].glyphIndex;
      uint32_t fileOff = s.glyphsFileOffset + static_cast<uint32_t>(gIdx) * sizeof(EpdGlyph);
      if (gIdx != lastReadIndex + 1) {
        if (!file.seekSet(fileOff)) {
          LOG_ERR("SDCF", "buildAdvanceTable: failed to seek to glyph %d (style %u)", gIdx, si);
          break;
        }
      }
      if (file.read(reinterpret_cast<uint8_t*>(&tempGlyph), sizeof(EpdGlyph)) != sizeof(EpdGlyph)) {
        LOG_ERR("SDCF", "buildAdvanceTable: short glyph read (style %u, glyph %d)", si, gIdx);
        break;
      }
      lastReadIndex = gIdx;
      staged[fetched].codepoint = mappings[i].codepoint;
      // A corrupt entry measures as zero width, as it draws as nothing (upstream c1d99e569).
      staged[fetched].advanceX = glyphGeometryFitsData(tempGlyph, s.header.is2Bit) ? tempGlyph.advanceX : 0;
      fetched++;
    }
    file.close();

    if (fetched > 0) {
      // Sort staged by codepoint, then merge into the persistent table.
      std::sort(staged.get(), staged.get() + fetched,
                [](const AdvanceEntry& a, const AdvanceEntry& b) { return a.codepoint < b.codepoint; });
      mergeIntoAdvanceTable(si, staged.get(), fetched);
    }

    LOG_DBG("SDCF", "Advance table style %u: +%u from SD, total=%u/%u", si, fetched, advanceTableSize_[si],
            ADVANCE_CACHE_LIMIT);
  }

  return totalMissed;
}

template <typename Iter>
int SdCardFont::buildAdvanceTableRange(Iter begin, Iter end, bool includeSpace, bool includeHyphen, uint8_t styleMask,
                                       const char* extraText) {
  if (!loaded_) return -1;
  styleMask = resolveStyleMask(styleMask);
  if (styleMask == 0) return 0;

  unsigned long startMs = millis();

  // +2 reserved slots for space and hyphen injected after the main scan.
  static constexpr uint32_t MAX_UNIQUE_CODEPOINTS = 4096;

  // GROWS FROM SMALL RATHER THAN ASKING FOR THE CAP UP FRONT (B-040).
  //
  // This used to allocate the worst case every time: 4096 codepoints is 16 KB,
  // new[]-ed and freed on every call. On the owner's card that allocation
  // failed THIRTEEN TIMES in a row and the boot ended in abort() -- and on a
  // device with ~400 KB the interesting number is not the total free heap but
  // the largest CONTIGUOUS block, which a 16 KB request outlives long after
  // churn has broken the heap up. Asking for the cap on a page that needs two
  // hundred codepoints spent the scarcest resource on the commonest call.
  //
  // Real text needs a fraction of the cap, so start at 256 and quadruple only
  // when a scan actually fills the buffer. The scan is restarted after a
  // growth rather than resumed: collectUniqueCodepoints dedupes, so a rescan is
  // idempotent, and at most two growths separate 256 from the cap.
  //
  // A growth that FAILS is not fatal. The buffer already holds a full set of
  // codepoints and `hitCap` already means "layout may be approximate" -- a
  // documented, survivable outcome that this function has always been able to
  // return. Only the first, smallest allocation can still fail the call
  // outright, and at 1 KB it is the one most likely to succeed.
  // ONE FAILURE PER CACHE GENERATION, NOT ONE PER TEXT BLOCK.
  //
  // buildAdvanceTable is called once per text block laid out, so a page is a
  // dozen-plus calls. When the heap is too tight for this buffer it is too
  // tight for all of them, and retrying achieved nothing except to hammer the
  // heap at its worst moment -- the B-040 crash report is thirteen identical
  // failures in 355 ms, immediately before an abort.
  //
  // The retry was not even the expensive part. A missing advance table makes
  // getTextAdvanceX fall through to per-glyph getGlyph -> onGlyphMiss, which is
  // a file open, two seeks, two reads and a bitmap allocation PER GLYPH.
  // MEASURED over 20 real paragraphs: 0 allocations and 0 file opens with the
  // table present, versus 2,829 allocations, 190,789 bytes and 1,415 file opens
  // without it. That amplification is what turns a 1 KB refusal here into an
  // abort somewhere else a few hundred milliseconds later.
  //
  // Latching does not make layout worse: the fallback path is identical either
  // way. It just stops paying the allocator thirteen times to be told no.
  if (advanceTableOom_) return -1;

  // NOTHING TO COLLECT ONCE EVERY REQUESTED TABLE IS FULL (upstream 83df537d1).
  // mergeIntoAdvanceTable() takes nothing into a full table and
  // fetchAdvancesForCodepoints() skips full styles, and a table is only cleared
  // on unload or clearPersistentCache(), so on CJK text most calls were a
  // scratch allocation, an O(n^2) dedup and a sort for nothing. A style that
  // kerns stays open even when full: the measure-kern rows below ride this same
  // codepoint list and must still learn the classes of new codepoints.
  bool anyOpen = false;
  for (uint8_t si = 0; si < MAX_STYLES && !anyOpen; si++) {
    if (!(styleMask & (1 << si)) || !hasStyle(si)) continue;
    const auto& h = styleData(si).header;
    anyOpen = advanceTableSize_[si] < ADVANCE_CACHE_LIMIT || (h.kernLeftEntryCount != 0 && h.kernRightClassCount != 0);
  }
  if (!anyOpen) {
    stats_.prewarmTotalMs = millis() - startMs;
    return 0;
  }

  uint32_t capacity = 256;
  uint32_t* codepoints = new (std::nothrow) uint32_t[capacity + 2];
  if (!codepoints) {
    LOG_ERR(
        "SDCF",
        "buildAdvanceTable: no memory for the %u-byte codepoint buffer; measuring per glyph until the cache is cleared",
        (capacity + 2) * 4);
    advanceTableOom_ = true;
    return -1;
  }
  uint32_t cpCount = 0;
  bool hitCap = false;

  for (;;) {
    cpCount = 0;
    hitCap = false;
    for (auto it = begin; it != end && !hitCap; ++it) {
      hitCap = collectUniqueCodepoints(asCStr(*it), codepoints, cpCount, capacity);
    }
    if (extraText && !hitCap) {
      hitCap = collectUniqueCodepoints(extraText, codepoints, cpCount, capacity);
    }
    if (!hitCap || capacity >= MAX_UNIQUE_CODEPOINTS) break;

    const uint32_t nextCapacity = std::min<uint32_t>(capacity * 4, MAX_UNIQUE_CODEPOINTS);
    uint32_t* grown = new (std::nothrow) uint32_t[nextCapacity + 2];
    if (!grown) {
      LOG_ERR("SDCF", "buildAdvanceTable: could not grow codepoint buffer to %u; layout may be approximate",
              nextCapacity);
      break;
    }
    delete[] codepoints;
    codepoints = grown;
    capacity = nextCapacity;
  }

  if (includeSpace && std::none_of(codepoints, codepoints + cpCount, [](uint32_t c) { return c == ' '; }))
    codepoints[cpCount++] = ' ';
  if (includeHyphen && std::none_of(codepoints, codepoints + cpCount, [](uint32_t c) { return c == '-'; }))
    codepoints[cpCount++] = '-';

  if (hitCap) {
    LOG_ERR("SDCF", "buildAdvanceTable: unique codepoint cap (%u) hit, layout may be approximate", capacity);
  }
  std::sort(codepoints, codepoints + cpCount);
  int totalMissed = fetchAdvancesForCodepoints(codepoints, cpCount, styleMask);
  // Measure-time kern rows ride the same pass (2026-08-22, audit P0): the
  // measurement fast paths in GfxRenderer read them via getMeasureKern, so
  // layout kerns with exactly the cells drawText will. Cumulative like the
  // advance table — a covered paragraph costs zero SD reads here.
  for (uint8_t si = 0; si < MAX_STYLES; si++) {
    if (!(styleMask & (1u << si)) || !hasStyle(si)) continue;
    loadMeasureKernRows(styleData(si), codepoints, cpCount);
  }
  delete[] codepoints;
  stats_.prewarmTotalMs = millis() - startMs;
  return totalMissed;
}

int SdCardFont::buildAdvanceTable(const char* utf8Text, uint8_t styleMask, const char* extraText) {
  return buildAdvanceTableRange(&utf8Text, &utf8Text + 1, false, false, styleMask, extraText);
}

int SdCardFont::buildAdvanceTable(const std::deque<std::string>& words, bool includeHyphen, uint8_t styleMask,
                                  const char* extraText) {
  return buildAdvanceTableRange(words.begin(), words.end(), words.size() > 1, includeHyphen, styleMask, extraText);
}

// --- Stats ---

void SdCardFont::logStats(const char* label) {
  LOG_DBG("SDCF", "[%s] total=%ums sd_read=%ums seeks=%u glyphs=%u bitmap=%u bytes", label, stats_.prewarmTotalMs,
          stats_.sdReadTimeMs, stats_.seekCount, stats_.uniqueGlyphs, stats_.bitmapBytes);
}

void SdCardFont::resetStats() { stats_ = Stats{}; }

// --- Public accessors ---

EpdFont* SdCardFont::getEpdFont(uint8_t style) {
  style &= (MAX_STYLES - 1);
  if (!hasStyle(style)) return nullptr;
  return &styleData(style).epdFont;
}

bool SdCardFont::hasStyle(uint8_t style) const { return styleSlots_[style & (MAX_STYLES - 1)] != 0; }

uint8_t SdCardFont::resolveStyle(uint8_t style) const {
  static const uint8_t kFallbacks[MAX_STYLES][MAX_STYLES] = {
      // REGULAR: REGULAR -> BOLD -> ITALIC -> BOLD_ITALIC
      {EpdFontFamily::REGULAR, EpdFontFamily::BOLD, EpdFontFamily::ITALIC, EpdFontFamily::BOLD_ITALIC},
      // BOLD: BOLD -> REGULAR -> BOLD_ITALIC -> ITALIC
      {EpdFontFamily::BOLD, EpdFontFamily::REGULAR, EpdFontFamily::BOLD_ITALIC, EpdFontFamily::ITALIC},
      // ITALIC: ITALIC -> REGULAR -> BOLD_ITALIC -> BOLD
      {EpdFontFamily::ITALIC, EpdFontFamily::REGULAR, EpdFontFamily::BOLD_ITALIC, EpdFontFamily::BOLD},
      // BOLD_ITALIC: BOLD_ITALIC -> BOLD -> ITALIC -> REGULAR
      {EpdFontFamily::BOLD_ITALIC, EpdFontFamily::BOLD, EpdFontFamily::ITALIC, EpdFontFamily::REGULAR},
  };

  const uint8_t styleBits = style & (MAX_STYLES - 1);
  for (uint8_t candidate : kFallbacks[styleBits]) {
    if (hasStyle(candidate)) return candidate;
  }
  return EpdFontFamily::REGULAR;
}

uint8_t SdCardFont::resolveStyleMask(uint8_t styleMask) const {
  uint8_t resolvedMask = 0;
  for (uint8_t si = 0; si < MAX_STYLES; si++) {
    if (styleMask & (1 << si)) {
      resolvedMask |= static_cast<uint8_t>(1u << resolveStyle(si));
    }
  }
  return resolvedMask;
}

// --- On-demand glyph loading (overflow buffer) ---

const EpdGlyph* SdCardFont::onGlyphMiss(void* ctx, uint32_t codepoint) {
  auto* oc = static_cast<OverflowContext*>(ctx);
  auto* self = oc->self;
  uint8_t styleIdx = oc->styleIdx;

  if (!self->loaded_ || styleIdx >= MAX_STYLES || !self->hasStyle(styleIdx)) return nullptr;
  const auto& s = self->styleData(styleIdx);
  if (!s.fullIntervals && !s.bmpIntervals) return nullptr;

  // Check overflow cache first (matching both codepoint and style)
  for (uint32_t i = 0; i < self->overflowCount_; i++) {
    if (self->overflow_[i].codepoint == codepoint && self->overflow_[i].styleIdx == styleIdx) {
      self->overflow_[i].lastUse = ++self->overflowUseTick_;  // keep the hot set resident
      return &self->overflow_[i].glyph;
    }
  }

  // Look up global glyph index via full intervals
  int32_t globalIdx = self->findGlobalGlyphIndex(s, codepoint);
  if (globalIdx < 0) return nullptr;

  // Pick overflow slot: first unoccupied, else evict the least-recently-used
  // entry (see the OverflowEntry comment in the header for why not
  // round-robin). Read into temporaries first so the existing slot stays valid
  // if SD I/O fails. Bookkeeping (count/stamps) is deferred until after all
  // I/O succeeds to avoid inconsistent state.
  const bool wasAtCapacity = (self->overflowCount_ == OVERFLOW_CAPACITY);
  uint32_t slot = self->overflowCount_;
  if (wasAtCapacity) {
    slot = 0;
    for (uint32_t i = 1; i < OVERFLOW_CAPACITY; i++) {
      if (self->overflow_[i].lastUse < self->overflow_[slot].lastUse) slot = i;
    }
  }

  // Read glyph metadata into temporary
  HalFile file;
  if (!Storage.openFileForRead("SDCF", self->filePath_, file)) {
    LOG_ERR("SDCF", "Overflow: failed to open .cpfont");
    return nullptr;
  }

  EpdGlyph tempGlyph = {};
  uint32_t glyphFileOff = s.glyphsFileOffset + static_cast<uint32_t>(globalIdx) * sizeof(EpdGlyph);
  if (!file.seekSet(glyphFileOff)) {
    LOG_ERR("SDCF", "Overflow: failed to seek to glyph for U+%04X style %u", codepoint, styleIdx);
    file.close();
    return nullptr;
  }
  if (file.read(reinterpret_cast<uint8_t*>(&tempGlyph), sizeof(EpdGlyph)) != sizeof(EpdGlyph)) {
    LOG_ERR("SDCF", "Overflow: failed to read glyph metadata for U+%04X style %u", codepoint, styleIdx);
    return nullptr;
  }
  if (!glyphGeometryFitsData(tempGlyph, s.header.is2Bit)) {
    LOG_ERR("SDCF", "Overflow: U+%04X style %u declares %ux%u px in %u bytes -- refused", codepoint, styleIdx,
            tempGlyph.width, tempGlyph.height, tempGlyph.dataLength);
    return nullptr;
  }

  // Read bitmap data into temporary (if any)
  uint8_t* tempBitmap = nullptr;
  if (tempGlyph.dataLength > 0) {
    tempBitmap = new (std::nothrow) uint8_t[tempGlyph.dataLength];
    if (!tempBitmap) {
      LOG_ERR("SDCF", "Overflow: failed to allocate %u bytes for U+%04X bitmap", tempGlyph.dataLength, codepoint);
      return nullptr;
    }
    if (!file.seekSet(s.bitmapFileOffset + tempGlyph.dataOffset)) {
      LOG_ERR("SDCF", "Overflow: failed to seek to bitmap for U+%04X", codepoint);
      delete[] tempBitmap;
      file.close();
      return nullptr;
    }
    if (file.read(tempBitmap, tempGlyph.dataLength) != static_cast<int>(tempGlyph.dataLength)) {
      LOG_ERR("SDCF", "Overflow: failed to read bitmap for U+%04X", codepoint);
      delete[] tempBitmap;
      return nullptr;
    }
  }

  // All reads succeeded — commit to slot
  if (wasAtCapacity) {
    delete[] self->overflow_[slot].bitmap;
  } else {
    self->overflowCount_++;
  }
  self->overflow_[slot].glyph = tempGlyph;
  self->overflow_[slot].bitmap = tempBitmap;
  self->overflow_[slot].codepoint = codepoint;
  self->overflow_[slot].styleIdx = styleIdx;
  self->overflow_[slot].lastUse = ++self->overflowUseTick_;

  // Per-load logging is only useful while the cache is behaving (a handful of
  // genuinely rare glyphs). Once loads exceed capacity the caller is cycling a
  // working set through the cache and per-load lines would flood the log at SD
  // speed — drop to a 1-in-256 summary that names the problem instead.
  const uint32_t loads = ++self->overflowLoadsSinceClear_;
  if (loads <= OVERFLOW_CAPACITY) {
    LOG_DBG("SDCF", "Overflow: loaded U+%04X style %u on demand (slot %u/%u)", codepoint, styleIdx, slot,
            OVERFLOW_CAPACITY);
  } else if ((loads & 0xFF) == 0) {
    LOG_DBG("SDCF", "Overflow: %u on-demand loads since cache clear — working set exceeds %u slots, missing prewarm?",
            loads, OVERFLOW_CAPACITY);
  }

  return &self->overflow_[slot].glyph;
}

bool SdCardFont::isOverflowGlyph(const EpdGlyph* glyph) const {
  for (uint32_t i = 0; i < overflowCount_; i++) {
    if (&overflow_[i].glyph == glyph) return true;
  }
  return false;
}

const uint8_t* SdCardFont::getOverflowBitmap(const EpdGlyph* glyph) const {
  for (uint32_t i = 0; i < overflowCount_; i++) {
    if (&overflow_[i].glyph == glyph) {
      return overflow_[i].bitmap;
    }
  }
  return nullptr;
}

SdCardFont* SdCardFont::fromMissCtx(void* ctx) { return static_cast<OverflowContext*>(ctx)->self; }
