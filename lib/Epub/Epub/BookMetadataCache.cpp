#include "BookMetadataCache.h"

#include <BufferedFile.h>
#include <Logging.h>
#include <Memory.h>
#include <Serialization.h>
#include <Utf8.h>
#include <ZipFile.h>

#include <deque>
#include <mutex>
#include <utility>

#include "Epub/BookNotes.h"
#include "FsHelpers.h"

namespace {
// The render task and the main loop both ask for cumulative sizes, and the
// window below is shared state (upstream 7365c1acd).
std::mutex sizeWindowLock;
// v11, 2026-08-23: NOT a format change. Epub::load() returns early on a warm
// cache, ABOVE the only call to scanZipForBookNotes(), so every book already
// indexed on a card silently skipped the notes added that day -- DRM, ignored
// embedded fonts, no table of contents, unresolved TOC entries. Worse, a book
// whose TOC is non-UTF-8 was parsed by the older firmware, FAILED, and
// committed its cache anyway: the same day taught five parsers to decode it,
// and the warm path never re-parses, so 'non-UTF-8 books open now' was true
// only of books not yet indexed. An existing library kept an empty Select
// Chapter forever.
//
// The rule this restates, from Section.cpp's own ladder: bump when the format
// changes, when pagination changes, OR when anything the cached pass DECIDED
// changes. A cache is not only a layout; it is a record of conclusions, and a
// conclusion reached by code that has since been fixed is stale.
// v12, 2026-11-08: NOT a format change either; upstream 99724aa79 (#3001).
// The OPF parser matched elements by literal qualified name ("dc:title",
// "opf:spine"), so a package that binds Dublin Core or OPF to another prefix,
// or uses none, cached an empty title, author or language. It matches on the
// local name now, and by the v11 rule a cached conclusion reached by the old
// matcher is stale.
// v13: upstream f437bb506. utf8ComposeNfc() now composes conjoining Hangul
// jamo, and titles and TOC labels are cached through it (Epub.cpp,
// BookMetadataCache.cpp), so a cached NFD Korean title is stale.
// v14: upstream 652ae0d83 (its OPF metadata-text fix only). Title, author and
// language collapse whitespace, clamp at 512 bytes, and an author split across
// two character-data callbacks (a character reference) is no longer cut by
// ", "; the author is NFC too. A cached v13 author can read "Bront, ë".
// v15: upstream f7e5e655d. TOC titles are stored without soft hyphens (U+00AD), which the fonts draw
// as a visible hyphen; a cached v14 label from a pre-hyphenated book shows them.
constexpr uint8_t BOOK_CACHE_VERSION = 15;
// Written into Header A while the file is still being built, and overwritten
// with BOOK_CACHE_VERSION only once every byte is down. load() rejects it as a
// version mismatch and rebuilds, so a file interrupted at any point -- a crash,
// a short write, or the zip.open() early return -- is never mistaken for a
// valid cache. Same protocol and same reasoning as SECTION_FILE_INCOMPLETE_VERSION.
constexpr uint8_t BOOK_CACHE_INCOMPLETE_VERSION = 0;
constexpr char bookBinFile[] = "/book.bin";
constexpr char tmpSpineBinFile[] = "/spine.bin.tmp";
constexpr char tmpTocBinFile[] = "/toc.bin.tmp";
// Buffer size for the buildBookBin streams. 3 buffers x 4KB, transient (freed on
// return); 4KB = 8 SD sectors per transfer, enough to stop the sector-cache thrash.
constexpr size_t BUILD_IO_BUFFER_SIZE = 4096;

// Entry (de)serializers, templated so they run over HalFile and the Buffered*
// wrappers alike (two instantiations each -- a few hundred bytes of flash, in
// exchange for the build path streaming at SD speed instead of per-pod).
template <typename F>
uint32_t writeSpineEntryTo(F& file, const BookMetadataCache::SpineEntry& entry) {
  const uint32_t pos = file.position();
  serialization::writeString(file, entry.href);
  serialization::writePod(file, entry.cumulativeSize);
  serialization::writePod(file, entry.tocIndex);
  return pos;
}

template <typename F>
uint32_t writeTocEntryTo(F& file, const BookMetadataCache::TocEntry& entry) {
  const uint32_t pos = file.position();
  serialization::writeString(file, entry.title);
  serialization::writeString(file, entry.href);
  serialization::writeString(file, entry.anchor);
  serialization::writePod(file, entry.level);
  serialization::writePod(file, entry.spineIndex);
  return pos;
}

template <typename F>
BookMetadataCache::SpineEntry readSpineEntryFrom(F& file) {
  BookMetadataCache::SpineEntry entry;
  serialization::readString(file, entry.href);
  serialization::readPod(file, entry.cumulativeSize);
  serialization::readPod(file, entry.tocIndex);
  return entry;
}

template <typename F>
BookMetadataCache::TocEntry readTocEntryFrom(F& file) {
  BookMetadataCache::TocEntry entry;
  serialization::readString(file, entry.title);
  serialization::readString(file, entry.href);
  serialization::readString(file, entry.anchor);
  serialization::readPod(file, entry.level);
  serialization::readPod(file, entry.spineIndex);
  return entry;
}
}  // namespace

