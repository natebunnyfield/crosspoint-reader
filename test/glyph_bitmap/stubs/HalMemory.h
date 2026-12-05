#pragma once
// Host stand-in for lib/hal/HalMemory.h's PSRAM allocator, for GlyphGrayPairTest
// (CROSSPOINT_FORCE_PSRAM_RENDER also compiles SdCardFont's PSRAM staging).
#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
class HalMemory {
 public:
  using PsramBuffer = std::unique_ptr<uint8_t[]>;
  static PsramBuffer allocatePsram(size_t bytes) { return PsramBuffer(new (std::nothrow) uint8_t[bytes]); }
};
