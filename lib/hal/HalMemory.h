#pragma once

#include <esp_heap_caps.h>

#include <cstddef>
#include <cstdint>
#include <memory>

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

  // PSRAM-only allocation (upstream d22703897's allocatePsram). Never falls back
  // to internal RAM: null when the allocation fails or the board has no PSRAM,
  // and every caller keeps its internal-RAM path for that case. Inline and
  // header-only, so a board that never calls it (the C3) carries no code for it.
  struct PsramDeleter {
    void operator()(uint8_t* buffer) const { heap_caps_free(buffer); }
  };
  using PsramBuffer = std::unique_ptr<uint8_t[], PsramDeleter>;
  static PsramBuffer allocatePsram(const size_t bytes) {
    return PsramBuffer(static_cast<uint8_t*>(heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)));
  }

 private:
  static HeapStats readHeapStats(uint32_t capabilities) {
    return {heap_caps_get_free_size(capabilities), heap_caps_get_total_size(capabilities),
            heap_caps_get_minimum_free_size(capabilities), heap_caps_get_largest_free_block(capabilities)};
  }
};