/* ============= WRITING / BUILDING FUNCTIONS ================ */

bool BookMetadataCache::beginWrite() {
  buildMode = true;
  spineCount = 0;
  tocCount = 0;
  LOG_DBG("BMC", "Entering write mode");
  return true;
}

bool BookMetadataCache::beginContentOpfPass() {
  LOG_DBG("BMC", "Beginning content opf pass");

  // Open spine file for writing
  if (!Storage.openFileForWrite("BMC", cachePath + tmpSpineBinFile, spineFile)) {
    return false;
  }
  // Wrapper OOM is fine: createSpineEntry falls back to unbuffered writes.
  passOut = makeUniqueNoThrow<serialization::BufferedFileWriter>(spineFile, BUILD_IO_BUFFER_SIZE);
  return true;
}

bool BookMetadataCache::endContentOpfPass() {
  const bool flushed = !passOut || passOut->flush();
  passOut.reset();
  // Explicit close() required: member variable persists beyond function scope
  spineFile.close();
  if (!flushed) {
    LOG_ERR("BMC", "Failed writing spine tmp file");
  }
  return flushed;
}

bool BookMetadataCache::beginTocPass() {
  LOG_DBG("BMC", "Beginning toc pass");

  if (!Storage.openFileForRead("BMC", cachePath + tmpSpineBinFile, spineFile)) {
    return false;
  }
  if (!Storage.openFileForWrite("BMC", cachePath + tmpTocBinFile, tocFile)) {
    // Explicit close() required: member variable persists beyond function scope
    spineFile.close();
    return false;
  }

  spineHrefIndex.reset();
  if (spineCount >= LARGE_SPINE_THRESHOLD) {
    spineHrefIndex = makeUniqueNoThrow<std::deque<SpineHrefIndexEntry>>();
    if (!spineHrefIndex) {
      // createTocEntry then scans the spine file for every TOC entry.
      LOG_ERR("BMC", "Failed to allocate %u B spine href index; scanning %d spine items per TOC entry",
              static_cast<unsigned>(sizeof(std::deque<SpineHrefIndexEntry>)), spineCount);
    }
  }
  if (spineHrefIndex) {
    spineHrefIndex->resize(spineCount);
    spineFile.seek(0);
    for (int i = 0; i < spineCount; i++) {
      const uint32_t offset = static_cast<uint32_t>(spineFile.position());
      auto entry = readSpineEntry(spineFile);
      SpineHrefIndexEntry idx;
      idx.hrefHash = fnvHash64(entry.href);
      idx.hrefOffset = offset;
      idx.hrefLen = static_cast<uint16_t>(entry.href.size());
      idx.spineIndex = static_cast<int16_t>(i);
      (*spineHrefIndex)[i] = idx;
    }
    std::sort(spineHrefIndex->begin(), spineHrefIndex->end(),
              [](const SpineHrefIndexEntry& a, const SpineHrefIndexEntry& b) {
                return a.hrefHash < b.hrefHash || (a.hrefHash == b.hrefHash && a.hrefLen < b.hrefLen);
              });
    spineFile.seek(0);
    LOG_DBG("BMC", "Using fast index for %d spine items", spineCount);
  }

  // Wrapper OOM is fine: createTocEntry falls back to unbuffered writes.
  passOut = makeUniqueNoThrow<serialization::BufferedFileWriter>(tocFile, BUILD_IO_BUFFER_SIZE);
  return true;
}

