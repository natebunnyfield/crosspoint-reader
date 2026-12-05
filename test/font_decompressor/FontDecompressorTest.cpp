// Ported from upstream 7e1476442 (test/font_decompressor). The fork's families
// have no cross-face glyph fallback, so the case is the face's own lookup.
#include <EpdFont.h>
#include <EpdFontFamily.h>
#include <FontDecompressor.h>
#include <gtest/gtest.h>
#include <zlib.h>

#include <vector>

namespace {

// Byte-aligned 2-bit rows, as fontconvert stores them before DEFLATE. Each glyph
// is 5x1, so a row spans two bytes and getBitmap must repack it.
constexpr uint8_t kAligned[] = {0x11, 0x40, 0x22, 0x80, 0x33, 0xC0};

std::vector<uint8_t> rawDeflate(const uint8_t* data, size_t size) {
  z_stream zs{};
  EXPECT_EQ(deflateInit2(&zs, 9, Z_DEFLATED, -15, 9, Z_DEFAULT_STRATEGY), Z_OK);
  std::vector<uint8_t> out(deflateBound(&zs, size));
  zs.next_in = const_cast<uint8_t*>(data);
  zs.avail_in = size;
  zs.next_out = out.data();
  zs.avail_out = out.size();
  EXPECT_EQ(deflate(&zs, Z_FINISH), Z_STREAM_END);
  out.resize(zs.total_out);
  deflateEnd(&zs);
  return out;
}

}  // namespace

// Compact records decode into caller scratch, so getBitmap cannot recover the
// glyph index from the pointer. The index must come from the lookup.
TEST(FontDecompressor, CompactCompressedGlyphsUseTheLookupIndex) {
  const auto compressed = rawDeflate(kAligned, sizeof(kAligned));
  const EpdBuiltinGlyph glyphs[] = {{5, 1, 80, 0, 1, 0}, {5, 1, 80, 0, 1, 2}, {5, 1, 80, 0, 1, 4}};
  const EpdUnicodeInterval intervals[] = {{'A', 'C', 0}};
  const EpdFontGroup groups[] = {{0, static_cast<uint32_t>(compressed.size()), sizeof(kAligned), 3, 0}};
  EpdFontData data{};
  data.bitmap = compressed.data();
  data.builtinGlyphs = glyphs;
  data.intervals = intervals;
  data.intervalCount = 1;
  data.is2Bit = true;
  data.groups = groups;
  data.groupCount = 1;
  const EpdFont font(&data);
  const EpdFontFamily family(&font);

  FontDecompressor fd;
  ASSERT_TRUE(fd.init());
  const uint8_t expected[][2] = {{0x22, 0x80}, {0x33, 0xC0}};
  for (int pass = 0; pass < 2; pass++) {
    // Pass 0 decompresses through the hot group; pass 1 reads the page buffer.
    if (pass == 1) ASSERT_EQ(fd.prewarmCache(&data, "BC"), 0);
    for (uint32_t i = 0; i < 2; i++) {
      EpdGlyph scratch;
      uint32_t index = 99;
      const EpdGlyph* glyph = family.getGlyph('B' + i, scratch, EpdFontFamily::REGULAR, nullptr, &index);
      ASSERT_EQ(glyph, &scratch);
      EXPECT_EQ(index, i + 1);
      EXPECT_EQ(glyph->dataLength, 2);
      const uint8_t* bitmap = fd.getBitmap(&data, glyph, index);
      ASSERT_NE(bitmap, nullptr);
      EXPECT_EQ(bitmap[0], expected[i][0]) << "pass " << pass << " glyph " << i;
      EXPECT_EQ(bitmap[1], expected[i][1]) << "pass " << pass << " glyph " << i;
    }
  }
}

// The decoded record is the full record: dataLength is the packed size for the
// face's bit depth, every other field is copied.
TEST(FontDecompressor, CompactRecordDecodesEveryField) {
  const EpdBuiltinGlyph glyphs[] = {{7, 3, 1234, -5, 9, 4321}};
  EpdFontData data{};
  data.builtinGlyphs = glyphs;
  EpdGlyph decoded;
  data.is2Bit = false;
  const EpdGlyph& one = data.glyphAt(0, decoded);
  EXPECT_EQ(&one, &decoded);
  EXPECT_EQ(one.width, 7);
  EXPECT_EQ(one.height, 3);
  EXPECT_EQ(one.advanceX, 1234);
  EXPECT_EQ(one.left, -5);
  EXPECT_EQ(one.top, 9);
  EXPECT_EQ(one.dataLength, 3);  // 21 px at 8 per byte
  EXPECT_EQ(one.dataOffset, 4321U);
  data.is2Bit = true;
  EXPECT_EQ(data.glyphAt(0, decoded).dataLength, 6);  // 21 px at 4 per byte
}

// A missing solid block comes back as metrics in scratch, flagged by the index
// sentinel, even when the face's glyphs are themselves decoded into scratch.
TEST(FontDecompressor, SolidBlockIsFlaggedByIndexNotPointer) {
  const EpdBuiltinGlyph glyphs[] = {{5, 7, 160, 0, 7, 0}};
  const EpdUnicodeInterval intervals[] = {{'M', 'M', 0}};
  EpdFontData data{};
  data.builtinGlyphs = glyphs;
  data.intervals = intervals;
  data.intervalCount = 1;
  data.ascender = 8;
  const EpdFont font(&data);
  EpdGlyph scratch;
  uint32_t index = 0;
  const EpdGlyph* m = font.getGlyphMetrics('M', scratch, nullptr, &index);
  ASSERT_EQ(m, &scratch);
  EXPECT_EQ(index, 0U);
  const EpdGlyph* block = font.getGlyphMetrics(0x2588, scratch, nullptr, &index);
  ASSERT_EQ(block, &scratch);
  EXPECT_EQ(index, GLYPH_INDEX_SOLID);
  EXPECT_EQ(block->advanceX, 160);  // the em ('M') advance, read before scratch was reused
}
