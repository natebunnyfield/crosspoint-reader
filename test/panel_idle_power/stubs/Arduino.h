// Host stand-in: only what lib/hal/HalDisplay.cpp reaches, on a clock and a
// BUSY line the test drives.
#pragma once
#include <cstddef>
#include <cstdint>

#define LOW 0
#define HIGH 1

namespace hosthw {
inline uint32_t nowMs = 0;
inline int busyLevel = HIGH;
}  // namespace hosthw

inline uint32_t millis() { return hosthw::nowMs; }
inline int digitalRead(int) { return hosthw::busyLevel; }