bool BookMetadataCache::endTocPass() {
  const bool flushed = !passOut || passOut->flush();
  passOut.reset();
  if (!flushed) {
    LOG_ERR("BMC", "Failed writing toc tmp file");
  }
  // Explicit close() required: member variables persist beyond function scope
  tocFile.close();
  spineFile.close();

  spineHrefIndex.reset();

  return flushed;
}

bool BookMetadataCache::endWrite() {
  if (!buildMode) {
    LOG_DBG("BMC", "endWrite called but not in build mode");
    return false;
  }

  buildMode = false;
  LOG_DBG("BMC", "Wrote %d spine, %d TOC entries", spineCount, tocCount);
  return true;
}

bool BookMetadataCache::buildBookBin(const std::string& epubPath, const BookMetadata& metadata) {
  // Open all three files, writing to meta, reading from spine and toc
  if (!Storage.openFileForWrite("BMC", cachePath + bookBinFile, bookFile)) {
    return false;
  }

  if (!Storage.openFileForRead("BMC", cachePath + tmpSpineBinFile, spineFile)) {
    // Explicit close() required: member variable persists beyond function scope
    bookFile.close();
    return false;
  }

  if (!Storage.openFileForRead("BMC", cachePath + tmpTocBinFile, tocFile)) {
    // Explicit close() required: member variables persist beyond function scope
    bookFile.close();
    spineFile.close();
    return false;
  }

  // Buffered streams for the whole build: every access below is sequential per
  // file, but interleaved ACROSS files, which thrashes SdFat's single shared
  // sector cache when unbuffered (one 512B SD transaction per 4-byte pod --
  // measured 31s for a 1,732-spine omnibus). Three 4KB buffers, freed on return.
  serialization::BufferedFileWriter bookOut(bookFile, BUILD_IO_BUFFER_SIZE);
  serialization::BufferedFileReader spineIn(spineFile, BUILD_IO_BUFFER_SIZE);
  serialization::BufferedFileReader tocIn(tocFile, BUILD_IO_BUFFER_SIZE);

  constexpr uint32_t headerASize =
      sizeof(BOOK_CACHE_VERSION) + /* LUT Offset */ sizeof(uint32_t) + sizeof(spineCount) + sizeof(tocCount);
  const uint32_t metadataSize = metadata.title.size() + metadata.author.size() + metadata.language.size() +
                                metadata.coverItemHref.size() + metadata.textReferenceHref.size() +
                                sizeof(uint32_t) * 5;
  const uint32_t lutSize = sizeof(uint32_t) * spineCount + sizeof(uint32_t) * tocCount;
  const uint32_t lutOffset = headerASize + metadataSize;

  // Header A.
  //
  // THE VERSION BYTE IS THE COMMIT POINT, so a sentinel goes in here and the
  // real version is written last -- exactly what Section.cpp does and says why
  // ("an incomplete file is never mistaken for a valid one"). book.bin never
  // got that protocol, and it is the one that poisons permanently: load()
  // accepts whatever it finds with no size check, Epub::load then takes the
  // warm path, and NOTHING else ever deletes book.bin. Chapters fail to open
  // and the progress bar reports uninitialised values for the life of the book.
  //
  // The non-power-loss trigger is the `!zip.open()` early return below: by that
  // line Header A, the metadata and both LUTs are in the writer, so for any
  // book whose LUTs exceed the 4 KB buffer (~1000 spine+TOC entries) at least
  // one flush has already reached the card.
  serialization::writePod(bookOut, BOOK_CACHE_INCOMPLETE_VERSION);
  serialization::writePod(bookOut, lutOffset);
  serialization::writePod(bookOut, spineCount);
  serialization::writePod(bookOut, tocCount);
  // Metadata
  serialization::writeString(bookOut, metadata.title);
  serialization::writeString(bookOut, metadata.author);
  serialization::writeString(bookOut, metadata.language);
  serialization::writeString(bookOut, metadata.coverItemHref);
  serialization::writeString(bookOut, metadata.textReferenceHref);

  // Loop through spine entries, writing LUT positions
  spineIn.seek(0);
  for (int i = 0; i < spineCount; i++) {
    const uint32_t pos = spineIn.position();
    readSpineEntryFrom(spineIn);
    serialization::writePod(bookOut, pos + lutOffset + lutSize);
  }
  // Total size of the spine tmp file: entries land in book.bin after the toc LUT
  // and the full spine block, so toc LUT positions are offset by it.
  const auto spineBytes = static_cast<uint32_t>(spineIn.position());

  // Loop through toc entries, writing LUT positions
  tocIn.seek(0);
  for (int i = 0; i < tocCount; i++) {
    const uint32_t pos = tocIn.position();
    readTocEntryFrom(tocIn);
    serialization::writePod(bookOut, pos + lutOffset + lutSize + spineBytes);
  }

  // LUTs complete
  // Loop through spines from spine file matching up TOC indexes, calculating cumulative size and writing to book.bin

  // Build spineIndex->tocIndex mapping in one pass (O(n) instead of O(n*m))
  std::deque<int16_t> spineToTocIndex(spineCount, -1);
  tocIn.seek(0);
  for (int j = 0; j < tocCount; j++) {
    auto tocEntry = readTocEntryFrom(tocIn);
    if (tocEntry.spineIndex >= 0 && tocEntry.spineIndex < spineCount) {
      if (spineToTocIndex[tocEntry.spineIndex] == -1) {
        spineToTocIndex[tocEntry.spineIndex] = static_cast<int16_t>(j);
      }
    }
  }

  ZipFile zip(epubPath);
  // Pre-open zip file to speed up size calculations
  if (!zip.open()) {
    LOG_ERR("BMC", "Could not open EPUB zip for size calculations");
    // Explicit close() required: member variables persist beyond function scope
    bookFile.close();
    spineFile.close();
    tocFile.close();
    // The sentinel version already makes this file unloadable, but remove it
    // too: leaving a half-written book.bin on the card costs a rebuild on every
    // open and there is nothing in it worth keeping.
    Storage.remove((cachePath + bookBinFile).c_str());
    return false;
  }
  // NOTE: We intentionally skip calling loadAllFileStatSlims() here.
  // For large EPUBs (2000+ chapters), pre-loading all ZIP central directory entries
  // into memory causes OOM crashes on ESP32-C3's limited ~380KB RAM.
  // Instead, for large books we use a one-pass batch lookup that scans the ZIP
  // central directory once and matches against spine targets using hash comparison.
  // This is O(n*log(m)) instead of O(n*m) while avoiding memory exhaustion.
  // See: https://github.com/crosspoint-reader/crosspoint-reader/issues/134

  std::deque<uint32_t> spineSizes;
  bool useBatchSizes = false;

  if (spineCount >= LARGE_SPINE_THRESHOLD) {
    LOG_DBG("BMC", "Using batch size lookup for %d spine items", spineCount);

    // Targets cost 16 B per spine item, and a deque that cannot grow aborts
    // under -fno-exceptions, so a book with thousands of chapters used to die
    // here. Look sizes up SIZE_LOOKUP_CHUNK items at a time instead: one more
    // central-directory scan per chunk, a bounded working set (upstream #3733).
    std::deque<ZipFile::SizeTarget> targets;
    spineSizes.resize(spineCount, 0);
    int matched = 0;

    spineIn.seek(0);
    for (int i = 0; i < spineCount; i++) {
      auto entry = readSpineEntryFrom(spineIn);
      std::string path = FsHelpers::normalisePath(entry.href);

      ZipFile::SizeTarget t;
      t.hash = ZipFile::fnvHash64(path.c_str(), path.size());
      t.len = static_cast<uint16_t>(path.size());
      t.index = static_cast<uint16_t>(i);
      targets.push_back(t);
      if (targets.size() < SIZE_LOOKUP_CHUNK && i + 1 < spineCount) continue;

      std::sort(targets.begin(), targets.end(), [](const ZipFile::SizeTarget& a, const ZipFile::SizeTarget& b) {
        return a.hash < b.hash || (a.hash == b.hash && a.len < b.len);
      });
      matched += zip.fillUncompressedSizes(targets, spineSizes);
      targets.clear();
    }
    LOG_DBG("BMC", "Batch lookup matched %d/%d spine items", matched, spineCount);

    targets.clear();
    targets.shrink_to_fit();

    useBatchSizes = true;
  }

  uint32_t cumSize = 0;
  spineIn.seek(0);
  int lastSpineTocIndex = -1;
  for (int i = 0; i < spineCount; i++) {
    auto spineEntry = readSpineEntryFrom(spineIn);

    spineEntry.tocIndex = spineToTocIndex[i];

    // Not a huge deal if we don't fine a TOC entry for the spine entry, this is expected behavior for EPUBs
    // Logging here is for debugging
    if (spineEntry.tocIndex == -1) {
      LOG_DBG("BMC", "Warning: Could not find TOC entry for spine item %d: %s, using title from last section", i,
              spineEntry.href.c_str());
      spineEntry.tocIndex = lastSpineTocIndex;
    }
    lastSpineTocIndex = spineEntry.tocIndex;

    size_t itemSize = 0;
    if (useBatchSizes) {
      itemSize = spineSizes[i];
      if (itemSize == 0) {
        const std::string path = FsHelpers::normalisePath(spineEntry.href);
        if (!zip.getInflatedFileSize(path.c_str(), &itemSize)) {
          LOG_ERR("BMC", "Warning: Could not get size for spine item: %s", path.c_str());
        }
      }
    } else {
      const std::string path = FsHelpers::normalisePath(spineEntry.href);
      if (!zip.getInflatedFileSize(path.c_str(), &itemSize)) {
        LOG_ERR("BMC", "Warning: Could not get size for spine item: %s", path.c_str());
      }
    }

    cumSize += itemSize;
    spineEntry.cumulativeSize = cumSize;

    // Write out spine data to book.bin
    writeSpineEntryTo(bookOut, spineEntry);
  }
  // Close opened zip file
  zip.close();

  // Loop through toc entries from toc file writing to book.bin
  tocIn.seek(0);
  for (int i = 0; i < tocCount; i++) {
    auto tocEntry = readTocEntryFrom(tocIn);
    writeTocEntryTo(bookOut, tocEntry);
  }

  bool written = bookOut.flush();

  // ...then commit, by overwriting the sentinel with the real version. A crash,
  // a short write, or the early return above all leave version 0, which load()
  // rejects as a mismatch and rebuilds.
  if (written) {
    bookFile.seek(0);
    serialization::writePod(bookFile, BOOK_CACHE_VERSION);
    bookFile.flush();
  }

  // Explicit close() required: member variables persist beyond function scope
  bookFile.close();
  spineFile.close();
  tocFile.close();

  if (!written) {
    // A short write (card full/removed) would leave a truncated book.bin that
    // still passes the version check on load; remove it so the next open rebuilds.
    LOG_ERR("BMC", "Failed writing book.bin, removing truncated file");
    Storage.remove((cachePath + bookBinFile).c_str());
    return false;
  }

  LOG_DBG("BMC", "Successfully built book.bin");
  return true;
}

