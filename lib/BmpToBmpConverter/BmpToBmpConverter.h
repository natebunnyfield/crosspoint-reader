#pragma once

class HalFile;
class Print;

// Custom sleep images scaled to the screen (upstream 60d3c8bbd, scaling half).
class BmpToBmpConverter {
 public:
  // Scales a BMP to the portrait display the way book covers are converted: crop or fit, then one Atkinson
  // pass into a 2-bit BMP. 1-bit sources stay 1-bit so B/W images keep the B/W refresh path.
  static bool bmpFileToBmpStream(HalFile& bmpFile, Print& bmpOut, bool crop);
};
