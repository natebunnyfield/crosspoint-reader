// Custom sleep images scaled to the screen (upstream 60d3c8bbd, ported with
// the scaling half). The host display is the X3 panel, so the portrait output
// is W x H = 528 x 792 (times the render scale).
#include <Bitmap.h>
#include <BmpToBmpConverter.h>
#include <HalDisplay.h>
#include <HalStorage.h>
#include <Print.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <string>
#include <tuple>
#include <vector>

HalDisplay display;

#include "test/ScopedTempDir.h"

namespace {

const int W = display.getDisplayHeight();
const int H = display.getDisplayWidth();

class Output final : public Print {
 public:
  std::vector<uint8_t> bytes;
  size_t write(uint8_t value) override { return write(&value, 1); }
  size_t write(const uint8_t* data, size_t count) override {
    bytes.insert(bytes.end(), data, data + count);
    return count;
  }
};

uint32_t le32(const std::vector<uint8_t>& b, size_t at) {
  return uint32_t{b[at]} | uint32_t{b[at + 1]} << 8 | uint32_t{b[at + 2]} << 16 | uint32_t{b[at + 3]} << 24;
}

void put32(std::vector<uint8_t>& b, uint32_t v) {
  for (int i = 0; i < 4; ++i) b.push_back(static_cast<uint8_t>(v >> (8 * i)));
}

// 24bpp or 1bpp BMP whose top (or left) half is black and the other half white.
std::vector<uint8_t> splitBmp(int width, int height, bool topDown, bool oneBit, bool leftRight = false) {
  const int bits = oneBit ? 1 : 24;
  const int rowBytes = (width * bits + 31) / 32 * 4;
  const uint32_t offset = 54 + (oneBit ? 8 : 0);
  std::vector<uint8_t> b = {'B', 'M'};
  put32(b, offset + rowBytes * height);
  put32(b, 0);
  put32(b, offset);
  put32(b, 40);
  put32(b, width);
  put32(b, topDown ? static_cast<uint32_t>(-height) : height);
  b.insert(b.end(), {1, 0, static_cast<uint8_t>(bits), 0});
  for (int i = 0; i < 6; ++i) put32(b, i == 4 && oneBit ? 2 : 0);
  if (oneBit) {
    put32(b, 0);
    put32(b, 0xFFFFFF);
  }
  for (int i = 0; i < height; ++i) {
    const int y = topDown ? i : height - 1 - i;
    if (!leftRight) {
      b.insert(b.end(), rowBytes, y < height / 2 ? 0 : 0xFF);
      continue;
    }
    for (int x = 0; x < rowBytes; ++x) b.push_back(x < rowBytes / 2 ? 0 : 0xFF);
  }
  return b;
}

// 4bpp BMP with the given grayscale palette and 4 vertical bands (indices 0..3 across width). Upstream cf27f9e3c.
std::vector<uint8_t> fourBitBandedBmp(int width, int height, const std::vector<uint8_t>& paletteGray,
                                      uint32_t clrUsed) {
  const int rowBytes = (width * 4 + 31) / 32 * 4;
  const uint32_t offset = 54 + static_cast<uint32_t>(paletteGray.size()) * 4;
  std::vector<uint8_t> b = {'B', 'M'};
  put32(b, offset + rowBytes * height);
  put32(b, 0);
  put32(b, offset);
  put32(b, 40);
  put32(b, width);
  put32(b, height);
  b.insert(b.end(), {1, 0, 4, 0});
  for (int i = 0; i < 6; ++i) put32(b, i == 4 ? clrUsed : 0);
  for (uint8_t g : paletteGray) put32(b, uint32_t{g} | uint32_t{g} << 8 | uint32_t{g} << 16);
  for (int y = 0; y < height; ++y) {
    std::vector<uint8_t> row(rowBytes, 0);
    for (int x = 0; x < width; ++x) {
      const uint8_t idx = static_cast<uint8_t>(std::min(3, x * 4 / width));
      if (x & 1)
        row[x >> 1] |= idx;
      else
        row[x >> 1] |= static_cast<uint8_t>(idx << 4);
    }
    b.insert(b.end(), row.begin(), row.end());
  }
  return b;
}

class BmpToBmpTest : public ::testing::Test {
 protected:
  ScopedTempDir tempDir;
  const std::filesystem::path path = tempDir.path() / "input.bmp";
  HalFile file;
  Output convert(const std::vector<uint8_t>& bmp, bool crop) {
    {
      std::ofstream out(path, std::ios::binary);
      out.write(reinterpret_cast<const char*>(bmp.data()), bmp.size());
    }
    file = HalFile(std::fopen(path.c_str(), "rb"));
    EXPECT_TRUE(static_cast<bool>(file));
    Output out;
    EXPECT_TRUE(BmpToBmpConverter::bmpFileToBmpStream(file, out, crop));
    file.close();
    return out;
  }
  // Returns the level of output pixel (x, y), y counted from the top.
  static int level(const Output& out, int x, int y) {
    const unsigned bits = out.bytes[28];
    const uint32_t width = le32(out.bytes, 18);
    const auto rawHeight = static_cast<int32_t>(le32(out.bytes, 22));
    if (rawHeight > 0) y = rawHeight - 1 - y;
    const size_t row = le32(out.bytes, 10) + y * ((width * bits + 31) / 32 * 4);
    const uint8_t byte = out.bytes[row + x * bits / 8];
    return bits == 1 ? (byte >> (7 - x % 8)) & 1 : (byte >> (6 - (x % 4) * 2)) & 3;
  }
};

TEST_F(BmpToBmpTest, UpscalesSmallImageToFillScreen) {
  for (const bool topDown : {false, true}) {
    const Output out = convert(splitBmp(10, 16, topDown, false), true);
    EXPECT_EQ(le32(out.bytes, 18), static_cast<uint32_t>(W));
    EXPECT_EQ(le32(out.bytes, 22), topDown ? static_cast<uint32_t>(-H) : static_cast<uint32_t>(H));
    EXPECT_EQ(out.bytes[28], 2);
    EXPECT_EQ(out.bytes.size(), le32(out.bytes, 2));
    EXPECT_EQ(level(out, W / 2, 2), 0);
    EXPECT_EQ(level(out, W / 2, H - 3), 3);
  }
}

TEST_F(BmpToBmpTest, DownscalesAndFits) {
  const Output out = convert(splitBmp(160, 128, false, false), false);
  // 160x128 fit into W x H: full width, 128 * W / 160 rows.
  const int fitH = 128 * W / 160;
  EXPECT_EQ(le32(out.bytes, 18), static_cast<uint32_t>(W));
  EXPECT_EQ(le32(out.bytes, 22), static_cast<uint32_t>(fitH));
  EXPECT_EQ(level(out, 5, 1), 0);
  EXPECT_EQ(level(out, 5, fitH - 2), 3);
}

TEST_F(BmpToBmpTest, CropsCenterWhileDownscaling) {
  for (const bool topDown : {false, true}) {
    const Output out = convert(splitBmp(320, 128, topDown, false, true), true);
    EXPECT_EQ(le32(out.bytes, 18), static_cast<uint32_t>(W));
    EXPECT_EQ(le32(out.bytes, 22), topDown ? static_cast<uint32_t>(-H) : static_cast<uint32_t>(H));
    EXPECT_EQ(level(out, 2, H / 2), 0);
    EXPECT_EQ(level(out, W - 3, H / 2), 3);
  }
}

TEST_F(BmpToBmpTest, OneBitSourceStaysOneBit) {
  const Output out = convert(splitBmp(20, 32, false, true), true);
  EXPECT_EQ(out.bytes[28], 1);
  EXPECT_EQ(le32(out.bytes, 18), static_cast<uint32_t>(W));
  EXPECT_EQ(level(out, 3, 2), 0);
  EXPECT_EQ(level(out, 3, H - 3), 1);
}

// Upstream 3c42dfdef: the palette follows the DIB header, which is 108 or 124
// bytes for V4/V5 files, not 40. Read from byte 54, a V5 file took its palette
// from its own color masks.
TEST_F(BmpToBmpTest, AV5HeaderedPaletteIsReadAfterTheHeader) {
  constexpr uint32_t dib = 124;
  constexpr uint32_t offset = 14 + dib + 2 * 4;
  std::vector<uint8_t> b = {'B', 'M'};
  put32(b, offset + 4);
  put32(b, 0);
  put32(b, offset);
  put32(b, dib);
  put32(b, 4);  // width
  put32(b, 1);  // height
  b.insert(b.end(), {1, 0, 8, 0});
  for (int i = 0; i < 6; ++i) put32(b, i == 4 ? 2 : 0);  // compression .. biClrImportant; 2 colors
  b.insert(b.end(), dib - 40, 0);                         // V5 masks, color space, intent
  put32(b, 0xFFFFFF);                                     // palette 0: white
  put32(b, 0);                                            // palette 1: black
  b.insert(b.end(), {0, 0, 1, 1});
  {
    std::ofstream out(path, std::ios::binary);
    out.write(reinterpret_cast<const char*>(b.data()), b.size());
  }
  file = HalFile(std::fopen(path.c_str(), "rb"));
  ASSERT_TRUE(static_cast<bool>(file));
  Bitmap bitmap(file);
  ASSERT_EQ(bitmap.parseHeaders(), BmpReaderError::Ok);
  uint8_t gray[4] = {};
  uint8_t row[4] = {};
  ASSERT_EQ(bitmap.readRowGray(0, gray, row), BmpReaderError::Ok);
  EXPECT_EQ(gray[0], 255);
  EXPECT_EQ(gray[3], 0);
}

TEST_F(BmpToBmpTest, UnscaledNativeFourBitPreservesAllFourGrayLevels) {
  const std::vector<uint8_t> native4 = {0, 85, 170, 255};
  for (const auto& [width, height, crop] :
       std::vector<std::tuple<int, int, bool>>{{W, H, false}, {W, H * 3 / 4, false}, {W * 3 / 2, H, true}}) {
    const Output out = convert(fourBitBandedBmp(width, height, native4, 4), crop);
    EXPECT_EQ(out.bytes[28], 2);
    const int outW = static_cast<int>(le32(out.bytes, 18));
    const int outH = static_cast<int>(le32(out.bytes, 22));
    const int sourceX = (width - outW) / 2;
    for (int x = 0; x < outW; ++x) {
      const int expected = std::min(3, (sourceX + x) * 4 / width);
      EXPECT_EQ(level(out, x, outH / 2), expected) << "width=" << width << " x=" << x;
    }
  }
}

TEST_F(BmpToBmpTest, BitmapDetectsNativeAndNonNativePalettes) {
  auto parse = [&](const std::vector<uint8_t>& bmp) {
    {
      std::ofstream out(path, std::ios::binary);
      out.write(reinterpret_cast<const char*>(bmp.data()), bmp.size());
    }
    file = HalFile(std::fopen(path.c_str(), "rb"));
    EXPECT_TRUE(static_cast<bool>(file));
    Bitmap bitmap(file);
    EXPECT_EQ(bitmap.parseHeaders(), BmpReaderError::Ok);
    const bool native = bitmap.hasNativePalette();
    file.close();
    return native;
  };
  EXPECT_TRUE(parse(fourBitBandedBmp(W, H, {0, 85, 170, 255}, 4)));
  EXPECT_TRUE(parse(fourBitBandedBmp(W, H, {0, 85, 170, 255, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}, 0)));
  std::vector<uint8_t> shades16(16);
  for (int i = 0; i < 16; ++i) shades16[i] = static_cast<uint8_t>(i * 17);
  EXPECT_FALSE(parse(fourBitBandedBmp(W, H, shades16, 16)));
  // A 24-bit BMP is not native even when biClrUsed is non-zero.
  std::vector<uint8_t> bmp24 = splitBmp(W, H, false, false);
  bmp24[46] = 2;
  bmp24.insert(bmp24.begin() + 54, 8, 0);
  const uint32_t newOff = le32(bmp24, 10) + 8;
  const uint32_t newSize = le32(bmp24, 2) + 8;
  for (int i = 0; i < 4; ++i) {
    bmp24[10 + i] = static_cast<uint8_t>(newOff >> (8 * i));
    bmp24[2 + i] = static_cast<uint8_t>(newSize >> (8 * i));
  }
  EXPECT_FALSE(parse(bmp24));
}

TEST_F(BmpToBmpTest, ScaledNativeFourBitStillScalesToTargetSize) {
  const Output out = convert(fourBitBandedBmp(W / 2, H / 2, {0, 85, 170, 255}, 4), true);
  EXPECT_EQ(out.bytes[28], 2);
  EXPECT_EQ(le32(out.bytes, 18), static_cast<uint32_t>(W));
  EXPECT_EQ(le32(out.bytes, 22), static_cast<uint32_t>(H));
  EXPECT_EQ(level(out, 2, H / 2), 0);
  EXPECT_EQ(level(out, W - 3, H / 2), 3);
}

}  // namespace