bool BookMetadataCache::cleanupTmpFiles() const {
  const auto spineBinFile = cachePath + tmpSpineBinFile;
  if (Storage.exists(spineBinFile.c_str())) {
    Storage.remove(spineBinFile.c_str());
  }
  const auto tocBinFile = cachePath + tmpTocBinFile;
  if (Storage.exists(tocBinFile.c_str())) {
    Storage.remove(tocBinFile.c_str());
  }
  return true;
}

uint32_t BookMetadataCache::writeSpineEntry(HalFile& file, const SpineEntry& entry) const {
  return writeSpineEntryTo(file, entry);
}

uint32_t BookMetadataCache::writeTocEntry(HalFile& file, const TocEntry& entry) const {
  return writeTocEntryTo(file, entry);
}

// Note: for the LUT to be accurate, this **MUST** be called for all spine items before `addTocEntry` is ever called
// this is because in this function we're marking positions of the items
void BookMetadataCache::createSpineEntry(const std::string& href) {
  if (!buildMode || !spineFile) {
    LOG_DBG("BMC", "createSpineEntry called but not in build mode");
    return;
  }

  const SpineEntry entry(href, 0, -1);
  if (passOut) {
    writeSpineEntryTo(*passOut, entry);
  } else {
    writeSpineEntry(spineFile, entry);
  }
  spineCount++;
}

