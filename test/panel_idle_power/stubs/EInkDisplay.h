#pragma once
#include <cstdint>

class EInkDisplay {
 public:
  enum RefreshMode { FULL_REFRESH, HALF_REFRESH, FAST_REFRESH };
  enum GrayPlane { GRAY_PLANE_LSB, GRAY_PLANE_MSB };
  static constexpr uint16_t DISPLAY_WIDTH = 8;
  static constexpr uint16_t DISPLAY_HEIGHT = 1;

  EInkDisplay(int, int, int, int, int, int) {}
  void begin() {}
  void setDisplayX3() {}
  void skipInitialResync() {}
  void requestResync(int = 0) {}
  void clearScreen(uint8_t) const {}
  void drawImage(const uint8_t*, uint16_t, uint16_t, uint16_t, uint16_t, bool) const {}
  void drawImageTransparent(const uint8_t*, uint16_t, uint16_t, uint16_t, uint16_t, bool) const {}
  void displayBuffer(RefreshMode, bool) {}
  void displayBufferAsyncNoShadow(RefreshMode) {}
  void waitRefreshComplete() {}
  bool supportsAsyncRefresh() const { return false; }
  void refreshDisplay(RefreshMode, bool) {}
  void setBackgroundHint(bool) {}
  void deepSleep() {}
  void setBusyWaitSliceHook(bool (*)(int8_t, uint8_t)) {}
  uint8_t* getFrameBuffer() const { return frame; }
  uint8_t* lendBuildStorage(uint32_t*) { return nullptr; }
  void returnBuildStorage() {}
  void copyGrayscaleBuffers(const uint8_t*, const uint8_t*) {}
  void displayGrayscaleBase(RefreshMode, bool) {}
  void preconditionGrayscale() {}
  void preconditionGrayscale(uint16_t, uint16_t, uint16_t, uint16_t) {}
  void copyGrayscaleLsbBuffers(const uint8_t*) {}
  void copyGrayscaleMsbBuffers(const uint8_t*) {}
  void cleanupGrayscaleBuffers(const uint8_t*) {}
  void displayWindow(uint16_t, uint16_t, uint16_t, uint16_t, bool) {}
  void displayGrayBuffer(bool, const unsigned char*, bool) {}
  bool isX3Mode() const { return false; }
  void writeGrayscalePlaneStrip(GrayPlane, const uint8_t*, uint16_t, uint16_t) {}
  bool supportsStripGrayscale() const { return false; }
  void powerOffBetweenFrames() { powerOffs++; }
  uint16_t getDisplayWidth() const { return DISPLAY_WIDTH; }
  uint16_t getDisplayHeight() const { return DISPLAY_HEIGHT; }
  uint16_t getDisplayWidthBytes() const { return 1; }
  uint32_t getBufferSize() const { return 1; }

  static inline int powerOffs = 0;

 private:
  mutable uint8_t frame[1] = {0xFF};
};
