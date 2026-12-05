#pragma once
// Host stand-in for lib/hal/HalMemory.h's PSRAM allocator (upstream d22703897's
// stub). sdFontFailPsram makes every allocation fail, to drive the fallback.
#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
inline bool sdFontFailPsram = false;
class HalMemory {
 public:
  using PsramBuffer = std::unique_ptr<uint8_t[]>;
  static PsramBuffer allocatePsram(size_t bytes) {
    return sdFontFailPsram ? nullptr : PsramBuffer(new (std::nothrow) uint8_t[bytes]);
  }
};
