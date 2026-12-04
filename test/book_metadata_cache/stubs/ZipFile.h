#pragma once

// ZipFile stub for test/book_metadata_cache (from upstream 7365c1acd): the
// inflated size of each archive entry, by path. The batch lookup matches
// nothing, so buildBookBin falls back to one getInflatedFileSize per spine item.
#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <string>

inline std::map<std::string, uint32_t> zipEntrySizes;

class ZipFile {
 public:
  struct SizeTarget {
    uint64_t hash;
    uint16_t len;
    uint16_t index;
  };

  static uint64_t fnvHash64(const char*, size_t) { return 0; }
  explicit ZipFile(const std::string&) {}
  bool open() { return true; }
  bool close() { return true; }
  int fillUncompressedSizes(std::deque<SizeTarget>&, std::deque<uint32_t>&) { return 0; }

  bool getInflatedFileSize(const char* path, size_t* size) const {
    const auto it = zipEntrySizes.find(path);
    if (it == zipEntrySizes.end()) return false;
    *size = it->second;
    return true;
  }
};