void BookMetadataCache::createTocEntry(const std::string& title, const std::string& href, const std::string& anchor,
                                       const uint8_t level) {
  if (!buildMode || !tocFile || !spineFile) {
    LOG_DBG("BMC", "createTocEntry called but not in build mode");
    return;
  }

  int16_t spineIndex = -1;

  if (spineHrefIndex) {
    uint64_t targetHash = fnvHash64(href);
    uint16_t targetLen = static_cast<uint16_t>(href.size());

    // Field-by-field, NOT a braced list. The braced form silently re-bound when
    // `hrefOffset` was inserted into the struct -- the length went into the
    // offset and the probe's length became 0, which reads as a hash group of
    // one and is invisible on every book that has no collision, i.e. all of
    // them but the case this lookup was hardened for.
    SpineHrefIndexEntry probe;
    probe.hrefHash = targetHash;
    probe.hrefOffset = 0;  // not part of the ordering
    probe.hrefLen = targetLen;
    probe.spineIndex = 0;  // not part of the ordering

    auto it = std::lower_bound(spineHrefIndex->begin(), spineHrefIndex->end(), probe,
                               [](const SpineHrefIndexEntry& a, const SpineHrefIndexEntry& b) {
                                 return a.hrefHash < b.hrefHash || (a.hrefHash == b.hrefHash && a.hrefLen < b.hrefLen);
                               });

    // Every candidate the filter admits, until one's stored href actually IS
    // the target. Taking the first match without reading it back is how a
    // collision opened the wrong chapter.
    for (; it != spineHrefIndex->end() && it->hrefHash == targetHash && it->hrefLen == targetLen; ++it) {
      spineFile.seek(it->hrefOffset);
      std::string candidate;
      serialization::readString(spineFile, candidate);
      if (candidate == href) {
        spineIndex = it->spineIndex;
        break;
      }
      LOG_DBG("BMC", "createTocEntry: hash collision on %s, rejected", href.c_str());
    }

    if (spineIndex == -1) {
      LOG_DBG("BMC", "createTocEntry: Could not find spine item for TOC href %s", href.c_str());
      booknotes::current().raise(booknotes::Note::TocEntriesUnresolved);
    }
  } else {
    spineFile.seek(0);
    for (int i = 0; i < spineCount; i++) {
      auto spineEntry = readSpineEntry(spineFile);
      if (spineEntry.href == href) {
        spineIndex = static_cast<int16_t>(i);
        break;
      }
    }
    if (spineIndex == -1) {
      LOG_DBG("BMC", "createTocEntry: Could not find spine item for TOC href %s", href.c_str());
      booknotes::current().raise(booknotes::Note::TocEntriesUnresolved);
    }
  }

  // Compose the title to NFC at index time so the cache stores precomposed glyphs;
  // device fonts have no combining-mark positioning, so NFD titles render broken.
  // Tools that pre-hyphenate a book (Calibre's "Insert soft hyphens") also add U+00AD to the
  // nav document's titles (upstream f7e5e655d). A title is drawn as stored, and the fonts draw U+00AD
  // as a hyphen. Removed before composing, so a base letter and its mark on either side of one still
  // combine.
  std::string storedTitle = title;
  for (size_t pos = 0; (pos = storedTitle.find("\xC2\xAD", pos)) != std::string::npos;) storedTitle.erase(pos, 2);
  storedTitle = utf8ComposeNfc(storedTitle);
  const TocEntry entry(std::move(storedTitle), href, anchor, level, spineIndex);
  if (passOut) {
    writeTocEntryTo(*passOut, entry);
  } else {
    writeTocEntry(tocFile, entry);
  }
  tocCount++;
}

