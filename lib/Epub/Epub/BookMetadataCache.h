#pragma once

#include <BufferedFile.h>
#include <HalStorage.h>

#include <algorithm>
#include <deque>
#include <memory>
#include <string>
#include <vector>

class BookMetadataCache {
 public:
  struct BookMetadata {
    std::string title;
    std::string author;
    std::string language;
    std::string coverItemHref;
    std::string textReferenceHref;
  };

  struct SpineEntry {
    std::string href;
    uint32_t cumulativeSize;
    int16_t tocIndex;

    SpineEntry() : cumulativeSize(0), tocIndex(-1) {}
    SpineEntry(std::string href, const uint32_t cumulativeSize, const int16_t tocIndex)
        : href(std::move(href)), cumulativeSize(cumulativeSize), tocIndex(tocIndex) {}
  };

  struct TocEntry {
    std::string title;
    std::string href;
    std::string anchor;
    uint8_t level;
    int16_t spineIndex;

    TocEntry() : level(0), spineIndex(-1) {}
    TocEntry(std::string title, std::string href, std::string anchor, const uint8_t level, const int16_t spineIndex)
        : title(std::move(title)),
          href(std::move(href)),
          anchor(std::move(anchor)),
          level(level),
          spineIndex(spineIndex) {}
  };

 private:
  std::string cachePath;
  uint32_t lutOffset;
  uint16_t spineCount;
  uint16_t tocCount;
  bool loaded;
  bool buildMode;

  HalFile bookFile;
  // Temp file handles during build
  HalFile spineFile;
  HalFile tocFile;
  // Buffers the per-entry tmp-file writes during the OPF/TOC passes: those
  // writes interleave with zip-inflate SD reads, and unbuffered they thrash
  // SdFat's shared sector cache (one 512B transaction per 4-byte pod). One
  // wrapper serves whichever pass is active (spine, then toc).
  std::unique_ptr<serialization::BufferedFileWriter> passOut;

  // Cumulative spine sizes stay in book.bin; RAM holds every SIZE_WINDOW-th one,
  // the book total and one window of SIZE_WINDOW (upstream 7365c1acd). A book
  // with thousands of spine items used to keep 4 bytes per item resident.
  static constexpr int SIZE_WINDOW = 32;
  std::vector<uint32_t> windowStarts;  // total before item w * SIZE_WINDOW
  uint32_t bookSize = 0;
  mutable int windowFirst = -1;
  mutable uint32_t window[SIZE_WINDOW] = {};
  bool fillWindow(int first) const;  // caller holds sizeWindowLock

  // Index for fast href→spineIndex lookup (used only for large EPUBs).
  //
  // The hash is a FILTER, never the answer. A hash-plus-length match used to be
  // ACCEPTED outright, so a 64-bit collision between two same-length hrefs
  // opened the wrong chapter with nothing said (sweep item #62,
  // docs/book-notes-and-sparse-ruby-2026-08-23.md). `hrefOffset` is where the
  // matching spine entry's own href sits in the temp spine file, so the string
  // can be read back and compared before the index is trusted. It costs no RAM:
  // 8 + 4 + 2 + 2 packs into the same 16 bytes the previous three fields did
  // once padding is counted, and the verifying read is one seek per TOC entry
  // against the linear scan of up to `spineCount` entries this index replaced.
  struct SpineHrefIndexEntry {
    uint64_t hrefHash;    // FNV-1a 64-bit hash
    uint32_t hrefOffset;  // byte offset of this entry in the temp spine file
    uint16_t hrefLen;     // length for collision reduction
    int16_t spineIndex;
  };
  // Exists only during a large EPUB's TOC pass (upstream ddadc36f0): a bare
  // deque member holds its first node (~512 B) for every open book, and
  // clear() keeps it. Null means createTocEntry scans the spine file.
  std::unique_ptr<std::deque<SpineHrefIndexEntry>> spineHrefIndex;

  static constexpr uint16_t LARGE_SPINE_THRESHOLD = 400;
  // Spine items whose zip sizes are looked up per central-directory scan.
  static constexpr size_t SIZE_LOOKUP_CHUNK = 2048;

  // FNV-1a 64-bit hash function
  static uint64_t fnvHash64(const std::string& s) {
    uint64_t hash = 14695981039346656037ull;
    for (char c : s) {
      hash ^= static_cast<uint8_t>(c);
      hash *= 1099511628211ull;
    }
    return hash;
  }

  uint32_t writeSpineEntry(HalFile& file, const SpineEntry& entry) const;
  uint32_t writeTocEntry(HalFile& file, const TocEntry& entry) const;
  SpineEntry readSpineEntry(HalFile& file) const;
  TocEntry readTocEntry(HalFile& file) const;

 public:
  BookMetadata coreMetadata;

  explicit BookMetadataCache(std::string cachePath)
      : cachePath(std::move(cachePath)), lutOffset(0), spineCount(0), tocCount(0), loaded(false), buildMode(false) {}
  ~BookMetadataCache() = default;

  // Building phase (stream to disk immediately)
  bool beginWrite();
  bool beginContentOpfPass();
  void createSpineEntry(const std::string& href);
  bool endContentOpfPass();
  bool beginTocPass();
  void createTocEntry(const std::string& title, const std::string& href, const std::string& anchor, uint8_t level);
  bool endTocPass();
  bool endWrite();
  bool cleanupTmpFiles() const;

  // Post-processing to update mappings and sizes
  bool buildBookBin(const std::string& epubPath, const BookMetadata& metadata);

  // Reading phase (read mode)
  bool load();
  SpineEntry getSpineEntry(int index);
  TocEntry getTocEntry(int index);
  // Cumulative byte size up to and including the given spine item (0 if out of range
  // or not loaded). Reads at most one window of book.bin.
  uint32_t getCumulativeSize(int index) const;
  int getSpineCount() const { return spineCount; }
  int getTocCount() const { return tocCount; }
  bool isLoaded() const { return loaded; }
};
