#pragma once

#include <esp_heap_caps.h>

#include <cstdint>

// Which heap the reader's background chapter build is gated on
// (EpubReaderActivity::buildTickHeapGate). Owner ruling 2026-12-04: on the
// Picco it counts on-chip (internal) RAM only, not PSRAM, so the build pauses
// when internal RAM runs low, as it does on the X4. The port of upstream
// a71161f31 read MALLOC_CAP_DEFAULT, which on the Picco
// (CONFIG_SPIRAM_USE_MALLOC) adds ~8 MB of PSRAM and so practically never
// paused there. Boards without PSRAM keep MALLOC_CAP_DEFAULT unchanged.
//
// MALLOC_CAP_8BIT with INTERNAL: the byte-addressable internal RAM a malloc or
// new can be served from (Arduino's ESP.getFreeHeap() reads INTERNAL alone).
namespace buildheapgate {

constexpr uint32_t capsFor(const bool hasPsramHeap) {
  return hasPsramHeap ? static_cast<uint32_t>(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)
                      : static_cast<uint32_t>(MALLOC_CAP_DEFAULT);
}

}  // namespace buildheapgate
