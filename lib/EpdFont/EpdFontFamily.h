#pragma once
#include <optional>

#include "EpdFont.h"

class EpdFontFamily {
 public:
  // Bitmask of text style flags carried per-word through layout and serialized in page cache.
  // Bits 0-1 select the font variant (BOLD/ITALIC); bits 2-5 are decoration/positioning overlays
  // applied at render time without changing the underlying font. getFont() ignores all bits
  // above bit 1 so decorations compose freely with bold/italic (e.g. BOLD | UNDERLINE | SUP).
  enum Style : uint8_t {
    REGULAR = 0,
    BOLD = 1,
    ITALIC = 2,
    BOLD_ITALIC = 3,
    UNDERLINE = 4,       // drawn as a line below baseline by TextBlock::render()
    STRIKETHROUGH = 8,   // drawn as a line through midline by TextBlock::render()
    SUP = 16,            // superscript: glyph scaled 50%, raised ~40% of ascender
    SUB = 32,            // subscript: glyph scaled 50%, lowered ~25% of ascender
    RUBY_CONTINUE = 64,  // Group ruby follower marker (used internally by Epub layout)
  };
  static constexpr uint8_t TEXT_DECORATION_MASK = static_cast<uint8_t>(UNDERLINE | STRIKETHROUGH);

  explicit EpdFontFamily(const EpdFont* regular, const EpdFont* bold = nullptr, const EpdFont* italic = nullptr,
                         const EpdFont* boldItalic = nullptr)
      : regular(regular), bold(bold), italic(italic), boldItalic(boldItalic) {}
  ~EpdFontFamily() = default;
  // The nominal point size of a READING face (upstream 072b6fc74): line spacing is a percentage of
  // it, in pixels at FONT_RASTER_DPI. 0 for every face that is not a reading face (UI, editor), and
  // GfxRenderer::getLineHeight(fontId, spacing) then scales the face's own advanceY as before.
  void setPointSize(const uint16_t pt) { pointSize = pt; }
  float getSizeInPixels() const { return pointSize * FONT_RASTER_DPI / 72.0f; }
  void getTextDimensions(const char* string, int* w, int* h, Style style = REGULAR) const;
  const EpdFontData* getData(Style style = REGULAR) const;
  using GlyphSource = EpdFont::GlyphSource;
  /// The glyph's metrics by value, for callers that never read its bitmap (upstream 7e1476442).
  std::optional<EpdGlyph> getGlyph(uint32_t cp, Style style = REGULAR) const;
  /// See EpdFont::getGlyph -- `source` reports whether this is the codepoint's
  /// own glyph or a substitute for one the face has no shape for; `scratch`
  /// may hold the result and `index` is what getGlyphBitmap() needs.
  const EpdGlyph* getGlyph(uint32_t cp, EpdGlyph& scratch, Style style, GlyphSource* source = nullptr,
                           uint32_t* index = nullptr) const {
    return getFont(style)->getGlyph(cp, scratch, source, index);
  }
  /// See EpdFont::getGlyphMetrics -- a missing solid block symbol comes back in `scratch` with
  /// `index` == GLYPH_INDEX_SOLID.
  const EpdGlyph* getGlyphMetrics(uint32_t cp, EpdGlyph& scratch, Style style = REGULAR, GlyphSource* source = nullptr,
                                  uint32_t* index = nullptr) const {
    return getFont(style)->getGlyphMetrics(cp, scratch, source, index);
  }
  /// Returns true if the resolved style's font can render `cp` directly
  /// (interval coverage only — see EpdFont::hasCodepoint).
  bool hasCodepoint(uint32_t cp, Style style = REGULAR) const;
  int8_t getKerning(uint32_t leftCp, uint32_t rightCp, Style style = REGULAR) const;
  uint32_t applyLigatures(uint32_t cp, const char*& text, Style style = REGULAR) const;
  static constexpr bool hasTextDecoration(const Style style) {
    return (static_cast<uint8_t>(style) & TEXT_DECORATION_MASK) != 0;
  }

 private:
  const EpdFont* regular;
  const EpdFont* bold;
  const EpdFont* italic;
  const EpdFont* boldItalic;
  uint16_t pointSize = 0;

  const EpdFont* getFont(Style style) const;
};