/* ============= READING / LOADING FUNCTIONS ================ */

bool BookMetadataCache::load() {
  loaded = false;
  if (!Storage.openFileForRead("BMC", cachePath + bookBinFile, bookFile)) {
    return false;
  }

  const auto rejectCache = [&] {
    // Explicit close() required: member variable persists beyond function scope
    bookFile.close();
    return false;
  };
  uint8_t version = 0;
  if (!serialization::tryReadPod(bookFile, version) || version != BOOK_CACHE_VERSION) {
    LOG_DBG("BMC", "Cache version mismatch: expected %d, got %d", BOOK_CACHE_VERSION, version);
    return rejectCache();
  }

  if (!serialization::tryReadPod(bookFile, lutOffset) || !serialization::tryReadPod(bookFile, spineCount) ||
      !serialization::tryReadPod(bookFile, tocCount)) {
    return rejectCache();
  }

  // VALIDATE THE HEADER NUMBERS BEFORE ANYTHING IS SIZED FROM THEM.
  //
  // readPod returns void and these are uninitialised locals, so a short read
  // leaves them holding stack garbage; and even a clean read is a number that
  // came off the card. spineCount is uint16, so the reserve() below asked for
  // up to 262,140 contiguous bytes on a 380 KB no-PSRAM part -- and reserve
  // throws, which under -fno-exceptions is abort(). B-032's shape, and the
  // sibling loaders already guard it: CssParser::loadFromCache bounds against
  // MAX_RULES, free heap and remaining bytes, and Page::deserialize clamps the
  // identical shape deliberately.
  //
  // The LUTs are one uint32 per spine and TOC entry and sit at lutOffset, so
  // the file must be big enough to hold them. That is a real bound, not a
  // guessed cap, and it makes a corrupt header fail the cache open -- which
  // rebuilds it -- instead of aborting the device.
  {
    const size_t fileBytes = bookFile.size();
    const uint64_t lutBytes = (static_cast<uint64_t>(spineCount) + static_cast<uint64_t>(tocCount)) * sizeof(uint32_t);
    if (lutOffset > fileBytes || lutBytes > fileBytes - lutOffset) {
      LOG_ERR("BMC", "Cache header does not fit its own file (lutOffset=%u spine=%u toc=%u size=%u); rebuilding",
              static_cast<unsigned>(lutOffset), static_cast<unsigned>(spineCount), static_cast<unsigned>(tocCount),
              static_cast<unsigned>(fileBytes));
      bookFile.close();
      return false;
    }
  }

  // The five header strings end exactly where the LUTs start; anything else is a truncated or corrupt book.bin
  // (upstream 08d9d68de), and it rebuilds rather than loading shifted fields.
  if (!serialization::tryReadString(bookFile, coreMetadata.title, lutOffset) ||
      !serialization::tryReadString(bookFile, coreMetadata.author, lutOffset) ||
      !serialization::tryReadString(bookFile, coreMetadata.language, lutOffset) ||
      !serialization::tryReadString(bookFile, coreMetadata.coverItemHref, lutOffset) ||
      !serialization::tryReadString(bookFile, coreMetadata.textReferenceHref, lutOffset) ||
      bookFile.position() != lutOffset) {
    return rejectCache();
  }

  // Spine entries follow the LUTs in index order. RAM keeps only every
  // SIZE_WINDOW-th cumulative size and the book total (upstream 7365c1acd); the
  // rest stay in book.bin and are read a window at a time on demand. Each href
  // is skipped, not read into a string, and a short entry rejects the cache.
  const size_t fileSize = bookFile.size();
  const uint32_t lutSize = (static_cast<uint32_t>(spineCount) + tocCount) * sizeof(uint32_t);
  if (!bookFile.seek(lutOffset + lutSize)) return rejectCache();
  windowStarts.clear();
  bookSize = 0;
  windowFirst = -1;
  windowStarts.reserve((spineCount + SIZE_WINDOW - 1) / SIZE_WINDOW);
  for (uint16_t i = 0; i < spineCount; i++) {
    if (i % SIZE_WINDOW == 0) windowStarts.push_back(bookSize);
    uint32_t hrefLen = 0;
    int16_t tocIndex = 0;
    if (!serialization::tryReadPod(bookFile, hrefLen) || hrefLen > fileSize - bookFile.position() ||
        !bookFile.seekCur(hrefLen) || !serialization::tryReadPod(bookFile, bookSize) ||
        !serialization::tryReadPod(bookFile, tocIndex)) {
      return rejectCache();
    }
  }

  loaded = true;
  LOG_DBG("BMC", "Loaded cache data: %d spine, %d TOC entries", spineCount, tocCount);
  return true;
}

