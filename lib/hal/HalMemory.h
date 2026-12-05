#pragma once

#include <esp_heap_caps.h>

#include <cstddef>

// Heap figures by allocator capability (upstream a71161f31's HalMemory, the
// part the fork uses). Header-only, so it adds no translation unit; the
// simulator ships its own HalMemory.h over its modelled heap.
class HalMemory {
 public:
  struct HeapStats {
    size_t freeBytes;
    size_t totalBytes;
    size_t minFreeBytes;
    size_t largestBlockBytes;
  };

  // The heap plain malloc/new draw from. On the Picco (CONFIG_SPIRAM_USE_MALLOC)
  // that includes PSRAM, which ESP.getFreeHeap()/getMaxAllocHeap() leave out;
  // on boards without PSRAM it is the internal heap, the same figures.
  static HeapStats getDefaultHeap() { return readHeapStats(MALLOC_CAP_DEFAULT); }

 private:
  static HeapStats readHeapStats(uint32_t capabilities) {
    return {heap_caps_get_free_size(capabilities), heap_caps_get_total_size(capabilities),
            heap_caps_get_minimum_free_size(capabilities), heap_caps_get_largest_free_block(capabilities)};
  }
};
