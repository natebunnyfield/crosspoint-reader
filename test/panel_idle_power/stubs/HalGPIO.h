#pragma once
#include <cstdint>

#define EPD_SCLK 0
#define EPD_MOSI 0
#define EPD_CS 0
#define EPD_DC 0
#define EPD_RST 0
#define EPD_BUSY 0

class HalGPIO {
 public:
  enum class WakeupReason { PowerButton, AfterFlash, AfterUSBPower, Other };
  bool deviceIsX3() const { return false; }
  WakeupReason getWakeupReason() const { return WakeupReason::Other; }
};
inline HalGPIO gpio;

namespace BoardConfig {
struct Display {
  int8_t busy;
};
struct Board {
  Display display;
};
inline constexpr Board ACTIVE{{4}};
}  // namespace BoardConfig