uint32_t BookMetadataCache::getCumulativeSize(const int index) const {
  if (!loaded || index < 0 || index >= spineCount) {
    return 0;
  }
  // Window edges come from RAM, so a page at a window's first item does not read the one before.
  if (index == spineCount - 1) return bookSize;
  const int first = index / SIZE_WINDOW * SIZE_WINDOW;
  if (index - first == SIZE_WINDOW - 1) return windowStarts[index / SIZE_WINDOW + 1];
  std::lock_guard<std::mutex> lock(sizeWindowLock);
  // A failed read answers the total before the window.
  if (windowFirst != first && !fillWindow(first)) return windowStarts[index / SIZE_WINDOW];
  return window[index - first];
}

bool BookMetadataCache::fillWindow(const int first) const {
  windowFirst = -1;
  // Own handle: getSpineEntry() moves bookFile's position.
  HalFile file;
  uint32_t pos = 0;
  const auto u32 = [&file](uint32_t& v) { return file.read(&v, sizeof(v)) == static_cast<int>(sizeof(v)); };
  bool ok = Storage.openFileForRead("BMC", cachePath + bookBinFile, file) &&
            file.seek(lutOffset + sizeof(uint32_t) * first) && u32(pos) && file.seek(pos);
  // Spine entry: href length, href, cumulative size, TOC index (readSpineEntryFrom).
  for (int i = 0; ok && i < SIZE_WINDOW && first + i < spineCount; i++) {
    uint32_t hrefLen = 0;
    ok = u32(hrefLen) && file.seek(file.position() + hrefLen) && u32(window[i]) &&
         file.seek(file.position() + sizeof(int16_t));
  }
  if (ok) windowFirst = first;
  return ok;
}

BookMetadataCache::SpineEntry BookMetadataCache::getSpineEntry(const int index) {
  if (!loaded) {
    LOG_ERR("BMC", "getSpineEntry called but cache not loaded");
    return {};
  }

  if (index < 0 || index >= static_cast<int>(spineCount)) {
    LOG_ERR("BMC", "getSpineEntry index %d out of range", index);
    return {};
  }

  // Seek to spine LUT item, read from LUT and get out data
  bookFile.seek(lutOffset + sizeof(uint32_t) * index);
  uint32_t spineEntryPos;
  serialization::readPod(bookFile, spineEntryPos);
  bookFile.seek(spineEntryPos);
  return readSpineEntry(bookFile);
}

BookMetadataCache::TocEntry BookMetadataCache::getTocEntry(const int index) {
  if (!loaded) {
    LOG_ERR("BMC", "getTocEntry called but cache not loaded");
    return {};
  }

  if (index < 0 || index >= static_cast<int>(tocCount)) {
    LOG_ERR("BMC", "getTocEntry index %d out of range", index);
    return {};
  }

  // Seek to TOC LUT item, read from LUT and get out data
  bookFile.seek(lutOffset + sizeof(uint32_t) * spineCount + sizeof(uint32_t) * index);
  uint32_t tocEntryPos;
  serialization::readPod(bookFile, tocEntryPos);
  bookFile.seek(tocEntryPos);
  return readTocEntry(bookFile);
}

BookMetadataCache::SpineEntry BookMetadataCache::readSpineEntry(HalFile& file) const {
  return readSpineEntryFrom(file);
}

BookMetadataCache::TocEntry BookMetadataCache::readTocEntry(HalFile& file) const { return readTocEntryFrom(file); }
