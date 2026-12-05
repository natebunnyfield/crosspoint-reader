#include "GfxRenderer.h"

#include <BidiUtils.h>
#include <BuildScratch.h>
#include <FontDecompressor.h>
#include <HalGPIO.h>
#include <Logging.h>
#include <SdCardFont.h>
#include <SpacedSignWhite.h>
#include <Utf8.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>

#include "../Memory/Memory.h"
#include "FontCacheManager.h"
#include "GlyphBitmap.h"

#ifdef GFX_BOUNDS_COUNTER
GfxRenderer::OutOfRange GfxRenderer::outOfRange{};
#endif
#ifdef GFX_GLYPH_FASTPATH_TOGGLE
bool GfxRenderer::glyphFastPathEnabled = true;
uint32_t GfxRenderer::glyphFastPathGlyphs = 0;
#endif

namespace {

/**
 * Resolves the requested style to the best available style in the given SD card font.
 * Falls back gracefully when the font lacks the requested variant.
 */
uint8_t resolveSdCardStyle(const SdCardFont& font, const EpdFontFamily::Style style) {
  return font.resolveStyle(static_cast<uint8_t>(style));
}

// The space's advance from the style's table, or from its glyph when the table
// answers 0. Zero means uncached (a full table whose style was not prewarmed,
// or a failed preparation), and a space measured as 0 px collapses every gap
// on the line (upstream f4b4ff06c). Same fallback as the per-codepoint path.
uint16_t getSdCardSpaceAdvance(SdCardFont& font, const uint8_t resolvedStyle) {
  const uint16_t advance = font.getAdvance(' ', resolvedStyle);
  if (advance != 0) return advance;
  const EpdFont* epdFont = font.getEpdFont(resolvedStyle);
  EpdGlyph scratch;
  const EpdGlyph* glyph = epdFont ? epdFont->getGlyph(' ', scratch) : nullptr;
  return glyph ? glyph->advanceX : 0;
}
}  // namespace

namespace {
const char* resolveVisualText(const char* text, std::string& visualBuffer, BidiUtils::BidiBaseDir baseDir);

// Appends the shaped visual form of every RTL token in `text` to `shapedOut`.
// getTextAdvanceX() measures the bidi-reordered, Arabic-shaped codepoint stream,
// so the SD advance table must be warmed with the presentation forms as well as
// the logical codepoints — otherwise every RTL word measurement misses the fast
// path and falls through to onGlyphMiss(), which opens the .cpfont and reads
// glyph metadata + bitmap into the 8-slot overflow ring, once per glyph.
// Tokens without RTL lead bytes (0xD6-0xDB) are skipped with a byte scan, so
// pure-LTR text pays almost nothing.
void appendShapedRtlTokens(const char* text, std::string& shapedOut) {
  const auto isBreak = [](const char c) { return c == ' ' || c == '\n' || c == '\r' || c == '\t'; };
  std::string token;
  std::string visual;
  const char* p = text;
  while (*p) {
    while (*p && isBreak(*p)) ++p;
    const char* start = p;
    bool hasRtlBytes = false;
    while (*p && !isBreak(*p)) {
      const auto b = static_cast<unsigned char>(*p);
      hasRtlBytes = hasRtlBytes || (b >= 0xD6 && b <= 0xDB);
      ++p;
    }
    if (!hasRtlBytes) continue;
    token.assign(start, p - start);
    if (BidiUtils::applyBidiVisual(token.c_str(), visual, static_cast<int>(BidiUtils::BidiBaseDir::AUTO))) {
      shapedOut += visual;
    }
  }
}
}  // namespace

const uint8_t* GfxRenderer::getGlyphBitmap(const EpdFontData* fontData, const EpdGlyph* glyph,
                                           const uint32_t glyphIndex) const {
  if (fontData->groups != nullptr) {
    auto* fd = fontCacheManager_ ? fontCacheManager_->getDecompressor() : nullptr;
    if (!fd) {
      LOG_ERR("GFX", "Compressed font but no FontDecompressor set");
      return nullptr;
    }
    // For page-buffer hits the pointer is stable for the page lifetime.
    // For hot-group hits it is valid only until the next getBitmap() call — callers
    // must consume it (draw the glyph) before requesting another bitmap.
    return fd->getBitmap(fontData, glyph, glyphIndex);
  }
  // For SD card fonts, check if the glyph was loaded on demand into the overflow
  // buffer.  getOverflowBitmap() returns:
  //   - bitmap pointer for overflow glyphs with bitmap data
  //   - nullptr for overflow glyphs without bitmap data (e.g. space: width=0, height=0)
  //   - nullptr for non-overflow glyphs (normal prewarmed path)
  // We distinguish overflow-with-no-bitmap from non-overflow by checking isOverflowGlyph().
  if (fontData->glyphMissCtx) {
    auto* sdFont = SdCardFont::fromMissCtx(fontData->glyphMissCtx);
    if (sdFont->isOverflowGlyph(glyph)) {
      return sdFont->getOverflowBitmap(glyph);  // may be nullptr for zero-width glyphs
    }
  }
  // A metadata-only SD prewarm publishes no bitmap base, because its
  // dataOffsets are still raw FILE offsets rather than arena offsets. Doing
  // pointer arithmetic on null here would be a wild address, not a crash.
  if (!fontData->bitmap) return nullptr;
  return &fontData->bitmap[glyph->dataOffset];
}

void GfxRenderer::ensureSdCardFontReady(int fontId, const char* utf8Text, uint8_t styleMask) const {
  auto it = sdCardFonts_.find(fontId);
  if (it != sdCardFonts_.end()) {
    std::string shaped;
    appendShapedRtlTokens(utf8Text, shaped);
    int missed = it->second->buildAdvanceTable(utf8Text, styleMask, shaped.empty() ? nullptr : shaped.c_str());
    if (missed > 0) {
      LOG_DBG("GFX", "ensureSdCardFontReady: %d glyph(s) not found", missed);
    }
  }
}

void GfxRenderer::ensureSdCardFontReady(int fontId, const std::deque<std::string>& words, bool includeHyphen,
                                        uint8_t styleMask) const {
  auto it = sdCardFonts_.find(fontId);
  if (it != sdCardFonts_.end()) {
    // Augment the persistent advance-only table for layout measurement.
    // The table survives across paragraphs/sections (capped per font), so
    // repeated indexing of the same SD font amortizes glyph-metric SD reads.
    std::string shaped;
    for (const auto& w : words) {
      appendShapedRtlTokens(w.c_str(), shaped);
    }
    int missed =
        it->second->buildAdvanceTable(words, includeHyphen, styleMask, shaped.empty() ? nullptr : shaped.c_str());
    if (missed > 0) {
      LOG_DBG("GFX", "ensureSdCardFontReady: %d glyph(s) not found", missed);
    }
  }
}

void GfxRenderer::begin() {
  frameBuffer = display.getFrameBuffer();
  if (!frameBuffer) {
    LOG_ERR("GFX", "!! No framebuffer");
    assert(false);
  }
  panelWidth = display.getDisplayWidth();
  panelHeight = display.getDisplayHeight();
  panelWidthBytes = display.getDisplayWidthBytes();
  frameBufferSize = display.getBufferSize();
  bwBufferChunks.assign((frameBufferSize + BW_BUFFER_CHUNK_SIZE - 1) / BW_BUFFER_CHUNK_SIZE, nullptr);
}

void GfxRenderer::releaseFrameBufferForBuild() {
  // Lend the framebuffer's bytes IN PLACE: the allocation is never freed, so
  // it cannot move and repeated loans cannot fragment the heap (the previous
  // free+realloc model measurably decayed the max contiguous block over a
  // session). The bytes are deposited in the build-scratch registry so
  // memory-hungry build phases (e.g. InflateStream's tinfl state + window)
  // can claim them instead of allocating.
  uint32_t size = 0;
  uint8_t* scratch = display.lendFrameBufferStorage(&size);
  frameBuffer = nullptr;
  frameBufferLoans++;
  if (scratch) {
    buildscratch::lend(scratch, size);
  }
}

bool GfxRenderer::restoreFrameBufferAfterBuild() {
  buildscratch::reclaim();
  display.returnFrameBufferStorage();  // cannot fail: the allocation was never freed
  frameBuffer = display.getFrameBuffer();
  return frameBuffer != nullptr;
}

GfxRenderer::FrameBufferLoan::FrameBufferLoan(GfxRenderer& renderer) : renderer_(renderer) {
  // Nesting guard: if the framebuffer is already lent out (an outer loan),
  // stay inert so this end() cannot return storage the outer loan still owns.
  if (!renderer_.hasFrameBuffer()) return;
  renderer_.releaseFrameBufferForBuild();
  active_ = true;
}

void GfxRenderer::FrameBufferLoan::end() {
  if (!active_) return;
  active_ = false;
  if (!renderer_.restoreFrameBufferAfterBuild()) {
    // Only reachable if the framebuffer never existed, which begin() already
    // asserts against; kept as a backstop since running blind helps nobody.
    LOG_ERR("GFX", "Framebuffer restore failed - restarting");
    ESP.restart();
  }
}

bool GfxRenderer::isFontCacheScanning() const { return fontCacheManager_ && fontCacheManager_->isScanning(); }

void GfxRenderer::insertFont(const int fontId, EpdFontFamily font) {
  invalidateDrawnBoxes();  // a box looked up before this id existed was cached as a failure
  auto result = fontMap.insert({fontId, font});
  if (!result.second) {
    LOG_ERR("GFX", "Font ID %d already registered, ignoring duplicate", fontId);
  }
}

int GfxRenderer::resolveTextFontId(const int fontId, const char* text, const EpdFontFamily::Style style) const {
  if (fallbackFontMap_.empty() || text == nullptr || *text == '\0') {
    return fontId;
  }
  const auto fbIt = fallbackFontMap_.find(fontId);
  if (fbIt == fallbackFontMap_.end()) {
    return fontId;  // no fallback registered for this font
  }
  const int fallbackFontId = fbIt->second;
  const auto fontIt = fontMap.find(fontId);
  const auto fallbackIt = fontMap.find(fallbackFontId);
  if (fontIt == fontMap.end() || fallbackIt == fontMap.end()) {
    return fontId;  // unknown primary or fallback not loaded — let the caller handle it
  }
  const EpdFontFamily& primary = fontIt->second;
  const EpdFontFamily& fallback = fallbackIt->second;
  const char* cursor = text;
  uint32_t cp;
  while ((cp = utf8NextCodepoint(reinterpret_cast<const uint8_t**>(&cursor)))) {
    // Only redirect for CJK the primary font cannot draw but the fallback can.
    // Latin/symbol strings the built-in UI fonts already cover are left
    // untouched, and a partial-coverage fallback (e.g. kana-only) is not worth
    // dragging the whole string into for glyphs it would also miss.
    if (utf8IsCjkCodepoint(cp) && !primary.hasCodepoint(cp, style) && fallback.hasCodepoint(cp, style)) {
      return fallbackFontId;
    }
  }
  return fontId;
}

void GfxRenderer::prewarmFallbackText(const int fontId, const TextGetter getter, const void* ctx,
                                      const uint32_t textCount, const EpdFontFamily::Style style) const {
  if (getter == nullptr || textCount == 0) {
    return;
  }
  // Resolve the fallback id from the first string that actually redirects; a
  // screen with no CJK strings resolves nothing and this is a no-op.
  int fallbackFontId = fontId;
  for (uint32_t i = 0; i < textCount && fallbackFontId == fontId; i++) {
    const char* text = getter(ctx, i);
    if (text == nullptr || *text == '\0') continue;
    fallbackFontId = resolveTextFontId(fontId, text, style);
  }
  if (fallbackFontId == fontId) {
    return;
  }
  const auto sdIt = sdCardFonts_.find(fallbackFontId);
  if (sdIt == sdCardFonts_.end()) {
    return;
  }
  const uint8_t styleMask = static_cast<uint8_t>(1u << (static_cast<uint8_t>(style) & 0x03));
  // Append one virtual index for U+2026: truncation measures every long row
  // as "label…", so an ellipsis missing from the batch forces a union rebuild
  // on the first repaint.
  struct WrapCtx {
    TextGetter getter;
    const void* ctx;
    uint32_t count;
  } wrap{getter, ctx, textCount};
  const auto withEllipsis = [](const void* wc, uint32_t i) -> const char* {
    const auto* w = static_cast<const WrapCtx*>(wc);
    return i < w->count ? w->getter(w->ctx, i) : "\xe2\x80\xa6";
  };
  // loadKernLig=false: see ensureSdGlyphsResident below.
  sdIt->second->prewarm(withEllipsis, &wrap, textCount + 1, styleMask, /*metadataOnly=*/false,
                        /*loadKernLig=*/false);
}

void GfxRenderer::prewarmFallbackText(const int fontId, const char* text, const EpdFontFamily::Style style) const {
  if (text == nullptr || *text == '\0') {
    return;
  }
  const int resolvedFontId = resolveTextFontId(fontId, text, style);
  if (resolvedFontId != fontId) {
    ensureSdGlyphsResident(resolvedFontId, text, style, false);
  }
}

void GfxRenderer::ensureSdGlyphsResident(const int fontId, const char* text, const EpdFontFamily::Style style,
                                         const bool metadataOnly) const {
  const auto sdIt = sdCardFonts_.find(fontId);
  if (sdIt == sdCardFonts_.end()) {
    return;
  }
  // SUP/SUB bits don't select a distinct .cpfont style bitstream — mask to the
  // base style. resolveStyleMask() inside prewarm folds absent styles.
  // loadKernLig=false: redirected fallback strings (CJK titles, filenames)
  // have no useful kern pairs, and the ~3KB class-table load plus per-rebuild
  // mini-matrix build cost heap and SD time exactly where these strings live
  // (heap-tight UI screens). The reader's PrewarmScope path keeps kern; a
  // kern-wanting request that subset-hits a kern-free mini tops the matrix up
  // in prewarmStyle without re-reading glyphs.
  const uint8_t styleMask = static_cast<uint8_t>(1u << (static_cast<uint8_t>(style) & 0x03));
  sdIt->second->prewarm(text, styleMask, metadataOnly, /*loadKernLig=*/false);
}

// Translate logical (x,y) coordinates to physical panel coordinates based on current orientation
// This should always be inlined for better performance
static inline void rotateCoordinates(const GfxRenderer::Orientation orientation, const int x, const int y, int* phyX,
                                     int* phyY, const uint16_t panelWidth, const uint16_t panelHeight) {
  switch (orientation) {
    case GfxRenderer::Portrait: {
      // Logical portrait (480x800) → panel (800x480)
      // Rotation: 90 degrees clockwise
      *phyX = y;
      *phyY = panelHeight - 1 - x;
      break;
    }
    case GfxRenderer::LandscapeClockwise: {
      // Logical landscape (800x480) rotated 180 degrees (swap top/bottom and left/right)
      *phyX = panelWidth - 1 - x;
      *phyY = panelHeight - 1 - y;
      break;
    }
    case GfxRenderer::PortraitInverted: {
      // Logical portrait (480x800) → panel (800x480)
      // Rotation: 90 degrees counter-clockwise
      *phyX = panelWidth - 1 - y;
      *phyY = x;
      break;
    }
    case GfxRenderer::LandscapeCounterClockwise: {
      // Logical landscape (800x480) aligned with panel orientation
      *phyX = x;
      *phyY = y;
      break;
    }
  }
}

// Output of screenRectToAlignedMemRect: a rectangle in panel-memory
// coordinates whose x and width are guaranteed to be multiples of 8 (the
// SDK's EInkDisplay::displayWindow alignment requirement). `valid == false`
// means the input was empty or fully outside the panel.
struct AlignedMemRect {
  uint16_t x = 0;
  uint16_t y = 0;
  uint16_t w = 0;
  uint16_t h = 0;
  bool valid = false;
};

// Translate a screen-coordinate rectangle (the coordinate system used by
// fillRect / drawText / the rest of the renderer's public API) into a
// panel-memory rectangle suitable for direct framebuffer indexing. Rotates
// the rectangle's two opposite corners with rotateCoordinates(), takes the
// bounding box (which naturally swaps width/height in Portrait /
// PortraitInverted), then snaps the x extent outward to multiples of 8 and
// clamps to panel bounds. Precondition: panel dims are multiples of 8 (true
// for the 800x480 panel), so clamping cannot re-break alignment.
static AlignedMemRect screenRectToAlignedMemRect(GfxRenderer::Orientation orientation, int sx, int sy, int sw, int sh,
                                                 uint16_t panelWidth, uint16_t panelHeight) {
  AlignedMemRect out;
  if (sw <= 0 || sh <= 0) return out;

  // rotateCoordinates works in DEVICE space (it is parameterised by the
  // framebuffer dims), so scale the logical rect up first. Folds away at scale 1.
  const int S = cp::renderScale();
  int x0, y0, x1, y1;
  rotateCoordinates(orientation, sx * S, sy * S, &x0, &y0, panelWidth, panelHeight);
  rotateCoordinates(orientation, (sx + sw) * S - 1, (sy + sh) * S - 1, &x1, &y1, panelWidth, panelHeight);

  const int memXLo = std::min(x0, x1);
  const int memYLo = std::min(y0, y1);
  const int memXHi = std::max(x0, x1) + 1;  // exclusive upper bound
  const int memYHi = std::max(y0, y1) + 1;

  // Snap x outward to multiples of 8.
  int alignedXLo = memXLo & ~0x7;        // round down
  int alignedXHi = (memXHi + 7) & ~0x7;  // round up

  if (alignedXLo < 0) alignedXLo = 0;
  if (alignedXHi > panelWidth) alignedXHi = panelWidth;
  int clampedYLo = memYLo;
  int clampedYHi = memYHi;
  if (clampedYLo < 0) clampedYLo = 0;
  if (clampedYHi > panelHeight) clampedYHi = panelHeight;

  if (alignedXHi <= alignedXLo || clampedYHi <= clampedYLo) return out;

  out.x = static_cast<uint16_t>(alignedXLo);
  out.y = static_cast<uint16_t>(clampedYLo);
  out.w = static_cast<uint16_t>(alignedXHi - alignedXLo);
  out.h = static_cast<uint16_t>(clampedYHi - clampedYLo);
  out.valid = true;
  return out;
}

// Rotated90CW draws COUNTER-clockwise content: the run climbs toward -y and the
// page must be turned clockwise to read it. Rotated90CCW is its 180-degree
// mirror -- the run descends toward +y and the page is turned counter-clockwise.
// The names describe the glyph transform; the reader's turn is the opposite one.
// The owner's "rotation is clockwise" names the CONTENT, so the wide-table page
// (T-021) is drawn with Rotated90CCW (lib/Epub/Epub/parsers/RotatedTablePlacement.h,
// which records the one build that read it the other way).
enum class TextRotation { None, Rotated90CW, Rotated90CCW };

// Glyph plotting target. `deviceSpace` is only ever true when a hi-res
// companion face is in play (RENDER_SCALE > 1): the glyph bitmap is already
// rasterised at the framebuffer's pixel density, so each of its pixels is ONE
// framebuffer pixel and the cursor arrives pre-multiplied. At scale 1 the
// parameter is always false and these fold back to the original calls.
template <bool deviceSpace>
static inline void plotGlyphPixel(const GfxRenderer& renderer, const int x, const int y, const bool state) {
#if CROSSPOINT_RENDER_SCALE > 1
  if constexpr (deviceSpace) {
    renderer.drawPixelDevice(x, y, state);
    return;
  }
#endif
  renderer.drawPixel(x, y, state);
}

template <bool deviceSpace>
static inline bool glyphInBand(const GfxRenderer& renderer, const int x0, const int y0, const int x1, const int y1) {
#if CROSSPOINT_RENDER_SCALE > 1
  if constexpr (deviceSpace) {
    return renderer.glyphIntersectsStripDevice(x0, y0, x1, y1);
  }
#endif
  return renderer.glyphIntersectsStrip(x0, y0, x1, y1);
}

// Shared glyph rendering logic for normal and rotated text.
// Coordinate mapping and cursor advance direction are selected at compile time via the template parameter.
// Render a glyph at 50% scale. Used for SUP/SUB style bits.
//
// Each destination pixel represents a 2x2 source block. Drawing when that block
// contains ink preserves thin strokes that nearest-neighbor sampling can skip.
//
// The advance width is also halved in drawText() so layout reserves exactly the right
// horizontal space for the scaled glyph.
template <bool deviceSpace = false>
static void renderCharScaled(const GfxRenderer& renderer, GfxRenderer::RenderMode renderMode,
                             const EpdFontFamily& fontFamily, const uint32_t cp, int cursorX, int cursorY,
                             const bool pixelState, const EpdFontFamily::Style style) {
  EpdGlyph scratch;
  uint32_t glyphIndex = 0;
  // A missing solid block symbol is metrics only (see EpdFont::getGlyphMetrics). Device space (the
  // hi-res companion) never asks for one: drawText keeps those on the base face.
  const EpdGlyph* glyph = deviceSpace ? fontFamily.getGlyph(cp, scratch, style, nullptr, &glyphIndex)
                                      : fontFamily.getGlyphMetrics(cp, scratch, style, nullptr, &glyphIndex);
  if (!glyph) return;

  const EpdFontData* fontData = fontFamily.getData(style);
  if (!deviceSpace && glyphIndex == GLYPH_INDEX_SOLID) {
    // Half size, like every sup/sub glyph; the BW pass only, as a bitmap of full-ink pixels would be.
    if (renderMode == GfxRenderer::BW) {
      renderer.fillGlyphRect(cursorX + glyph->left / 2, cursorY - glyph->top / 2, (glyph->width + 1) / 2,
                             (glyph->height + 1) / 2, pixelState);
    }
    return;
  }
  const uint8_t* bitmap = renderer.getGlyphBitmap(fontData, glyph, glyphIndex);
  if (!bitmap) return;

  const int srcW = glyph->width;
  const int srcH = glyph->height;
  const int dstW = (srcW + 1) / 2;  // ceil so odd-width glyphs aren't clipped
  const int dstH = (srcH + 1) / 2;
  // Scale the glyph bearing by the same factor so the scaled glyph sits at the correct
  // pixel offset from the (already-shifted) cursor position.
  const int baseX = cursorX + glyph->left / 2;
  const int baseY = cursorY - glyph->top / 2;

  if (fontData->is2Bit) {
    // 2-bit packed format: 4 pixels per byte, MSB first, 2 bits per pixel.
    // raw value: 0=white, 1=light-gray, 2=dark-gray, 3=black.
    for (int dstY = 0; dstY < dstH; dstY++) {
      const int srcY = dstY * 2;
      for (int dstX = 0; dstX < dstW; dstX++) {
        const int srcX = dstX * 2;
        uint8_t coverage = 0;
        uint8_t maxRaw = 0;
        for (int sampleY = 0; sampleY < 2 && srcY + sampleY < srcH; sampleY++) {
          for (int sampleX = 0; sampleX < 2 && srcX + sampleX < srcW; sampleX++) {
            const int pos = (srcY + sampleY) * srcW + srcX + sampleX;
            const uint8_t byte = bitmap[pos >> 2];
            const uint8_t raw = (byte >> ((3 - (pos & 3)) * 2)) & 0x3;
            coverage += raw;
            if (raw > maxRaw) maxRaw = raw;
          }
        }
        if (maxRaw >= 2 || coverage >= 2) {
          plotGlyphPixel<deviceSpace>(renderer, baseX + dstX, baseY + dstY, pixelState);
        }
      }
    }
  } else {
    // 1-bit packed format: 8 pixels per byte, MSB first.
    for (int dstY = 0; dstY < dstH; dstY++) {
      const int srcY = dstY * 2;
      for (int dstX = 0; dstX < dstW; dstX++) {
        const int srcX = dstX * 2;
        bool hasInk = false;
        for (int sampleY = 0; sampleY < 2 && srcY + sampleY < srcH; sampleY++) {
          for (int sampleX = 0; sampleX < 2 && srcX + sampleX < srcW; sampleX++) {
            const int pos = (srcY + sampleY) * srcW + srcX + sampleX;
            const uint8_t byte = bitmap[pos >> 3];
            const uint8_t bit = 7 - (pos & 7);
            if ((byte >> bit) & 1) {
              hasInk = true;
            }
          }
        }
        if (hasInk) {
          plotGlyphPixel<deviceSpace>(renderer, baseX + dstX, baseY + dstY, pixelState);
        }
      }
    }
  }
}

template <TextRotation rotation = TextRotation::None, bool deviceSpace = false>
static void renderCharImpl(const GfxRenderer& renderer, GfxRenderer::RenderMode renderMode,
                           const EpdFontFamily& fontFamily, const uint32_t cp, int cursorX, int cursorY,
                           const bool pixelState, const EpdFontFamily::Style style) {
  EpdFontFamily::GlyphSource glyphSource = EpdFontFamily::GlyphSource::Direct;
  EpdGlyph scratch;
  uint32_t glyphIndex = 0;
  const EpdGlyph* glyph = deviceSpace ? fontFamily.getGlyph(cp, scratch, style, &glyphSource, &glyphIndex)
                                      : fontFamily.getGlyphMetrics(cp, scratch, style, &glyphSource, &glyphIndex);
  if (!glyph) {
    // DBG, not ERR: the firmware does not control what codepoints reach it. An
    // EPUB, a BLE-typed note, or a model answer can all carry an emoji no
    // built-in face represents (none carries U+FFFD either, so getGlyph cannot
    // even fall back). At ERR this fired once per character PER PAINT and fed
    // the RTC_NOINIT crash ring, pushing real panic history out of a 16-entry
    // buffer -- a missing glyph is a content fact, not a fault. B-009.
    LOG_DBG("GFX", "No glyph for codepoint %d", cp);
    return;
  }

  // A face with no U+FFFD substitutes '?' (B-009), and a '?' standing in for a
  // missing character is INDISTINGUISHABLE from one the author typed -- which
  // is worse than the empty space sweep item #38 reported, because it reads as
  // content. Draw the '?' glyph's own cell as a hollow box instead. Reusing the
  // substitute's metrics is the whole trick: every measure walk in this file
  // already measured that glyph, so the box cannot disagree with the layout the
  // way an invented advance would (B-036 is the same lesson from the other
  // side). A face that DOES carry U+FFFD already draws an unmistakable mark and
  // is left alone.
  const bool drawNotdefBox = glyphSource == EpdFontFamily::GlyphSource::Fallback;

  const EpdFontData* fontData = fontFamily.getData(style);
  const bool is2Bit = fontData->is2Bit;
  const uint8_t width = glyph->width;
  const uint8_t height = glyph->height;
  const int left = glyph->left;
  const int top = glyph->top;

  // Tiled-grayscale band culling: if this glyph's physical y-extent is entirely
  // outside the active strip, skip it before the expensive bitmap decode. This
  // is what makes per-band re-rendering cheap. No-op outside strip mode.
  if constexpr (rotation == TextRotation::Rotated90CW) {
    const int ob = cursorX + fontData->ascender - top;
    const int ib = cursorY - left;
    if (!glyphInBand<deviceSpace>(renderer, ob, ib - (width - 1), ob + height - 1, ib)) {
      return;
    }
  } else if constexpr (rotation == TextRotation::Rotated90CCW) {
    const int ob = cursorX - (fontData->ascender - top) - (height - 1);
    const int ib = cursorY + left;
    if (!glyphInBand<deviceSpace>(renderer, ob, ib, ob + height - 1, ib + (width - 1))) {
      return;
    }
  } else {
    const int gx0 = cursorX + left;
    const int gy0 = cursorY - top;
    if (!glyphInBand<deviceSpace>(renderer, gx0, gy0, gx0 + width - 1, gy0 + height - 1)) {
      return;
    }
  }

  // For Normal:  outer loop advances screenY, inner loop advances screenX
  // For Rotated: outer loop advances screenX, inner loop advances screenY (in reverse)
  int outerBase, innerBase;
  if constexpr (rotation == TextRotation::Rotated90CW) {
    outerBase = cursorX + fontData->ascender - top;  // screenX = outerBase + glyphY
    innerBase = cursorY - left;                      // screenY = innerBase - glyphX
  } else if constexpr (rotation == TextRotation::Rotated90CCW) {
    // The 180-degree mirror of the CW case: both glyph axes reverse, so the
    // band grows the other way and the run descends instead of climbing.
    outerBase = cursorX - (fontData->ascender - top);  // screenX = outerBase - glyphY
    innerBase = cursorY + left;                        // screenY = innerBase + glyphX
  } else {
    outerBase = cursorY - top;   // screenY = outerBase + glyphY
    innerBase = cursorX + left;  // screenX = innerBase + glyphX
  }

  // The glyph-cell mapping, in the box's terms. It is the same arithmetic the
  // bitmap loops below do inline -- kept separate rather than shared because
  // those loops walk every pixel in scan order with the bitmap index riding
  // along, and the box touches only the rim. What matters is that both land in
  // the same cell, so the box occupies exactly the pixels the substitute's
  // bitmap would have.
  const auto plotCell = [&](const int glyphX, const int glyphY) {
    int screenX, screenY;
    if constexpr (rotation == TextRotation::Rotated90CW) {
      screenX = outerBase + glyphY;
      screenY = innerBase - glyphX;
    } else if constexpr (rotation == TextRotation::Rotated90CCW) {
      screenX = outerBase - glyphY;
      screenY = innerBase + glyphX;
    } else {
      screenX = innerBase + glyphX;
      screenY = outerBase + glyphY;
    }
    plotGlyphPixel<deviceSpace>(renderer, screenX, screenY, pixelState);
  };

  if (!deviceSpace && glyphIndex == GLYPH_INDEX_SOLID) {
    // A solid block symbol the face lacks (upstream 7394e40fa): one filled rectangle in the glyph's
    // own cell, so it lands exactly where the bitmap would have and measures as it draws. The BW pass
    // paints it and the grayscale passes leave it alone -- every pixel is full ink (level 0), which
    // GlyphAaPlanes never flags into a plane -- and `pixelState` is the ink, so dark mode needs no
    // branch. Not routed through fillRect(): that one is a no-op in text-only mode, and this is text.
    if (renderMode == GfxRenderer::BW && width > 0 && height > 0) {
      if constexpr (rotation == TextRotation::Rotated90CW) {
        renderer.fillGlyphRect(outerBase, innerBase - width + 1, height, width, pixelState);
      } else if constexpr (rotation == TextRotation::Rotated90CCW) {
        renderer.fillGlyphRect(outerBase - height + 1, innerBase, height, width, pixelState);
      } else {
        renderer.fillGlyphRect(innerBase, outerBase, width, height, pixelState);
      }
    }
    return;
  }

  if (drawNotdefBox) {
    // Ink on the rim only. The BW pass paints it and the grayscale passes leave
    // it alone: the box is a hairline rule, not a shape with antialiased edges,
    // and flagging it into a gray plane would leave the rim half-painted when a
    // page renders BW-only.
    if (renderMode == GfxRenderer::BW && width > 0 && height > 0) {
      for (int glyphX = 0; glyphX < width; glyphX++) {
        plotCell(glyphX, 0);
        plotCell(glyphX, height - 1);
      }
      for (int glyphY = 1; glyphY < height - 1; glyphY++) {
        plotCell(0, glyphY);
        plotCell(width - 1, glyphY);
      }
    }
    return;
  }

  const uint8_t* bitmap = renderer.getGlyphBitmap(fontData, glyph, glyphIndex);
  if (bitmap == nullptr) return;

  // One table decides which glyph level the BW base pass paints and which
  // plane each antialiased level flags, for both output polarities. See
  // GlyphAaPlanes.h — in particular for WHY dark mode leaves the antialiased
  // levels unpainted instead of painting them. 2-bit glyphs only; a 1-bit
  // glyph paints its ink with pixelState in every pass.
  const GlyphAa::Planes aa = renderer.getGlyphAaPlanes();
  const uint8_t baseInkMask = aa.baseInk;
  const uint8_t planeMask = (renderMode == GfxRenderer::GRAYSCALE_MSB)   ? aa.msb
                            : (renderMode == GfxRenderer::GRAYSCALE_LSB) ? aa.lsb
                                                                         : 0;

  // Fast path: the whole glyph in one call (GfxRenderer::drawGlyphBitmap), with
  // the same levels, the same state and the same cell mapping as the per-pixel
  // loops below. Those loops stay as the fallback for every case it declines.
  {
    glyphBitmap::Frame frame;
    if constexpr (rotation == TextRotation::Rotated90CW) {
      frame = {outerBase, innerBase, 0, -1, 1, 0};  // glyph x runs up, glyph y runs right
    } else if constexpr (rotation == TextRotation::Rotated90CCW) {
      frame = {outerBase, innerBase, 0, 1, -1, 0};  // glyph x runs down, glyph y runs left
    } else {
      frame = {innerBase, outerBase, 1, 0, 0, 1};
    }
    const bool bwPass = renderMode == GfxRenderer::BW;
    const uint8_t rawLevels = glyphBitmap::rawLevels(bwPass ? baseInkMask : planeMask);
    const bool clearBits = (!is2Bit || bwPass) ? pixelState : false;
    if (renderer.drawGlyphBitmap(bitmap, width, height, frame, deviceSpace, is2Bit, rawLevels, clearBits
#if GFX_GRAY_PAIR
                                 ,
                                 glyphBitmap::rawLevels(aa.msb)
#endif
                                     )) {
      return;
    }
  }

  // Per-pixel fallback: the loops as they were before the fast path. A
  // parameter, not the local, carries the plane mask so a gray pair can run
  // the loops once per plane (below).
  const auto perPixel = [&](const uint8_t passMask) {
    if (is2Bit) {
      int pixelPosition = 0;
      for (int glyphY = 0; glyphY < height; glyphY++) {
        const int outerCoord = (rotation == TextRotation::Rotated90CCW) ? (outerBase - glyphY) : (outerBase + glyphY);
        for (int glyphX = 0; glyphX < width; glyphX++, pixelPosition++) {
          int screenX, screenY;
          if constexpr (rotation == TextRotation::Rotated90CW) {
            screenX = outerCoord;
            screenY = innerBase - glyphX;
          } else if constexpr (rotation == TextRotation::Rotated90CCW) {
            screenX = outerCoord;
            screenY = innerBase + glyphX;
          } else {
            screenX = innerBase + glyphX;
            screenY = outerCoord;
          }

          const uint8_t byte = bitmap[pixelPosition >> 2];
          const uint8_t bit_index = (3 - (pixelPosition & 3)) * 2;
          // the direct bit from the font is 0 -> white, 1 -> light gray, 2 -> dark gray, 3 -> black
          // we swap this to better match the way images and screen think about colors:
          // 0 -> black, 1 -> dark gray, 2 -> light gray, 3 -> white
          const uint8_t bmpVal = 3 - ((byte >> bit_index) & 0x3);

          if (renderMode == GfxRenderer::BW) {
            // Ink. In light mode that is every non-white level; in dark mode
            // with an overlay coming, only the levels that are to end up solid,
            // because a level left unpainted is the one that reaches the panel
            // black and can therefore be lifted to gray.
            if ((baseInkMask >> bmpVal) & 1) {
              plotGlyphPixel<deviceSpace>(renderer, screenX, screenY, pixelState);
            }
          } else if ((passMask >> bmpVal) & 1) {
            // Grayscale pass: flag this pixel in the active plane. Dedicated X3
            // gray LUTs now provide proper 4-level gray on both devices. We
            // have to flag pixels in reverse for the gray buffers, as 0 leave
            // alone, 1 update.
            plotGlyphPixel<deviceSpace>(renderer, screenX, screenY, false);
          }
        }
      }
    } else {
      int pixelPosition = 0;
      for (int glyphY = 0; glyphY < height; glyphY++) {
        const int outerCoord = (rotation == TextRotation::Rotated90CCW) ? (outerBase - glyphY) : (outerBase + glyphY);
        for (int glyphX = 0; glyphX < width; glyphX++, pixelPosition++) {
          int screenX, screenY;
          if constexpr (rotation == TextRotation::Rotated90CW) {
            screenX = outerCoord;
            screenY = innerBase - glyphX;
          } else if constexpr (rotation == TextRotation::Rotated90CCW) {
            screenX = outerCoord;
            screenY = innerBase + glyphX;
          } else {
            screenX = innerBase + glyphX;
            screenY = outerCoord;
          }

          const uint8_t byte = bitmap[pixelPosition >> 3];
          const uint8_t bit_index = 7 - (pixelPosition & 7);

          if ((byte >> bit_index) & 1) {
            plotGlyphPixel<deviceSpace>(renderer, screenX, screenY, pixelState);
          }
        }
      }
    }
  };
#if GFX_GRAY_PAIR
  if (renderer.grayPairActive()) {
    // A gray pair paints each plane with its own mask: split it and run the
    // loops once per plane, exactly as two separate plane passes would.
    renderer.forEachGrayPairPlane([&](const bool msbPlane) { perPixel(msbPlane ? aa.msb : aa.lsb); });
    return;
  }
#endif
  perPixel(planeMask);
}

#if CROSSPOINT_RENDER_SCALE > 1
// Logical pixel -> a RENDER_SCALE x RENDER_SCALE block of device pixels. This is
// what keeps every non-glyph primitive (rules, fills, icons, images, arcs)
// looking exactly as it does at scale 1: the shape is unchanged, only its
// sampling grid is finer. Glyphs bypass this via the hi-res path in drawText().
void GfxRenderer::drawPixel(const int x, const int y, const bool state) const {
  const int S = cp::renderScale();
  const int dx0 = x * S;
  const int dy0 = y * S;
  for (int j = 0; j < S; ++j) {
    for (int i = 0; i < S; ++i) {
      drawPixelDevice(dx0 + i, dy0 + j, state);
    }
  }
}

// IMPORTANT: This function is in critical rendering path and is called for every pixel. Please keep it as simple and
// efficient as possible.
void GfxRenderer::drawPixelDevice(const int x, const int y, const bool state) const {
#else
// IMPORTANT: This function is in critical rendering path and is called for every pixel. Please keep it as simple and
// efficient as possible.
void GfxRenderer::drawPixel(const int x, const int y, const bool state) const {
#endif
  int phyX = 0;
  int phyY = 0;

  // Note: this call should be inlined for better performance
  rotateCoordinates(orientation, x, y, &phyX, &phyY, panelWidth, panelHeight);

  // Bounds checking against runtime panel dimensions
  if (phyX < 0 || phyX >= panelWidth || phyY < 0 || phyY >= panelHeight) {
#ifdef GFX_BOUNDS_COUNTER
    outOfRange.count++;
    outOfRange.lastX = x;
    outOfRange.lastY = y;
    outOfRange.lastPhyX = phyX;
    outOfRange.lastPhyY = phyY;
#endif
    LOG_ERR("GFX", "!! Outside range (%d, %d) -> (%d, %d)", x, y, phyX, phyY);
    return;
  }

  // This pixel is now dirty. Placed AFTER the bounds check so a clipped pixel
  // cannot widen the rect, and before the strip redirect so a strip write still
  // counts -- the strip is composited into the same panel.
  markDirty(phyX, phyY);

  // Tiled grayscale: redirect writes to the strip scratch and clip to the
  // current band. Single predictable branch on the hot per-pixel path.
  uint8_t* target = frameBuffer;
  uint32_t rowY = static_cast<uint32_t>(phyY);
  if (_stripActive) {
    if (phyY < _stripY0 || phyY >= _stripY0 + _stripRows) {
      return;  // pixel outside the band currently being rendered
    }
    target = _stripBuf;
    rowY = static_cast<uint32_t>(phyY - _stripY0);
  }

  // Calculate byte position and bit position
  const uint32_t byteIndex = rowY * panelWidthBytes + (phyX / 8);
  const uint8_t bitPosition = 7 - (phyX % 8);  // MSB first

  if (state) {
    target[byteIndex] &= ~(1 << bitPosition);  // Clear bit
  } else {
    target[byteIndex] |= 1 << bitPosition;  // Set bit
  }
#if GFX_GRAY_PAIR
  // Gray pair: a plain pixel is the same in both planes (only glyph levels
  // differ per plane, and renderCharImpl splits the pair for those).
  if (_grayPairMsb) {
    if (state) {
      _grayPairMsb[byteIndex] &= ~(1 << bitPosition);
    } else {
      _grayPairMsb[byteIndex] |= 1 << bitPosition;
    }
  }
#endif
}

// Equivalence with the per-pixel loops, case by case (each is what drawPixel /
// drawPixelDevice does per pixel, hoisted):
//   * rotation: rotateCoordinates is an orthogonal affine map, so rotating the
//     origin and its two unit neighbors gives the exact physical position of
//     every glyph pixel as origin + gx * dx + gy * dy;
//   * bounds: the whole cell is tested once and an off-panel glyph is declined,
//     so the per-pixel test could never have failed for a glyph drawn here;
//   * strip band: draw() clips to [originY, originY + rows) of getWriteTarget(),
//     the same band drawPixel tests, and addresses the same byte and bit;
//   * dirty rect: drawPixel marks each pixel it paints. The cell rect marked
//     here contains all of them (the rect only ever over-reports, which
//     GfxRenderer.h documents as safe). A pass that paints no level marks
//     nothing, as before.
bool GfxRenderer::drawGlyphBitmap(const uint8_t* bitmap, const int width, const int height,
                                  const glyphBitmap::Frame& frame, const bool deviceSpace, const bool twoBit,
                                  const uint8_t rawLevels, const bool clearBits
#if GFX_GRAY_PAIR
                                  ,
                                  const uint8_t pairLevels
#endif
) const {
#ifdef GFX_GLYPH_FASTPATH_TOGGLE
  if (!glyphFastPathEnabled) return false;
#endif
#if CROSSPOINT_RENDER_SCALE > 1
  // A logical pixel is an S x S block of device pixels here; only S == 1 is
  // the same as one device pixel.
  if (!deviceSpace && cp::renderScale() != 1) return false;
#else
  (void)deviceSpace;
#endif
  if (width <= 0 || height <= 0) return true;  // the loops draw nothing either

  glyphBitmap::Target target{getWriteTarget(), panelWidth, panelWidthBytes, getWriteOriginY(), getWriteRows(), {}};
  glyphBitmap::Frame& physical = target.frame;
  rotateCoordinates(orientation, frame.x, frame.y, &physical.x, &physical.y, panelWidth, panelHeight);
  int nextX, nextY;
  rotateCoordinates(orientation, frame.x + frame.dxX, frame.y + frame.dxY, &nextX, &nextY, panelWidth, panelHeight);
  physical.dxX = nextX - physical.x;
  physical.dxY = nextY - physical.y;
  rotateCoordinates(orientation, frame.x + frame.dyX, frame.y + frame.dyY, &nextX, &nextY, panelWidth, panelHeight);
  physical.dyX = nextX - physical.x;
  physical.dyY = nextY - physical.y;

  // The glyph cell's opposite corner, then its inclusive physical box.
  const int farX = physical.x + (width - 1) * physical.dxX + (height - 1) * physical.dyX;
  const int farY = physical.y + (width - 1) * physical.dxY + (height - 1) * physical.dyY;
  const int x0 = std::min(physical.x, farX);
  const int x1 = std::max(physical.x, farX);
  const int y0 = std::min(physical.y, farY);
  const int y1 = std::max(physical.y, farY);
  if (x0 < 0 || y0 < 0 || x1 >= panelWidth || y1 >= panelHeight) return false;

#if GFX_GRAY_PAIR
  const bool pair = _grayPairMsb != nullptr;
  if (twoBit && rawLevels == 0 && (!pair || pairLevels == 0)) return true;  // no plane paints a level
#else
  if (twoBit && rawLevels == 0) return true;  // this pass paints no level of a 2-bit glyph
#endif

#ifdef GFX_GLYPH_FASTPATH_TOGGLE
  glyphFastPathGlyphs++;
#endif
  markDirtyRect(x0, y0, x1, y1);
#if GFX_GRAY_PAIR
  if (pair) {
    glyphBitmap::drawPair(bitmap, width, height, twoBit, rawLevels, pairLevels, clearBits, target, _grayPairMsb,
                          glyphBitmap::Clip{0, 0, width, height});
    return true;
  }
#endif
  glyphBitmap::draw(bitmap, width, height, twoBit, rawLevels, clearBits, target,
                    glyphBitmap::Clip{0, 0, width, height});
  return true;
}

int GfxRenderer::getTextWidth(const int fontId, const char* text, const EpdFontFamily::Style style,
                              const BidiUtils::BidiBaseDir baseDir) const {
  if (text == nullptr || *text == '\0') {
    return 0;
  }

  // Measure with the same font drawText would render with (see resolveTextFontId)
  // so wrapping, truncation and centering of CJK strings stay consistent.
  const int resolvedFontId = resolveTextFontId(fontId, text, style);
  const auto fontIt = fontMap.find(resolvedFontId);
  if (fontIt == fontMap.end()) {
    LOG_ERR("GFX", "Font %d not found", resolvedFontId);
    return 0;
  }

  std::string visual;
  const char* renderedText = resolveVisualText(text, visual, baseDir);

  // Redirected to the SD fallback: batch-load the string's glyphs so the
  // per-codepoint measurement loop below doesn't fault them in one SD read
  // at a time (#2725).
  if (resolvedFontId != fontId) {
    ensureSdGlyphsResident(resolvedFontId, renderedText, style, true);
  }

  int w = 0, h = 0;
  fontIt->second.getTextDimensions(renderedText, &w, &h, style);
  return w;
}

void GfxRenderer::drawCenteredText(const int fontId, const int y, const char* text, const bool black,
                                   const EpdFontFamily::Style style, const BidiUtils::BidiBaseDir baseDir) const {
  const int x = (getScreenWidth() - getTextWidth(fontId, text, style, baseDir)) / 2;
  drawText(fontId, x, y, text, black, style, baseDir);
}

void GfxRenderer::drawText(const int fontId, const int x, const int y, const char* text, const bool black,
                           const EpdFontFamily::Style style, const BidiUtils::BidiBaseDir baseDir) const {
  // cannot draw a NULL / empty string
  if (text == nullptr || *text == '\0') {
    return;
  }

  // Route CJK-bearing strings to the fallback font when the requested font
  // lacks the glyphs (e.g. Chinese book titles drawn with a Latin UI font).
  const int resolvedFontId = resolveTextFontId(fontId, text, style);

  std::string visual;
  const char* renderedText = resolveVisualText(text, visual, baseDir);

  // Baseline from the resolved font; when the string was redirected to the
  // fallback, the caller positioned this line with the REQUESTED font's
  // metrics (row bands, icon centering), so center the fallback's line box
  // inside the requested font's line box instead of letting a taller/shorter
  // fallback hang below or float above the row's visual center.
  int yPos = y + getFontAscenderSize(resolvedFontId);
  if (resolvedFontId != fontId) {
    yPos += (getLineHeight(fontId) - getLineHeight(resolvedFontId)) / 2;
  }
  int lastBaseX = x;
  int lastBaseLeft = 0;
  int lastBaseWidth = 0;
  int lastBaseTop = 0;
  int32_t prevAdvanceFP = 0;  // 12.4 fixed-point: prev glyph's advance + next kern for snap

  if (fontCacheManager_ && fontCacheManager_->isScanning()) {
    fontCacheManager_->recordText(renderedText, resolvedFontId, style);
    return;
  }

  // Redirected to the SD fallback: batch-load the string's glyphs so the draw
  // loop below doesn't fault them in one SD read at a time (#2725).
  if (resolvedFontId != fontId) {
    ensureSdGlyphsResident(resolvedFontId, renderedText, style, false);
  }

  const auto fontIt = fontMap.find(resolvedFontId);
  if (fontIt == fontMap.end()) {
    LOG_ERR("GFX", "Font %d not found", resolvedFontId);
    return;
  }
  const auto& font = fontIt->second;

#if CROSSPOINT_RENDER_SCALE > 1
  // Hi-res glyph blit. `font` above stays the ONLY source of metrics -- the
  // cursor walk below (advanceX, kerning, ligatures, the fp4 snap) is untouched,
  // so every glyph lands on exactly the logical pixel it would at scale 1. The
  // companion face only supplies a denser BITMAP for that position, drawn on the
  // device grid at (logical * RENDER_SCALE). No companion registered => nullptr
  // => the 1x glyph replicated, i.e. today's output.
  const EpdFontFamily* hiRes = getHiResFamily(resolvedFontId);
#endif

  const char* textCursor = renderedText;
  uint32_t cp;
  uint32_t prevCp = 0;
  while ((cp = utf8NextCodepoint(reinterpret_cast<const uint8_t**>(&textCursor)))) {
    // RTL vowel marks (Hebrew niqqud, Arabic harakat) ride the combining-mark
    // path: zero-advance overlays on the preceding base glyph (applyBidiVisual
    // emits base-then-marks per UAX#9 L3). anchorFor pins position-sensitive
    // niqqud (dagesh, shin/sin dots, holam) to their spot on the base; other
    // marks stay centered, raised above the base or (kasra) at their
    // font-native position. Fonts without their glyphs — the built-ins — miss
    // the getGlyph lookup and skip them, as before.
    if (utf8IsCombiningMark(cp) || BidiUtils::isTransparentMark(cp)) {
      // getGlyph falls back to U+FFFD, which would be stamped over the base.
      if (!font.hasCodepoint(cp, style)) continue;
      const auto combiningGlyph = font.getGlyph(cp, style);
      if (!combiningGlyph) continue;
      const auto anchor = combiningMark::anchorFor(cp);
      const int raiseBy =
          combiningMark::raiseAboveBase(anchor, combiningGlyph->top, combiningGlyph->height, lastBaseTop);
      const int combiningX = combiningMark::anchorOver(anchor, lastBaseX, lastBaseLeft, lastBaseWidth,
                                                       combiningGlyph->left, combiningGlyph->width);
#if CROSSPOINT_RENDER_SCALE > 1
      if (hiRes && hiRes->getGlyph(cp, style)) {
        renderCharImpl<TextRotation::None, true>(*this, renderMode, *hiRes, cp, combiningX * renderScale(),
                                                 (yPos - raiseBy) * renderScale(), black, style);
        continue;
      }
#endif
      renderCharImpl<TextRotation::None>(*this, renderMode, font, cp, combiningX, yPos - raiseBy, black, style);
      continue;
    }

    cp = font.applyLigatures(cp, textCursor, style);

    // B-036: the glyph is fetched BEFORE the kern so a missing one severs the
    // pair in BOTH directions -- no kern INTO the hole here, and no kern OUT
    // of it via the prevCp reset below. getTextBounds (EpdFont.cpp) already
    // measures this way; if the draw side kerned where the measure side did
    // not, a line measured as exactly fitting could draw wider and clip.
    EpdGlyph scratch;
    uint32_t glyphIndex = 0;
    const EpdGlyph* glyph = font.getGlyphMetrics(cp, scratch, style, nullptr, &glyphIndex);
    // A missing solid block is drawn from the base face's metrics only: a hi-res companion has
    // nothing denser to offer for a filled rectangle, and drawing it from the companion's own
    // metrics could land a pixel off the cell the layout measured.
    const bool solidBlock = glyph && glyphIndex == GLYPH_INDEX_SOLID;

    // Differential rounding: snap (previous advance + current kern) as one unit so
    // identical character pairs always produce the same pixel step regardless of
    // where they fall on the line.
    if (prevCp != 0) {
      const int8_t kernFP = glyph ? font.getKerning(prevCp, cp, style) : 0;  // 4.4 FP
      lastBaseX += fp4::toPixel(prevAdvanceFP + kernFP);                     // snap 12.4 FP to nearest pixel
    }

    lastBaseLeft = glyph ? glyph->left : 0;
    lastBaseWidth = glyph ? glyph->width : 0;
    lastBaseTop = glyph ? glyph->top : 0;
    prevAdvanceFP = glyph ? glyph->advanceX : 0;  // 12.4 fixed-point

    const bool isSupSub = (style & (EpdFontFamily::SUP | EpdFontFamily::SUB)) != 0;
    if (isSupSub) {
      // Halve the advance so the cursor advances by the same amount the scaled glyph
      // actually occupies, keeping spacing correct without needing a separate smaller font.
      prevAdvanceFP = (prevAdvanceFP + 1) / 2;
    }

#if CROSSPOINT_RENDER_SCALE > 1
    if (hiRes && !solidBlock && hiRes->getGlyph(cp, style)) {
      const int devX = lastBaseX * renderScale();
      const int devY = yPos * renderScale();
      if (isSupSub) {
        // renderCharScaled halves the glyph. A RENDER_SCALE-x face halved on the
        // device grid is exactly the half-size logical glyph, supersampled.
        renderCharScaled<true>(*this, renderMode, *hiRes, cp, devX, devY, black, style);
      } else {
        renderCharImpl<TextRotation::None, true>(*this, renderMode, *hiRes, cp, devX, devY, black, style);
      }
      prevCp = glyph ? cp : 0;  // B-036
      continue;
    }
#endif
    if (isSupSub) {
      // yPos already carries the vertical offset applied by TextBlock::render().
      renderCharScaled(*this, renderMode, font, cp, lastBaseX, yPos, black, style);
    } else {
      renderCharImpl<TextRotation::None>(*this, renderMode, font, cp, lastBaseX, yPos, black, style);
    }
    // B-036: a missing glyph must not become a kern partner. getTextBounds
    // resets prevCp when getGlyph fails (EpdFont.cpp:38), so if the draw side
    // kept the codepoint, a line measured as exactly fitting could draw a
    // kern pair wider and clip at the margin. Same expression on every
    // draw/measure loop, hiRes branches included -- the kern always comes
    // from the BASE font, so the base glyph's presence decides on both sides.
    prevCp = glyph ? cp : 0;
  }
}

namespace {
const char* resolveVisualText(const char* text, std::string& visualBuffer, const BidiUtils::BidiBaseDir baseDir) {
  if (!text || *text == '\0') return text;

  if (baseDir != BidiUtils::BidiBaseDir::RTL) {
    // Byte-level scan: skip BiDi when no RTL script lead bytes are present.
    // Hebrew UTF-8 lead bytes: 0xD6-0xD7; Arabic/Syriac: 0xD8-0xDB.
    // This covers all RTL content without false negatives and avoids triggering
    // the full UAX#9 algorithm for Latin-extended, em-dashes, accented text, etc.
    bool hasRtlBytes = false;
    for (const unsigned char* q = reinterpret_cast<const unsigned char*>(text); *q; ++q) {
      if (*q >= 0xD6 && *q <= 0xDB) {
        hasRtlBytes = true;
        break;
      }
    }
    if (!hasRtlBytes) return text;
  }

  if (BidiUtils::applyBidiVisual(text, visualBuffer, static_cast<int>(baseDir)) && !visualBuffer.empty()) {
    return visualBuffer.c_str();
  }
  return text;
}
}  // namespace

void GfxRenderer::drawLine(int x1, int y1, int x2, int y2, const bool state) const {
  if (fontCacheManager_ && fontCacheManager_->isScanning()) return;
  if (_textOnly) return;
  if (x1 == x2) {
    if (y2 < y1) {
      std::swap(y1, y2);
    }
    for (int y = y1; y <= y2; y++) {
      drawPixel(x1, y, state);
    }
  } else if (y1 == y2) {
    if (x2 < x1) {
      std::swap(x1, x2);
    }
    for (int x = x1; x <= x2; x++) {
      drawPixel(x, y1, state);
    }
  } else {
    // Bresenham's line algorithm — integer arithmetic only
    int dx = x2 - x1;
    int dy = y2 - y1;
    int sx = (dx > 0) ? 1 : -1;
    int sy = (dy > 0) ? 1 : -1;
    dx = sx * dx;  // abs
    dy = sy * dy;  // abs

    int err = dx - dy;
    while (true) {
      drawPixel(x1, y1, state);
      if (x1 == x2 && y1 == y2) break;
      int e2 = 2 * err;
      if (e2 > -dy) {
        err -= dy;
        x1 += sx;
      }
      if (e2 < dx) {
        err += dx;
        y1 += sy;
      }
    }
  }
}

#if CROSSPOINT_RENDER_SCALE > 1
// One-pixel Bresenham in DEVICE coordinates. The logical drawLine() above cannot
// be reused for this: every pixel it writes is a RENDER_SCALE-sized block.
//
// A member would have to be declared in the header and would widen the public
// surface for one caller, so it is file-local; drawPixelDevice() does its own
// rotation and bounds work, exactly as drawPixel() does for the logical form.
static void drawLineDevice(const GfxRenderer& renderer, int x1, int y1, const int x2, const int y2, const bool state) {
  int dx = x2 - x1;
  int dy = y2 - y1;
  const int sx = (dx > 0) ? 1 : -1;
  const int sy = (dy > 0) ? 1 : -1;
  dx = sx * dx;
  dy = sy * dy;
  int err = dx - dy;
  while (true) {
    renderer.drawPixelDevice(x1, y1, state);
    if (x1 == x2 && y1 == y2) break;
    const int e2 = 2 * err;
    if (e2 > -dy) {
      err -= dy;
      x1 += sx;
    }
    if (e2 < dx) {
      err += dx;
      y1 += sy;
    }
  }
}
#endif

// Thickness grows along the run's MINOR axis, so it is perpendicular to the
// line rather than always downward.
//
// This used to offset in y unconditionally, which thickens a horizontal line
// correctly and does nothing at all to a vertical one: with x1 == x2 the loop
// redraws the same column lineWidth times, so the line never widens -- it just
// ends up lineWidth-1 px LONGER at the bottom. Callers had no way to see that
// from the call site, and it shipped: the keyboard's Return arrow is a vertical
// riser plus a horizontal shaft, and raising its stroke moved the shaft while
// leaving the riser at 1 px; the Space bracket has the same split, a 3 px base
// between two 1 px ridges; FreeInkUI's stepper-row draws a plus sign with both
// strokes at 2 and gets a 2 px bar crossed by a 1 px one.
//
// A 45-degree diagonal is deliberately left as it was. dy > dx is false when
// they are equal, so it keeps taking the y offset and renders identically --
// its perpendicular thickness stays width/sqrt(2), about 0.7x. That is a real
// inaccuracy, but it is the OLD inaccuracy, and correcting it would change
// every chevron, tick and X mark in the UI to fix nothing anyone reported.
// Every horizontal caller is likewise untouched, by the same equality.
void GfxRenderer::drawLine(int x1, int y1, int x2, int y2, const int lineWidth, const bool state) const {
  if (_textOnly) return;
  const int dx = std::abs(x2 - x1);
  const int dy = std::abs(y2 - y1);
#if CROSSPOINT_RENDER_SCALE > 1
  // A SLANTED thick line is rasterized at DEVICE resolution on a supersampled
  // host build, so its staircase steps are one device pixel instead of
  // RENDER_SCALE of them.
  //
  // drawPixel() paints a RENDER_SCALE x RENDER_SCALE block (GfxRenderer.h:377),
  // which is exactly right for an axis-aligned edge -- a scaled straight line is
  // still straight -- and exactly wrong for a diagonal, whose steps get scaled
  // with it. Text does not have this problem: the hi-res glyph path addresses
  // device pixels one at a time. So on the surfaces that ship supersampled
  // (crosspoint-simulator/ios/CMakeLists.txt:89,208 pins the iOS app at
  // RENDER_SCALE=3) every drawn diagonal sat at a third of the resolution of the
  // characters beside it -- reported against the on-screen keyboard's Return
  // arrow, whose two barbs are the only slanted strokes on the panel
  // (freeink-sdk .../components/keyboard/keyboard.h:681-686).
  //
  // The SHAPE is deliberately unchanged: same shear-thickening along the minor
  // axis, same endpoints, same total weight (lineWidth * RENDER_SCALE device
  // rows == lineWidth logical rows). Only the sampling grid is finer, so this
  // cannot move a layout or alter the 45-degree thickness convention the comment
  // above rules on. It compiles out entirely at RENDER_SCALE == 1, which is every
  // device build -- so it is not a fix anyone can see on an X3 or an X4.
  //
  // Axis-aligned runs take the ordinary path below: their block-replicated union
  // is already identical to a device-resolution rect, and routing them here would
  // change nothing but the cost.
  if (dx != 0 && dy != 0) {
    const int S = cp::renderScale();
    // x is sampled at the centre of the logical column so the run stays centred
    // in the pixels the logical form would have covered; the thickness offset
    // starts at the logical row's top edge so the band occupies exactly the same
    // extent it does at scale 1.
    const int thick = lineWidth * S;
    if (dy > dx) {
      for (int i = 0; i < thick; i++) {
        drawLineDevice(*this, x1 * S + i, y1 * S + S / 2, x2 * S + i, y2 * S + S / 2, state);
      }
    } else {
      for (int i = 0; i < thick; i++) {
        drawLineDevice(*this, x1 * S + S / 2, y1 * S + i, x2 * S + S / 2, y2 * S + i, state);
      }
    }
    return;
  }
#endif
  if (dy > dx) {
    for (int i = 0; i < lineWidth; i++) {
      drawLine(x1 + i, y1, x2 + i, y2, state);
    }
    return;
  }
  for (int i = 0; i < lineWidth; i++) {
    drawLine(x1, y1 + i, x2, y2 + i, state);
  }
}

void GfxRenderer::drawRect(const int x, const int y, const int width, const int height, const bool state) const {
  drawLine(x, y, x + width - 1, y, state);
  drawLine(x + width - 1, y, x + width - 1, y + height - 1, state);
  drawLine(x + width - 1, y + height - 1, x, y + height - 1, state);
  drawLine(x, y, x, y + height - 1, state);
}

// Border is inside the rectangle
void GfxRenderer::drawRect(const int x, const int y, const int width, const int height, const int lineWidth,
                           const bool state) const {
  if (_textOnly) return;
  // -1 because width/height are extents, not the last coordinate: the far edge
  // of an (x, width) rect is x + width - 1. The 5-argument overload above has
  // always done this; this one did not, so every border landed one pixel right
  // of and below the rect it was handed, contradicting the comment above. A
  // caller drawing flush to the right or bottom edge would have had that side
  // silently dropped by drawPixel's bounds check.
  for (int i = 0; i < lineWidth; i++) {
    const int right = x + width - 1 - i;
    const int bottom = y + height - 1 - i;
    drawLine(x + i, y + i, right, y + i, state);
    drawLine(right, y + i, right, bottom, state);
    drawLine(right, bottom, x + i, bottom, state);
    drawLine(x + i, bottom, x + i, y + i, state);
  }
}

void GfxRenderer::drawArc(const int maxRadius, const int cx, const int cy, const int xDir, const int yDir,
                          const int lineWidth, const bool state) const {
  if (_textOnly) return;
  const int stroke = std::min(lineWidth, maxRadius);
  const int innerRadius = std::max(maxRadius - stroke, 0);
  const int outerRadius = maxRadius;

  if (outerRadius <= 0) {
    return;
  }

  const int outerRadiusSq = outerRadius * outerRadius;
  const int innerRadiusSq = innerRadius * innerRadius;

  int xOuter = outerRadius;
  int xInner = innerRadius;

  for (int dy = 0; dy <= outerRadius; ++dy) {
    while (xOuter > 0 && (xOuter * xOuter + dy * dy) > outerRadiusSq) {
      --xOuter;
    }
    // Keep the smallest x that still lies outside/at the inner radius,
    // i.e. (x^2 + y^2) >= innerRadiusSq.
    while (xInner > 0 && ((xInner - 1) * (xInner - 1) + dy * dy) >= innerRadiusSq) {
      --xInner;
    }

    if (xOuter < xInner) {
      continue;
    }

    const int x0 = cx + xDir * xInner;
    const int x1 = cx + xDir * xOuter;
    const int left = std::min(x0, x1);
    const int width = std::abs(x1 - x0) + 1;
    const int py = cy + yDir * dy;

    if (width > 0) {
      fillRect(left, py, width, 1, state);
    }
  }
};

// Border is inside the rectangle, rounded corners
void GfxRenderer::drawRoundedRect(const int x, const int y, const int width, const int height, const int lineWidth,
                                  const int cornerRadius, bool state) const {
  drawRoundedRect(x, y, width, height, lineWidth, cornerRadius, true, true, true, true, state);
}

// Border is inside the rectangle, rounded corners
void GfxRenderer::drawRoundedRect(const int x, const int y, const int width, const int height, const int lineWidth,
                                  const int cornerRadius, bool roundTopLeft, bool roundTopRight, bool roundBottomLeft,
                                  bool roundBottomRight, bool state) const {
  if (_textOnly) return;
  if (lineWidth <= 0 || width <= 0 || height <= 0) {
    return;
  }

  const int maxRadius = std::min({cornerRadius, width / 2, height / 2});
  if (maxRadius <= 0) {
    drawRect(x, y, width, height, lineWidth, state);
    return;
  }

  const int stroke = std::min(lineWidth, maxRadius);
  const int right = x + width - 1;
  const int bottom = y + height - 1;

  const int horizontalWidth = width - 2 * maxRadius;
  if (horizontalWidth > 0) {
    if (roundTopLeft || roundTopRight) {
      fillRect(x + maxRadius, y, horizontalWidth, stroke, state);
    }
    if (roundBottomLeft || roundBottomRight) {
      fillRect(x + maxRadius, bottom - stroke + 1, horizontalWidth, stroke, state);
    }
  }

  const int verticalHeight = height - 2 * maxRadius;
  if (verticalHeight > 0) {
    if (roundTopLeft || roundBottomLeft) {
      fillRect(x, y + maxRadius, stroke, verticalHeight, state);
    }
    if (roundTopRight || roundBottomRight) {
      fillRect(right - stroke + 1, y + maxRadius, stroke, verticalHeight, state);
    }
  }

  if (roundTopLeft) {
    drawArc(maxRadius, x + maxRadius, y + maxRadius, -1, -1, lineWidth, state);
  }
  if (roundTopRight) {
    drawArc(maxRadius, right - maxRadius, y + maxRadius, 1, -1, lineWidth, state);
  }
  if (roundBottomRight) {
    drawArc(maxRadius, right - maxRadius, bottom - maxRadius, 1, 1, lineWidth, state);
  }
  if (roundBottomLeft) {
    drawArc(maxRadius, x + maxRadius, bottom - maxRadius, -1, 1, lineWidth, state);
  }
}

void GfxRenderer::fillRect(const int x, const int y, const int width, const int height, const bool state) const {
  if (_textOnly) return;
  if (state) {
    fillRectImpl<Color::Black>(x, y, width, height);
  } else {
    fillRectImpl<Color::White>(x, y, width, height);
  }
}

// NOTE: Those are in critical path, and need to be templated to avoid runtime checks for every pixel.
// Any branching must be done outside the loops to avoid performance degradation.
template <>
void GfxRenderer::drawPixelDither<Color::Clear>(const int /*x*/, const int /*y*/) const {
  // Do nothing
}

template <>
void GfxRenderer::drawPixelDither<Color::Black>(const int x, const int y) const {
  drawPixel(x, y, true);
}

template <>
void GfxRenderer::drawPixelDither<Color::White>(const int x, const int y) const {
  drawPixel(x, y, false);
}

template <>
void GfxRenderer::drawPixelDither<Color::LightGray>(const int x, const int y) const {
  drawPixel(x, y, x % 2 == 0 && y % 2 == 0);
}

template <>
void GfxRenderer::drawPixelDither<Color::DarkGray>(const int x, const int y) const {
  drawPixel(x, y, (x + y) % 2 == 0);  // TODO: maybe find a better pattern?
}

// The block-symbol fill (EpdFont::getGlyphMetrics): the same rectangle writer as fillRect() minus
// the text-only gate, because a solid block IS text and must survive a text-only redraw. The scan-pass
// and strip guards live in fillRectImpl, so a prewarm scan still draws nothing.
void GfxRenderer::fillGlyphRect(const int x, const int y, const int width, const int height, const bool state) const {
  if (state) {
    fillRectImpl<Color::Black>(x, y, width, height);
  } else {
    fillRectImpl<Color::White>(x, y, width, height);
  }
}

void GfxRenderer::fillRectDither(const int x, const int y, const int width, const int height, Color color) const {
  if (_textOnly) return;
  switch (color) {
    case Color::Clear:
      break;
    case Color::Black:
      fillRectImpl<Color::Black>(x, y, width, height);
      break;
    case Color::White:
      fillRectImpl<Color::White>(x, y, width, height);
      break;
    case Color::LightGray:
      fillRectImpl<Color::LightGray>(x, y, width, height);
      break;
    case Color::DarkGray:
      fillRectImpl<Color::DarkGray>(x, y, width, height);
      break;
  }
}

template <Color C>
void GfxRenderer::fillRectImpl(const int x, const int y, const int width, const int height) const {
#if GFX_GRAY_PAIR
  if (_grayPairMsb) {
    // A fill does not depend on the plane: the same rect into each (upstream's shape).
    forEachGrayPairPlane([&](bool) { fillRectImpl<C>(x, y, width, height); });
    return;
  }
#endif
  if constexpr (C == Color::Clear) return;
  if (width <= 0 || height <= 0) return;
  if (fontCacheManager_ && fontCacheManager_->isScanning()) return;

  // Clip in logical space.
  const int screenW = getScreenWidth();
  const int screenH = getScreenHeight();
  const int lx0 = std::max(0, x);
  const int ly0 = std::max(0, y);
  const int lx1 = std::min(screenW, x + width);
  const int ly1 = std::min(screenH, y + height);
  if (lx0 >= lx1 || ly0 >= ly1) return;

  // Rotate the two opposing logical corners into physical-framebuffer space.
  // The bounding rect in physical space is the rect we need to fill — rotation
  // is rigid (no shear/stretch) so the bbox of the two corners IS the rect.
  // Scale to device pixels first: a logical rect covers S x S framebuffer pixels
  // per logical pixel, so the fill is the same shape at a finer sampling grid.
  const int S = cp::renderScale();
  int paX, paY, pbX, pbY;
  rotateCoordinates(orientation, lx0 * S, ly0 * S, &paX, &paY, panelWidth, panelHeight);
  rotateCoordinates(orientation, lx1 * S - 1, ly1 * S - 1, &pbX, &pbY, panelWidth, panelHeight);

  const int phyX0 = std::min(paX, pbX);
  const int phyX1 = std::max(paX, pbX);  // inclusive
  int phyY0 = std::min(paY, pbY);
  int phyY1 = std::max(paY, pbY);
  if (!_stripActive) markDirtyRect(phyX0, phyY0, phyX1, phyY1);

  // Strip mode: clip Y range to the active band and redirect writes.
  uint8_t* target = getWriteTarget();
  const int originY = getWriteOriginY();
  const int writeRows = getWriteRows();
  phyY0 = std::max(phyY0, originY);
  phyY1 = std::min(phyY1, originY + writeRows - 1);
  if (phyY0 > phyY1) return;

  // Bit/byte layout: MSB-first within a byte, so phyX → bit (7 - (phyX & 7)).
  // Head and tail masks cover only the in-rect bits of the first/last byte.
  const int byteStart = phyX0 >> 3;
  const int byteEnd = phyX1 >> 3;  // inclusive
  const uint8_t headMask = static_cast<uint8_t>(0xFFu >> (phyX0 & 7));
  const uint8_t tailMask = static_cast<uint8_t>(0xFFu << (7 - (phyX1 & 7)));
  const int32_t panelStride = static_cast<int32_t>(panelWidthBytes);

  if constexpr (C == Color::Black || C == Color::White) {
    // Solid fill. Framebuffer: 0 = black, 1 = white.
    const uint8_t fillByte = (C == Color::Black) ? 0x00u : 0xFFu;
    for (int py = phyY0; py <= phyY1; ++py) {
      uint8_t* row = target + static_cast<int32_t>(py - originY) * panelStride;
      if (byteStart == byteEnd) {
        const uint8_t mask = headMask & tailMask;
        if constexpr (C == Color::Black) {
          row[byteStart] &= static_cast<uint8_t>(~mask);
        } else {
          row[byteStart] |= mask;
        }
      } else {
        if constexpr (C == Color::Black) {
          row[byteStart] &= static_cast<uint8_t>(~headMask);
          if (byteEnd > byteStart + 1) {
            memset(row + byteStart + 1, fillByte, byteEnd - byteStart - 1);
          }
          row[byteEnd] &= static_cast<uint8_t>(~tailMask);
        } else {
          row[byteStart] |= headMask;
          if (byteEnd > byteStart + 1) {
            memset(row + byteStart + 1, fillByte, byteEnd - byteStart - 1);
          }
          row[byteEnd] |= tailMask;
        }
      }
    }
  } else {
    // Dither (LightGray / DarkGray). Both patterns have period 2 in logical
    // (x, y), so per physical row we precompute one byte that represents the
    // pattern across an 8-pixel stretch — every full byte in the row uses
    // that same value.
    //
    // dlxPerPhyX / dlyPerPhyX: how logical (x, y) change as phyX increments
    // along a physical row. Derived from inverting rotateCoordinates.
    int dlxPerPhyX = 0, dlyPerPhyX = 0;
    switch (orientation) {
      case Portrait:
        dlxPerPhyX = 0;
        dlyPerPhyX = 1;
        break;
      case PortraitInverted:
        dlxPerPhyX = 0;
        dlyPerPhyX = -1;
        break;
      case LandscapeClockwise:
        dlxPerPhyX = -1;
        dlyPerPhyX = 0;
        break;
      case LandscapeCounterClockwise:
        dlxPerPhyX = 1;
        dlyPerPhyX = 0;
        break;
    }

    // The dither pattern has period 2 in logical space, and each orientation
    // maps py to logical coords with a fixed parity relationship. The
    // blackMask byte therefore repeats with period 2 in py. Precompute both
    // variants outside the row loop to eliminate the per-row switch + 8-bit
    // construction loop.
    //
    // At RENDER_SCALE S each logical pixel spans S device rows and columns, so
    // the period in py becomes 2*S and the logical coordinate is the device
    // coordinate divided by S. That keeps the dither at LOGICAL resolution --
    // the fill looks pixel-for-pixel like scale 1, just replicated -- rather
    // than becoming a finer (and visibly different) pattern.
    const int S = cp::renderScale();
    const int MASK_PERIOD = 2 * S;
    // Indexed with % rather than & (MASK_PERIOD - 1), which is why there is no
    // power-of-two static_assert here: the period is 2, 4 or 6 and only two of
    // those are maskable. At a fixed scale this was constexpr and the compiler
    // emitted the same single AND the hand-written mask did; with the scale
    // latched at launch it is a variable, and the modulo is a real one. That is
    // the cost of the setting, and it is paid per ROW, not per pixel.
    //
    // The ARRAY, unlike the period, stays compile-time sized -- at the CEILING,
    // so it is large enough for any factor this binary can latch. A VLA here
    // would be the same trade for no benefit. Both index sites below are
    // non-negative: phyY0 is a clamped panel row and the loop only counts up
    // from it.
    uint8_t blackMasks[2 * cp::kRenderScaleMax];
    for (int parityIdx = 0; parityIdx < MASK_PERIOD; ++parityIdx) {
      const int samplePy = phyY0 + parityIdx;
      int lxBase = 0, lyBase = 0;
      switch (orientation) {
        case Portrait:
          lxBase = panelHeight - 1 - samplePy;
          lyBase = byteStart * 8;
          break;
        case PortraitInverted:
          lxBase = samplePy;
          lyBase = panelWidth - 1 - byteStart * 8;
          break;
        case LandscapeClockwise:
          lxBase = panelWidth - 1 - byteStart * 8;
          lyBase = panelHeight - 1 - samplePy;
          break;
        case LandscapeCounterClockwise:
          lxBase = byteStart * 8;
          lyBase = samplePy;
          break;
      }
      uint8_t mask = 0;
      for (int b = 0; b < 8; ++b) {
#if CROSSPOINT_RENDER_SCALE > 1
        // Device coords -> logical, floor-divided so the parity stays consistent
        // for the (unused) sample rows a short rect can push past the panel edge.
        const int dlx = lxBase + b * dlxPerPhyX;
        const int dly = lyBase + b * dlyPerPhyX;
        const int lx = (dlx >= 0 ? dlx : dlx - (S - 1)) / S;
        const int ly = (dly >= 0 ? dly : dly - (S - 1)) / S;
#else
        const int lx = lxBase + b * dlxPerPhyX;
        const int ly = lyBase + b * dlyPerPhyX;
#endif
        bool isBlack;
        if constexpr (C == Color::LightGray) {
          isBlack = ((lx & 1) == 0) && ((ly & 1) == 0);
        } else {  // DarkGray
          isBlack = (((lx + ly) & 1) == 0);
        }
        if (isBlack) mask |= static_cast<uint8_t>(1u << (7 - b));
      }
      blackMasks[samplePy % MASK_PERIOD] = mask;
    }

    for (int py = phyY0; py <= phyY1; ++py) {
      const uint8_t blackMask = blackMasks[py % MASK_PERIOD];
      const uint8_t whiteMask = static_cast<uint8_t>(~blackMask);

      // Dither writes BOTH inks (the slow path called drawPixel for every
      // pixel — setting or clearing — so we must do the same). Inside the
      // rect mask: write whiteMask (1s where white, 0s where black). Outside
      // the rect mask: leave the framebuffer untouched.
      uint8_t* row = target + static_cast<int32_t>(py - originY) * panelStride;
      if (byteStart == byteEnd) {
        const uint8_t rectMask = headMask & tailMask;
        row[byteStart] = static_cast<uint8_t>((row[byteStart] & ~rectMask) | (rectMask & whiteMask));
      } else {
        row[byteStart] = static_cast<uint8_t>((row[byteStart] & ~headMask) | (headMask & whiteMask));
        if (byteEnd > byteStart + 1) {
          // Period 2, so every full byte in this row is exactly whiteMask.
          memset(row + byteStart + 1, whiteMask, byteEnd - byteStart - 1);
        }
        row[byteEnd] = static_cast<uint8_t>((row[byteEnd] & ~tailMask) | (tailMask & whiteMask));
      }
    }
  }
}

template void GfxRenderer::fillRectImpl<Color::Black>(int, int, int, int) const;
template void GfxRenderer::fillRectImpl<Color::White>(int, int, int, int) const;
template void GfxRenderer::fillRectImpl<Color::LightGray>(int, int, int, int) const;
template void GfxRenderer::fillRectImpl<Color::DarkGray>(int, int, int, int) const;

void GfxRenderer::maskRoundedRectOutsideCorners(const int x, const int y, const int width, const int height,
                                                const int radius, const Color color) const {
  if (radius <= 0 || color == Color::Clear) {
    return;
  }

  const int rr = radius - 1;
  const int rr2 = rr * rr;
  for (int dy = 0; dy < radius; dy++) {
    for (int dx = 0; dx < radius; dx++) {
      const int tx = rr - dx;
      const int ty = rr - dy;
      if (tx * tx + ty * ty > rr2) {
        if (color == Color::White || color == Color::Black) {
          bool state = color == Color::Black;
          drawPixel(x + dx, y + dy, state);                           // top-left
          drawPixel(x + width - 1 - dx, y + dy, state);               // top-right
          drawPixel(x + dx, y + height - 1 - dy, state);              // bottom-left
          drawPixel(x + width - 1 - dx, y + height - 1 - dy, state);  // bottom-right
        } else if (color == Color::LightGray) {
          drawPixelDither<Color::LightGray>(x + dx, y + dy);                           // top-left
          drawPixelDither<Color::LightGray>(x + width - 1 - dx, y + dy);               // top-right
          drawPixelDither<Color::LightGray>(x + dx, y + height - 1 - dy);              // bottom-left
          drawPixelDither<Color::LightGray>(x + width - 1 - dx, y + height - 1 - dy);  // bottom-right
        } else if (color == Color::DarkGray) {
          drawPixelDither<Color::DarkGray>(x + dx, y + dy);                           // top-left
          drawPixelDither<Color::DarkGray>(x + width - 1 - dx, y + dy);               // top-right
          drawPixelDither<Color::DarkGray>(x + dx, y + height - 1 - dy);              // bottom-left
          drawPixelDither<Color::DarkGray>(x + width - 1 - dx, y + height - 1 - dy);  // bottom-right
        }
      }
    }
  }
}

template <Color color>
void GfxRenderer::fillArc(const int maxRadius, const int cx, const int cy, const int xDir, const int yDir) const {
  if (maxRadius <= 0) return;

  if constexpr (color == Color::Clear) {
    return;
  }

#if CROSSPOINT_RENDER_SCALE > 1
  // On a SUPERSAMPLED build, walk DEVICE rows instead of logical ones.
  //
  // The loop below scans one logical row at a time and fills it with fillRect,
  // and drawPixel paints an S x S block -- so the corner's staircase scales with
  // the shape while the text beside it does not. That is B-027, and at the
  // shipped iOS scale of 3 every rounded corner sits at a third of the
  // resolution of its own label.
  //
  // WHAT MADE THIS A RULING RATHER THAN A REFACTOR, and why it is neither now.
  // Unlike fillPolygon, an arc can be DITHERED, and a dither cell is defined in
  // LOGICAL pixels on purpose (see the fillRectDither comment: the fill must
  // look pixel-for-pixel like scale 1, replicated, not become a finer and
  // visibly different texture). The apparent conflict dissolves once the two are
  // separated: the BOUNDARY is geometry and belongs at device resolution, the
  // DITHER is texture and stays logical. So the span below is computed per
  // device row, and the ink decision still asks the logical coordinate
  // (dx / S, dy / S) -- the same parity drawPixelDither<> uses. A solid arc gets
  // a smooth edge; a dithered arc gets a smooth edge around an unchanged
  // texture. Nothing about the dither moves.
  //
  // Geometry is pinned to the logical shape so no corner shifts. Logical pixel k
  // covers device [k*S, (k+1)*S), so its centre is k*S + S/2, and the logical
  // loop's `x*x + dy*dy <= r*r` includes the pixel whose CENTRE is within
  // maxRadius -- an outer edge at maxRadius + 0.5. Both are carried over exactly.
  if (renderScale() > 1) {
    const double S = renderScale();
    const double centreX = cx * S + S / 2.0;
    const double centreY = cy * S + S / 2.0;
    const double R = (maxRadius + 0.5) * S;
    const double Rsq = R * R;

    const int devH = getScreenHeight() * renderScale();
    const int devW = getScreenWidth() * renderScale();
    const int rowLimit = static_cast<int>(R + S) + 1;

    for (int step = 0; step < rowLimit; ++step) {
      // Absolute device row, running outward from the centre pixel on the yDir
      // side -- step 0..S-1 are the centre logical row itself, which the logical
      // loop also includes whole at dy == 0.
      const int dy =
          (yDir >= 0) ? (cy * static_cast<int>(S) + step) : (cy * static_cast<int>(S) + static_cast<int>(S) - 1 - step);
      if (dy < 0 || dy >= devH) continue;

      const double ddy = (dy + 0.5) - centreY;
      const double under = Rsq - ddy * ddy;
      if (under < 0.0) continue;
      const double half = std::sqrt(under);

      // Half-open in the xDir direction, anchored on the centre pixel exactly as
      // the logical span runs from cx outward.
      int x0 = 0;
      int x1 = 0;
      if (xDir >= 0) {
        x0 = cx * static_cast<int>(S);
        x1 = static_cast<int>(centreX + half - 0.5);
      } else {
        x0 = static_cast<int>(centreX - half + 0.5);
        if (centreX - half + 0.5 > x0) x0 += 1;  // ceil
        x1 = cx * static_cast<int>(S) + static_cast<int>(S) - 1;
      }
      if (x0 < 0) x0 = 0;
      if (x1 >= devW) x1 = devW - 1;

      for (int dx = x0; dx <= x1; ++dx) {
        bool ink = false;
        if constexpr (color == Color::Black) {
          ink = true;
        } else if constexpr (color == Color::White) {
          ink = false;
        } else {
          // LOGICAL parity, matching drawPixelDither<>.
          const int lx = dx / renderScale();
          const int ly = dy / renderScale();
          if constexpr (color == Color::LightGray) {
            ink = (lx % 2 == 0 && ly % 2 == 0);
          } else {
            ink = ((lx + ly) % 2 == 0);
          }
        }
        drawPixelDevice(dx, dy, ink);
      }
    }
    return;
  }
#endif

  const int radiusSq = maxRadius * maxRadius;

  // Avoid sqrt by scanning from outer radius inward while y grows.
  int x = maxRadius;
  for (int dy = 0; dy <= maxRadius; ++dy) {
    while (x > 0 && (x * x + dy * dy) > radiusSq) {
      --x;
    }
    if (x < 0) break;

    const int py = cy + yDir * dy;
    if (py < 0 || py >= getScreenHeight()) continue;

    int x0 = cx;
    int x1 = cx + xDir * x;
    if (x0 > x1) std::swap(x0, x1);
    const int width = x1 - x0 + 1;

    if (width <= 0) continue;

    if constexpr (color == Color::Black) {
      fillRect(x0, py, width, 1, true);
    } else if constexpr (color == Color::White) {
      fillRect(x0, py, width, 1, false);
    } else {
      // LightGray / DarkGray: use existing dithered fill path.
      fillRectDither(x0, py, width, 1, color);
    }
  }
}

void GfxRenderer::fillRoundedRect(const int x, const int y, const int width, const int height, const int cornerRadius,
                                  const Color color) const {
  fillRoundedRect(x, y, width, height, cornerRadius, true, true, true, true, color);
}

void GfxRenderer::fillRoundedRect(const int x, const int y, const int width, const int height, const int cornerRadius,
                                  bool roundTopLeft, bool roundTopRight, bool roundBottomLeft, bool roundBottomRight,
                                  const Color color) const {
  if (_textOnly) return;
  if (width <= 0 || height <= 0) {
    return;
  }

  // Assume if we're not rounding all corners then we are only rounding one side
  const int roundedSides = (!roundTopLeft || !roundTopRight || !roundBottomLeft || !roundBottomRight) ? 1 : 2;
  const int maxRadius = std::min({cornerRadius, width / roundedSides, height / roundedSides});
  if (maxRadius <= 0) {
    fillRectDither(x, y, width, height, color);
    return;
  }

  const int horizontalWidth = width - 2 * maxRadius;
  if (horizontalWidth > 0) {
    fillRectDither(x + maxRadius + 1, y, horizontalWidth - 2, height, color);
  }

  const int leftFillTop = y + (roundTopLeft ? (maxRadius + 1) : 0);
  const int leftFillBottom = y + height - 1 - (roundBottomLeft ? (maxRadius + 1) : 0);
  if (leftFillBottom >= leftFillTop) {
    fillRectDither(x, leftFillTop, maxRadius + 1, leftFillBottom - leftFillTop + 1, color);
  }

  const int rightFillTop = y + (roundTopRight ? (maxRadius + 1) : 0);
  const int rightFillBottom = y + height - 1 - (roundBottomRight ? (maxRadius + 1) : 0);
  if (rightFillBottom >= rightFillTop) {
    fillRectDither(x + width - maxRadius - 1, rightFillTop, maxRadius + 1, rightFillBottom - rightFillTop + 1, color);
  }

  auto fillArcTemplated = [this](int maxRadius, int cx, int cy, int xDir, int yDir, Color color) {
    switch (color) {
      case Color::Clear:
        break;
      case Color::Black:
        fillArc<Color::Black>(maxRadius, cx, cy, xDir, yDir);
        break;
      case Color::White:
        fillArc<Color::White>(maxRadius, cx, cy, xDir, yDir);
        break;
      case Color::LightGray:
        fillArc<Color::LightGray>(maxRadius, cx, cy, xDir, yDir);
        break;
      case Color::DarkGray:
        fillArc<Color::DarkGray>(maxRadius, cx, cy, xDir, yDir);
        break;
    }
  };

  if (roundTopLeft) {
    fillArcTemplated(maxRadius, x + maxRadius, y + maxRadius, -1, -1, color);
  }

  if (roundTopRight) {
    fillArcTemplated(maxRadius, x + width - maxRadius - 1, y + maxRadius, 1, -1, color);
  }

  if (roundBottomRight) {
    fillArcTemplated(maxRadius, x + width - maxRadius - 1, y + height - maxRadius - 1, 1, 1, color);
  }

  if (roundBottomLeft) {
    fillArcTemplated(maxRadius, x + maxRadius, y + height - maxRadius - 1, -1, 1, color);
  }
}

void GfxRenderer::drawImage(const uint8_t bitmap[], const int x, const int y, const int width, const int height) const {
  if (_textOnly) return;
#if CROSSPOINT_RENDER_SCALE > 1
  // The SDK blit copies bytes 1:1 into the framebuffer, so it cannot express a
  // supersampled panel — and its bitmaps are stored pre-rotated, so re-plotting
  // them through the logical rotate would land them wrong (see drawIcon's note).
  // Instead reproduce the blit EXACTLY: work out the physical rect it would
  // occupy on the un-scaled panel, then write each of its pixels as a
  // RENDER_SCALE x RENDER_SCALE device block. Mapping-agnostic and pixel-exact.
  const int S = cp::renderScale();
  const int logicalPanelW = panelWidth / S;
  const int logicalPanelH = panelHeight / S;
  int rotatedX = 0;
  int rotatedY = 0;
  rotateCoordinates(orientation, x, y, &rotatedX, &rotatedY, logicalPanelW, logicalPanelH);
  switch (orientation) {
    case Portrait:
      rotatedY -= height;
      break;
    case PortraitInverted:
      rotatedX -= width;
      break;
    case LandscapeClockwise:
      rotatedY -= height;
      rotatedX -= width;
      break;
    case LandscapeCounterClockwise:
      break;
  }
  // The blit snaps x down to a byte boundary; match it.
  const int baseX = (rotatedX / 8) * 8;
  const int imageWidthBytes = width / 8;
  for (int row = 0; row < height; row++) {
    const int phyRow = rotatedY + row;
    if (phyRow < 0 || phyRow >= logicalPanelH) continue;
    for (int col = 0; col < imageWidthBytes * 8; col++) {
      const int phyCol = baseX + col;
      if (phyCol < 0 || phyCol >= logicalPanelW) continue;
      const uint8_t byte = bitmap[row * imageWidthBytes + (col >> 3)];
      const bool black = ((byte >> (7 - (col & 7))) & 1) == 0;
      for (int j = 0; j < S; ++j) {
        for (int i = 0; i < S; ++i) {
          markDirty(phyCol * S + i, phyRow * S + j);  // glyph blit bypasses drawPixel
          const uint32_t byteIndex =
              static_cast<uint32_t>(phyRow * S + j) * panelWidthBytes + static_cast<uint32_t>(phyCol * S + i) / 8;
          const uint8_t bitPosition = 7 - ((phyCol * S + i) % 8);
          if (black) {
            frameBuffer[byteIndex] &= ~(1 << bitPosition);
          } else {
            frameBuffer[byteIndex] |= 1 << bitPosition;
          }
        }
      }
    }
  }
  return;
#else
  int rotatedX = 0;
  int rotatedY = 0;
  rotateCoordinates(orientation, x, y, &rotatedX, &rotatedY, panelWidth, panelHeight);
  // Rotate origin corner. The bitmap is unrotated, so use its physical blit
  // dimensions; the far corner is (size - 1) away, not size.
  switch (orientation) {
    case Portrait:
      rotatedY -= height - 1;
      break;
    case PortraitInverted:
      rotatedX -= width - 1;
      break;
    case LandscapeClockwise:
      rotatedY -= height - 1;
      rotatedX -= width - 1;
      break;
    case LandscapeCounterClockwise:
      break;
  }
  // TODO: Rotate bits
  // HalDisplay writes the framebuffer directly; mark the whole panel rather than
  // re-derive its rotated rectangle here (an icon blit is rare and small, and
  // over-reporting only costs the window).
  markAllDirty();
  display.drawImage(bitmap, rotatedX, rotatedY, width, height);
#endif
}

void GfxRenderer::drawIcon(const uint8_t bitmap[], const int x, const int y, const int size) const {
  if (_textOnly) return;
  // Plot the icon pixel-by-pixel through drawPixel (which applies the orientation
  // transform) instead of the byte-aligned framebuffer blit. The blit snaps the
  // icon's position to 8px (one byte) along the rotated axis, which prevents it
  // from aligning with adjacent text; per-pixel plotting is pixel-precise.
  // Icons are square and 1bpp (MSB-first, bit==0 = ink). The (size-1-row, col)
  // mapping reproduces the Portrait orientation the blit produced; drawIcon is
  // only called by the UI themes, which all render in forced Portrait.
  const int rowBytes = (size + 7) / 8;
  for (int row = 0; row < size; row++) {
    for (int col = 0; col < size; col++) {
      const uint8_t byte = bitmap[row * rowBytes + (col >> 3)];
      const bool ink = ((byte >> (7 - (col & 7))) & 1) == 0;
      if (ink) {
        drawPixel(x + (size - 1 - row), y + col, true);
      }
    }
  }
}

void GfxRenderer::drawBitmap(const Bitmap& bitmap, const int x, const int y, const int maxWidth, const int maxHeight,
                             const float cropX, const float cropY, const bool eraseUnderInGray) const {
  if (fontCacheManager_ && fontCacheManager_->isScanning()) return;
  if (_textOnly) return;
  // For 1-bit bitmaps, use optimized 1-bit rendering path (no crop support for 1-bit)
  if (bitmap.is1Bit() && cropX == 0.0f && cropY == 0.0f) {
    drawBitmap1Bit(bitmap, x, y, maxWidth, maxHeight);
    return;
  }

  float scale = 1.0f;
  bool isScaled = false;
  int cropPixX = std::floor(bitmap.getWidth() * cropX / 2.0f);
  int cropPixY = std::floor(bitmap.getHeight() * cropY / 2.0f);
  LOG_DBG("GFX", "Cropping %dx%d by %dx%d pix, is %s", bitmap.getWidth(), bitmap.getHeight(), cropPixX, cropPixY,
          bitmap.isTopDown() ? "top-down" : "bottom-up");

  const float croppedWidth = (1.0f - cropX) * static_cast<float>(bitmap.getWidth());
  const float croppedHeight = (1.0f - cropY) * static_cast<float>(bitmap.getHeight());
  bool hasTargetBounds = false;
  float fitScale = 1.0f;

  if (maxWidth > 0 && croppedWidth > 0.0f) {
    fitScale = static_cast<float>(maxWidth) / croppedWidth;
    hasTargetBounds = true;
  }

  if (maxHeight > 0 && croppedHeight > 0.0f) {
    const float heightScale = static_cast<float>(maxHeight) / croppedHeight;
    fitScale = hasTargetBounds ? std::min(fitScale, heightScale) : heightScale;
    hasTargetBounds = true;
  }

  if (hasTargetBounds && fitScale < 1.0f) {
    scale = fitScale;
    isScaled = true;
  }
  LOG_DBG("GFX", "Scaling by %f - %s", scale, isScaled ? "scaled" : "not scaled");

  // Calculate output row size (2 bits per pixel, packed into bytes)
  // IMPORTANT: Use int, not uint8_t, to avoid overflow for images > 1020 pixels wide
  const int outputRowSize = (bitmap.getWidth() + 3) / 4;
  // One scratch block for both rows (output row, then the raw BMP row): one
  // heap allocation per image instead of two.
  const auto rowBytesSize = static_cast<size_t>(bitmap.getRowBytes());
  auto rowScratch = makeUniqueNoThrow<uint8_t[]>(static_cast<size_t>(outputRowSize) + rowBytesSize);
  if (!rowScratch) {
    LOG_ERR("GFX", "!! Failed to allocate BMP row buffers");
    return;
  }
  auto* outputRow = rowScratch.get();
  auto* rowBytes = rowScratch.get() + outputRowSize;

  for (int bmpY = 0; bmpY < (bitmap.getHeight() - cropPixY); bmpY++) {
    // The BMP's (0, 0) is the bottom-left corner (if the height is positive, top-left if negative).
    // Screen's (0, 0) is the top-left corner.
    int screenY = -cropPixY + (bitmap.isTopDown() ? bmpY : bitmap.getHeight() - 1 - bmpY);
    if (isScaled) {
      screenY = std::floor(screenY * scale);
    }
    screenY += y;  // the offset should not be scaled
    if (screenY >= getScreenHeight()) {
      // Top-down: every later row is lower still. Bottom-up: later rows move up
      // onto the screen, so consume this one and keep going.
      if (bitmap.isTopDown()) break;
      if (bitmap.readNextRow(outputRow, rowBytes) != BmpReaderError::Ok) {
        LOG_ERR("GFX", "Failed to read row %d from bitmap", bmpY);
        return;
      }
      continue;
    }

    if (bitmap.readNextRow(outputRow, rowBytes) != BmpReaderError::Ok) {
      LOG_ERR("GFX", "Failed to read row %d from bitmap", bmpY);
      return;
    }

    if (screenY < 0) {
      continue;
    }

    if (bmpY < cropPixY) {
      // Skip the row if it's outside the crop area
      continue;
    }

    for (int bmpX = cropPixX; bmpX < bitmap.getWidth() - cropPixX; bmpX++) {
      int screenX = bmpX - cropPixX;
      if (isScaled) {
        screenX = std::floor(screenX * scale);
      }
      screenX += x;  // the offset should not be scaled
      if (screenX >= getScreenWidth()) {
        break;
      }
      if (screenX < 0) {
        continue;
      }

      const uint8_t val = outputRow[bmpX / 4] >> (6 - ((bmpX * 2) % 8)) & 0x3;

      if (renderMode == BW && val < 3) {
        drawPixel(screenX, screenY);
      } else if (renderMode == GRAYSCALE_MSB && (val == 1 || val == 2)) {
        drawPixel(screenX, screenY, false);
      } else if (renderMode == GRAYSCALE_LSB && val == 1) {
        drawPixel(screenX, screenY, false);
      } else if (eraseUnderInGray && renderMode != BW && val < 3) {
        drawPixel(screenX, screenY, true);
      }
    }
  }

  // Bounding box actually painted above: the loops walk `source` pixels and map
  // pixel i to floor(i * scale), so the last one lands at floor((source-1)*scale).
  const int sourceWidth = bitmap.getWidth() - cropPixX * 2;
  const int sourceHeight = bitmap.getHeight() - cropPixY * 2;
  const int renderedWidth = isScaled ? static_cast<int>(std::floor((sourceWidth - 1) * scale)) + 1 : sourceWidth;
  const int renderedHeight = isScaled ? static_cast<int>(std::floor((sourceHeight - 1) * scale)) + 1 : sourceHeight;
  preserveImagePolarity(x, y, renderedWidth, renderedHeight);
}

void GfxRenderer::drawBitmap1Bit(const Bitmap& bitmap, const int x, const int y, const int maxWidth,
                                 const int maxHeight) const {
  if (_textOnly) return;
  float scale = 1.0f;
  bool isScaled = false;
  if (maxWidth > 0 && bitmap.getWidth() > maxWidth) {
    scale = static_cast<float>(maxWidth) / static_cast<float>(bitmap.getWidth());
    isScaled = true;
  }
  if (maxHeight > 0 && bitmap.getHeight() > maxHeight) {
    scale = std::min(scale, static_cast<float>(maxHeight) / static_cast<float>(bitmap.getHeight()));
    isScaled = true;
  }

  // For 1-bit BMP, output is still 2-bit packed (for consistency with readNextRow)
  const int outputRowSize = (bitmap.getWidth() + 3) / 4;
  const auto rowBytesSize = static_cast<size_t>(bitmap.getRowBytes());
  auto rowScratch = makeUniqueNoThrow<uint8_t[]>(static_cast<size_t>(outputRowSize) + rowBytesSize);
  if (!rowScratch) {
    LOG_ERR("GFX", "!! Failed to allocate 1-bit BMP row buffers");
    return;
  }
  auto* outputRow = rowScratch.get();
  auto* rowBytes = rowScratch.get() + outputRowSize;

  for (int bmpY = 0; bmpY < bitmap.getHeight(); bmpY++) {
    // Read rows sequentially using readNextRow
    if (bitmap.readNextRow(outputRow, rowBytes) != BmpReaderError::Ok) {
      LOG_ERR("GFX", "Failed to read row %d from 1-bit bitmap", bmpY);
      return;
    }

    // Calculate screen Y based on whether BMP is top-down or bottom-up
    const int bmpYOffset = bitmap.isTopDown() ? bmpY : bitmap.getHeight() - 1 - bmpY;
    int screenY = y + (isScaled ? static_cast<int>(std::floor(bmpYOffset * scale)) : bmpYOffset);
    if (screenY >= getScreenHeight()) {
      continue;  // Continue reading to keep row counter in sync
    }
    if (screenY < 0) {
      continue;
    }

    for (int bmpX = 0; bmpX < bitmap.getWidth(); bmpX++) {
      int screenX = x + (isScaled ? static_cast<int>(std::floor(bmpX * scale)) : bmpX);
      if (screenX >= getScreenWidth()) {
        break;
      }
      if (screenX < 0) {
        continue;
      }

      // Get 2-bit value (result of readNextRow quantization)
      const uint8_t val = outputRow[bmpX / 4] >> (6 - ((bmpX * 2) % 8)) & 0x3;

      // For 1-bit source: 0 or 1 -> map to black (0,1,2) or white (3)
      // val < 3 means black pixel (draw it)
      if (val < 3) {
        drawPixel(screenX, screenY, true);
      }
      // White pixels (val == 3) are not drawn (leave background)
    }
  }

  const int renderedWidth =
      isScaled ? static_cast<int>(std::floor((bitmap.getWidth() - 1) * scale)) + 1 : bitmap.getWidth();
  const int renderedHeight =
      isScaled ? static_cast<int>(std::floor((bitmap.getHeight() - 1) * scale)) + 1 : bitmap.getHeight();
  preserveImagePolarity(x, y, renderedWidth, renderedHeight);
}

void GfxRenderer::preserveImagePolarity(const int x, const int y, const int width, const int height) const {
  if (width <= 0 || height <= 0 || !frameBuffer) return;
  // Only the BW pass owns the framebuffer's polarity. A grayscale plane is a
  // mask ("nudge this pixel"), not a picture, so flipping a rectangle of it
  // would corrupt the overlay rather than preserve anything; a strip target
  // points at a scratch band, not the frame, for the same reason.
  if (renderMode != BW || _stripActive) return;
  if (!display.isInverted()) return;

  // Clip in logical space, then rotate the two opposing corners into physical
  // framebuffer space, exactly as fillRectImpl does. Rotation is rigid, so the
  // bounding box of the two rotated corners IS the rectangle.
  const int S = cp::renderScale();
  const int lx0 = std::max(0, x);
  const int ly0 = std::max(0, y);
  const int lx1 = std::min(getScreenWidth(), x + width);
  const int ly1 = std::min(getScreenHeight(), y + height);
  if (lx0 >= lx1 || ly0 >= ly1) return;

  int ax, ay, bx, by;
  rotateCoordinates(orientation, lx0 * S, ly0 * S, &ax, &ay, panelWidth, panelHeight);
  rotateCoordinates(orientation, lx1 * S - 1, ly1 * S - 1, &bx, &by, panelWidth, panelHeight);

  const int left = std::max(0, std::min(ax, bx));
  const int right = std::min(static_cast<int>(panelWidth) - 1, std::max(ax, bx));
  const int top = std::max(0, std::min(ay, by));
  const int bottom = std::min(static_cast<int>(panelHeight) - 1, std::max(ay, by));
  if (left > right || top > bottom) return;
  markDirtyRect(left, top, right, bottom);

  // MSB-first within a byte, so column c is bit (7 - (c & 7)). Head and tail
  // masks cover only the in-rect bits of the first and last byte; everything
  // between flips whole bytes.
  const int byteStart = left >> 3;
  const int byteEnd = right >> 3;  // inclusive
  const uint8_t headMask = static_cast<uint8_t>(0xFFu >> (left & 7));
  const uint8_t tailMask = static_cast<uint8_t>(0xFFu << (7 - (right & 7)));
  const int32_t panelStride = static_cast<int32_t>(panelWidthBytes);

  for (int row = top; row <= bottom; row++) {
    uint8_t* rowData = frameBuffer + static_cast<int32_t>(row) * panelStride;
    if (byteStart == byteEnd) {
      rowData[byteStart] ^= static_cast<uint8_t>(headMask & tailMask);
      continue;
    }
    rowData[byteStart] ^= headMask;
    for (int b = byteStart + 1; b < byteEnd; b++) {
      rowData[b] ^= static_cast<uint8_t>(0xFFu);
    }
    rowData[byteEnd] ^= tailMask;
  }
}

namespace {

// Signed area x2 of the triangle ABC. Positive for one winding, negative for
// the other; zero when the three points are collinear.
inline int triArea2(const int ax, const int ay, const int bx, const int by, const int cx, const int cy) {
  return (bx - ax) * (cy - ay) - (by - ay) * (cx - ax);
}

// Is P inside (or on the boundary of) the triangle ABC, given CCW winding?
//
// Three integer edge functions, each closed (>= 0). This is EXACT -- no
// division, so no truncation -- which is the whole point: the scanline path
// below computes each boundary x by integer division, and the direction that
// division truncates depends on which endpoint the edge loop happened to reach
// first. On a shape mirrored about a horizontal axis the two halves are walked
// in opposite directions, so the upper half rounded one way and the lower half
// the other, and the arrowhead came out a column narrower above the apex than
// below it (owner, 2026-08-15: "the top half is missing ink on its left side").
//
// Mirroring negates all three edge functions together, so a symmetric triangle
// rasterizes to a symmetric bitmap here by construction, not by luck.
inline bool triContains(const int px, const int py, const int ax, const int ay, const int bx, const int by,
                        const int cx, const int cy) {
  return triArea2(ax, ay, bx, by, px, py) >= 0 && triArea2(bx, by, cx, cy, px, py) >= 0 &&
         triArea2(cx, cy, ax, ay, px, py) >= 0;
}

}  // namespace

void GfxRenderer::fillPolygon(const int* xPoints, const int* yPoints, int numPoints, bool state) const {
  if (_textOnly) return;
  if (numPoints < 3) return;

  // A TRIANGLE is rasterized by exact half-space tests rather than by the
  // scanline sweep below.
  //
  // Two reasons, and only one of them is the rounding bug above. The other is
  // the sweep's parity rule: it counts an edge crossing when one endpoint is
  // strictly above the scanline and the other is at or below it, which includes
  // the row at each edge's MAXIMUM y and excludes the row at its minimum. For a
  // triangle whose apex sits level with the middle of its base that drops the
  // topmost row outright -- the head was 4 rows above the apex and 5 below.
  //
  // Restricted to three points on purpose. A 3-gon is always convex, so a
  // closed inside-test cannot double-fill or leave a seam. The other callers
  // pass 5, 6 and 2*ARC_PTS points (BaseTheme.cpp, DaisyEntryActivity.cpp) and
  // at least one of those is an annulus, where even-odd parity is doing real
  // work -- so they keep the sweep, unchanged.
  if (numPoints == 3) {
    int ax = xPoints[0], ay = yPoints[0];
    int bx = xPoints[1], by = yPoints[1];
    int cx = xPoints[2], cy = yPoints[2];
    // Normalize winding so all three edge functions share a sign.
    if (triArea2(ax, ay, bx, by, cx, cy) < 0) {
      std::swap(bx, cx);
      std::swap(by, cy);
    }

    int minX = ax < bx ? (ax < cx ? ax : cx) : (bx < cx ? bx : cx);
    int maxX = ax > bx ? (ax > cx ? ax : cx) : (bx > cx ? bx : cx);
    int minY = ay < by ? (ay < cy ? ay : cy) : (by < cy ? by : cy);
    int maxY = ay > by ? (ay > cy ? ay : cy) : (by > cy ? by : cy);

#if CROSSPOINT_RENDER_SCALE > 1
    // Device resolution, same convention as the sweep below: a logical vertex
    // samples at the centre of its logical pixel, so the shape stays where the
    // logical form put it while its edges gain RENDER_SCALE times the detail.
    {
      // The latched factor, not the ceiling RENDER_SCALE -- the one misuse
      // GfxRenderer.h's own comment on that constant warns about.
      const int S = cp::renderScale();
      const int dax = ax * S + S / 2, day = ay * S + S / 2;
      const int dbx = bx * S + S / 2, dby = by * S + S / 2;
      const int dcx = cx * S + S / 2, dcy = cy * S + S / 2;
      int x0 = minX * S, x1 = maxX * S + S - 1;
      int y0 = minY * S, y1 = maxY * S + S - 1;
      if (x0 < 0) x0 = 0;
      if (y0 < 0) y0 = 0;
      if (x1 >= getScreenWidth() * S) x1 = getScreenWidth() * S - 1;
      if (y1 >= getScreenHeight() * S) y1 = getScreenHeight() * S - 1;
      for (int y = y0; y <= y1; y++) {
        for (int x = x0; x <= x1; x++) {
          if (triContains(x, y, dax, day, dbx, dby, dcx, dcy)) drawPixelDevice(x, y, state);
        }
      }
      return;
    }
#else
    if (minX < 0) minX = 0;
    if (minY < 0) minY = 0;
    if (maxX >= getScreenWidth()) maxX = getScreenWidth() - 1;
    if (maxY >= getScreenHeight()) maxY = getScreenHeight() - 1;
    for (int y = minY; y <= maxY; y++) {
      for (int x = minX; x <= maxX; x++) {
        if (triContains(x, y, ax, ay, bx, by, cx, cy)) drawPixel(x, y, state);
      }
    }
    return;
#endif
  }

#if CROSSPOINT_RENDER_SCALE > 1
  // A polygon is rasterized at DEVICE resolution on a supersampled host build.
  //
  // drawPixel() paints a RENDER_SCALE x RENDER_SCALE block (GfxRenderer.h:378),
  // which is right for an axis-aligned edge and wrong for a slanted one: the
  // staircase gets scaled along with the shape, while the text beside it does
  // not (the hi-res glyph path addresses device pixels one at a time). The iOS
  // app ships at RENDER_SCALE=3 (crosspoint-simulator/ios/CMakeLists.txt:89,208),
  // so every polygon edge sat at a third of the resolution of the characters
  // around it. The keyboard's Return arrowhead is a filled triangle
  // (freeink-sdk .../components/keyboard/keyboard.h), and a blocky hypotenuse is
  // exactly what a chiselled tip looks like -- so this is what makes the point
  // read as a point on a phone.
  //
  // This is the polygon half of B-027. The arc/rounded-rect half is NOT the same
  // change and is deliberately not attempted here: those paths dither, and a
  // dither cell is defined in LOGICAL pixels on purpose, so they need a ruling
  // before they can be written in device space. fillPolygon does not dither --
  // it writes a solid `state` -- so it has no such question to answer.
  //
  // Vertices are sampled at the CENTRE of their logical pixel (v * S + S/2), the
  // same convention drawLineDevice() uses for its minor axis. That keeps the
  // shape centred on the pixels the logical form would have covered, so this
  // cannot shift a glyph by half a pixel in either direction; the area, and
  // therefore the ink weight, is unchanged to within one device pixel of
  // boundary. It compiles out entirely at RENDER_SCALE == 1, which is every
  // device build -- nothing here is visible on an X3 or an X4.
  {
    const int S = cp::renderScale();
    const auto sx = [&](const int i) { return xPoints[i] * S + S / 2; };
    const auto sy = [&](const int i) { return yPoints[i] * S + S / 2; };

    int minY = sy(0), maxY = sy(0);
    for (int i = 1; i < numPoints; i++) {
      if (sy(i) < minY) minY = sy(i);
      if (sy(i) > maxY) maxY = sy(i);
    }
    if (minY < 0) minY = 0;
    if (maxY >= getScreenHeight() * S) maxY = getScreenHeight() * S - 1;

    auto nodeX = makeUniqueNoThrow<int[]>(numPoints);
    if (!nodeX) {
      LOG_ERR("GFX", "!! Failed to allocate polygon node buffer");
      return;
    }

    for (int scanY = minY; scanY <= maxY; scanY++) {
      int nodes = 0;
      int j = numPoints - 1;
      for (int i = 0; i < numPoints; i++) {
        if ((sy(i) < scanY && sy(j) >= scanY) || (sy(j) < scanY && sy(i) >= scanY)) {
          const int dy = sy(j) - sy(i);
          if (dy != 0) nodeX[nodes++] = sx(i) + (scanY - sy(i)) * (sx(j) - sx(i)) / dy;
        }
        j = i;
      }
      std::sort(nodeX.get(), nodeX.get() + nodes);
      for (int i = 0; i < nodes - 1; i += 2) {
        int startX = nodeX[i];
        int endX = nodeX[i + 1];
        if (startX < 0) startX = 0;
        if (endX >= getScreenWidth() * S) endX = getScreenWidth() * S - 1;
        for (int x = startX; x <= endX; x++) {
          drawPixelDevice(x, scanY, state);
        }
      }
    }

    return;
  }
#endif

  // Find bounding box
  int minY = yPoints[0], maxY = yPoints[0];
  for (int i = 1; i < numPoints; i++) {
    if (yPoints[i] < minY) minY = yPoints[i];
    if (yPoints[i] > maxY) maxY = yPoints[i];
  }

  // Clip to screen
  if (minY < 0) minY = 0;
  if (maxY >= getScreenHeight()) maxY = getScreenHeight() - 1;

  // Allocate node buffer for scanline algorithm
  auto nodeX = makeUniqueNoThrow<int[]>(numPoints);
  if (!nodeX) {
    LOG_ERR("GFX", "!! Failed to allocate polygon node buffer");
    return;
  }

  // Scanline fill algorithm
  for (int scanY = minY; scanY <= maxY; scanY++) {
    int nodes = 0;

    // Find all intersection points with edges
    int j = numPoints - 1;
    for (int i = 0; i < numPoints; i++) {
      if ((yPoints[i] < scanY && yPoints[j] >= scanY) || (yPoints[j] < scanY && yPoints[i] >= scanY)) {
        // Calculate X intersection using fixed-point to avoid float
        int dy = yPoints[j] - yPoints[i];
        if (dy != 0) {
          nodeX[nodes++] = xPoints[i] + (scanY - yPoints[i]) * (xPoints[j] - xPoints[i]) / dy;
        }
      }
      j = i;
    }

    // Sort nodes by X
    std::sort(nodeX.get(), nodeX.get() + nodes);

    // Fill between pairs of nodes
    for (int i = 0; i < nodes - 1; i += 2) {
      int startX = nodeX[i];
      int endX = nodeX[i + 1];

      // Clip to screen
      if (startX < 0) startX = 0;
      if (endX >= getScreenWidth()) endX = getScreenWidth() - 1;

      // Draw horizontal line
      for (int x = startX; x <= endX; x++) {
        drawPixel(x, scanY, state);
      }
    }
  }
}

// For performance measurement (using static to allow "const" methods)
static unsigned long start_ms = 0;

void GfxRenderer::clearScreen(const uint8_t color) const {
  start_ms = millis();
  if (!_stripActive) markAllDirty();  // a strip clear touches only its scratch
  if (_stripActive) {
    // Clear only the active band's scratch, not the shared framebuffer.
    memset(_stripBuf, color, static_cast<size_t>(panelWidthBytes) * _stripRows);
#if GFX_GRAY_PAIR
    if (_grayPairMsb) memset(_grayPairMsb, color, static_cast<size_t>(panelWidthBytes) * _stripRows);
#endif
    return;
  }
  display.clearScreen(color);
}

void GfxRenderer::beginStripTarget(uint8_t* scratch, int stripY0, int stripRows) const {
  // Band is caller-guaranteed in-bounds (the reader's grayscale loop computes
  // it); assert catches future misuse in debug before it mis-renders or wraps
  // the downstream uint16_t cast in writeGrayscalePlaneStrip.
  assert(scratch != nullptr && stripRows > 0 && stripY0 >= 0 && stripY0 <= static_cast<int>(panelHeight) - stripRows);
  _stripBuf = scratch;
  _stripY0 = stripY0;
  _stripRows = stripRows;
  _stripActive = true;
}

#if GFX_GRAY_PAIR
void GfxRenderer::beginGrayPairTarget(uint8_t* lsb, uint8_t* msb, const int rows) const {
  assert(msb != nullptr && msb != lsb && renderMode == GRAYSCALE_LSB);
  beginStripTarget(lsb, 0, rows);
  _grayPairMsb = msb;
}
#endif

void GfxRenderer::endStripTarget() const {
#if GFX_GRAY_PAIR
  _grayPairMsb = nullptr;
#endif
  _stripActive = false;
  _stripBuf = nullptr;
  _stripY0 = 0;
  _stripRows = 0;
}

#if CROSSPOINT_RENDER_SCALE > 1
// Logical bbox -> device bbox (inclusive corners), then the device test below.
bool GfxRenderer::glyphIntersectsStrip(int x0, int y0, int x1, int y1) const {
  const int S = cp::renderScale();
  return glyphIntersectsStripDevice(x0 * S, y0 * S, x1 * S + S - 1, y1 * S + S - 1);
}

bool GfxRenderer::glyphIntersectsStripDevice(int x0, int y0, int x1, int y1) const {
#else
bool GfxRenderer::glyphIntersectsStrip(int x0, int y0, int x1, int y1) const {
#endif
  if (!_stripActive) {
    return true;
  }
  // Rotate the two opposite bbox corners to physical coords. For 90-degree
  // orientations the physical bbox stays axis-aligned, so min/max of the two
  // rotated corners' Y bounds the glyph's physical y-extent.
  int ax, ay, bx, by;
  rotateCoordinates(orientation, x0, y0, &ax, &ay, panelWidth, panelHeight);
  rotateCoordinates(orientation, x1, y1, &bx, &by, panelWidth, panelHeight);
  const int minY = ay < by ? ay : by;
  const int maxY = ay > by ? ay : by;
  return !(maxY < _stripY0 || minY >= _stripY0 + _stripRows);
}

void GfxRenderer::invertScreen() const {
  if (_textOnly) return;
  markAllDirty();
  for (uint32_t i = 0; i < frameBufferSize; i++) {
    frameBuffer[i] = ~frameBuffer[i];
  }
}

void GfxRenderer::displayBuffer(const HalDisplay::RefreshMode refreshMode) const {
  auto elapsed = millis() - start_ms;
  LOG_DBG("GFX", "Time = %lu ms from clearScreen to displayBuffer", elapsed);

  // A small change gets a windowed refresh. The waveform runs over the gates
  // inside the window, so the cost is proportional to the rows that actually
  // changed -- which is where the reader's latency goes (the note editor's
  // typing floor is 350 ms debounce + ~570 ms whole-panel refresh, and the
  // refresh is 62% of it; docs/ble-editor-spike.md:88).
  //
  // FAST_REFRESH ONLY. HALF and FULL are deliberate whole-panel cleanups --
  // that is what a caller is asking for when it picks one -- and windowing them
  // would quietly defeat the de-ghosting they exist to do.
  //
  // The driver decides the rest: it falls back to a whole-panel refresh when it
  // has no previous frame to diff against, or when the band is more than two
  // thirds of the panel. So this is an offer, not an instruction, and a panel
  // with no windowed path (supportsWindowedRefresh() false) never sees it.
  const int panelArea = static_cast<int>(panelWidth) * static_cast<int>(panelHeight);
  if (refreshMode == HalDisplay::FAST_REFRESH && !_dirtyAll && !_stripActive && _dirtyBottom >= _dirtyTop &&
      _dirtyRight >= _dirtyLeft && display.supportsWindowedRefresh()) {
    // Widen the window to every tile whose content actually changed: the
    // hashes see writes the dirty rect may not (a writer that forgot to mark),
    // so the window can only grow toward the truth. Untrusted baseline (a gray
    // pass, a polarity change): no widening, the dirty rect stands alone.
    const bool baselineTrusted = _tileHashValid && !_grayShownSinceHash && _tileHashInverted == display.isInverted();
    int minTx, minTy, maxTx, maxTy;
    const int changedTiles = rehashTiles(minTx, minTy, maxTx, maxTy);
    if (baselineTrusted && changedTiles > 0) {
      _dirtyLeft = std::min(_dirtyLeft, minTx * TILE_W_BYTES * 8);
      _dirtyTop = std::min(_dirtyTop, minTy * TILE_H);
      _dirtyRight = std::max(_dirtyRight, std::min(static_cast<int>(panelWidth), (maxTx + 1) * TILE_W_BYTES * 8) - 1);
      _dirtyBottom = std::max(_dirtyBottom, std::min(static_cast<int>(panelHeight), (maxTy + 1) * TILE_H) - 1);
    }
    const int w = _dirtyRight - _dirtyLeft + 1;
    const int h = _dirtyBottom - _dirtyTop + 1;
    // Area, not either edge on its own. In Portrait a line of text is narrow in
    // physical X and full height in physical Y, so a height test alone would
    // reject exactly the case this exists for.
    if (w * h * 3 <= panelArea * 2) {
      display.displayWindow(static_cast<uint16_t>(_dirtyLeft), static_cast<uint16_t>(_dirtyTop),
                            static_cast<uint16_t>(w), static_cast<uint16_t>(h), fadingFix);
      // The tiles were rehashed above, so they follow what this window put on
      // the glass (a popup, a typed line) -- or the next whole-screen redraw
      // would diff against the frame from BEFORE it (adversarial review
      // 2026-11-07, finding 1). Partial: gray outside the window is still
      // there, so the gray flag is left as it was.
      noteFramePresented(/*wholeFrame=*/false);
      resetDirty();
      return;
    }
  }

  // Whole-screen redraw (clearScreen marked everything dirty): diff the tiles
  // against what the glass shows. See _tileHash in GfxRenderer.h.
  if (refreshMode == HalDisplay::FAST_REFRESH && _dirtyAll && !_stripActive && frameBuffer &&
      display.supportsWindowedRefresh()) {
    const bool baselineTrusted = _tileHashValid && !_grayShownSinceHash && _tileHashInverted == display.isInverted();
    int minTx, minTy, maxTx, maxTy;
    const int changed = rehashTiles(minTx, minTy, maxTx, maxTy);
    if (baselineTrusted && changed == 0) {
      LOG_DBG("GFX", "Present skipped: frame identical to the glass");
      resetDirty();
      return;
    }
    if (baselineTrusted && changed > 0) {
      const int x = minTx * TILE_W_BYTES * 8;
      const int y = minTy * TILE_H;
      const int w = std::min(static_cast<int>(panelWidth), (maxTx + 1) * TILE_W_BYTES * 8) - x;
      const int h = std::min(static_cast<int>(panelHeight), (maxTy + 1) * TILE_H) - y;
      if (w > 0 && h > 0 && w * h * 3 <= panelArea * 2) {
        LOG_DBG("GFX", "Present windowed to %d changed tiles: %d,%d %dx%d", changed, x, y, w, h);
        display.displayWindow(static_cast<uint16_t>(x), static_cast<uint16_t>(y), static_cast<uint16_t>(w),
                              static_cast<uint16_t>(h), fadingFix);
        noteFramePresented(/*wholeFrame=*/false);  // trusted baseline: no gray was showing
        resetDirty();
        return;
      }
    }
    display.displayBuffer(refreshMode, fadingFix);
    noteFramePresented();  // hashes already describe this frame
    resetDirty();
    return;
  }

  display.displayBuffer(refreshMode, fadingFix);
  int a, b, c, d;
  rehashTiles(a, b, c, d);
  noteFramePresented();
  resetDirty();
}

int GfxRenderer::rehashTiles(int& minTx, int& minTy, int& maxTx, int& maxTy) const {
  minTx = minTy = INT32_MAX;
  maxTx = maxTy = -1;
  const int tilesX = (panelWidthBytes + TILE_W_BYTES - 1) / TILE_W_BYTES;
  const int tilesY = (panelHeight + TILE_H - 1) / TILE_H;
  if (!frameBuffer || tilesX * tilesY > MAX_TILES) {
    _tileHashValid = false;
    return -1;
  }
  int changed = 0;
  for (int ty = 0; ty < tilesY; ++ty) {
    const int rowEnd = std::min(static_cast<int>(panelHeight), (ty + 1) * TILE_H);
    for (int tx = 0; tx < tilesX; ++tx) {
      const int colStart = tx * TILE_W_BYTES;
      const int colBytes = std::min(TILE_W_BYTES, static_cast<int>(panelWidthBytes) - colStart);
      uint32_t h = 2166136261u;  // FNV-1a
      for (int row = ty * TILE_H; row < rowEnd; ++row) {
        const uint8_t* p = frameBuffer + static_cast<size_t>(row) * panelWidthBytes + colStart;
        for (int i = 0; i < colBytes; ++i) h = (h ^ p[i]) * 16777619u;
      }
      uint32_t& slot = _tileHash[ty * tilesX + tx];
      if (slot != h) {
        slot = h;
        ++changed;
        minTx = std::min(minTx, tx);
        maxTx = std::max(maxTx, tx);
        minTy = std::min(minTy, ty);
        maxTy = std::max(maxTy, ty);
      }
    }
  }
  return changed;
}

void GfxRenderer::noteFramePresented(const bool wholeFrame) const {
  _tileHashValid = true;
  _tileHashInverted = display.isInverted();
  if (wholeFrame) _grayShownSinceHash = false;
}

uint32_t GfxRenderer::frameHash() const {
  if (!frameBuffer) return 0;
  uint32_t h = 2166136261u;  // FNV-1a
  for (size_t i = 0; i < frameBufferSize; ++i) h = (h ^ frameBuffer[i]) * 16777619u;
  return h;
}

void GfxRenderer::displayBufferAsync(const HalDisplay::RefreshMode refreshMode) const {
  // The async path has no turn-off-screen hook, which the sunlight fading fix
  // relies on; keep those users on the blocking path.
  if (fadingFix) {
    display.displayBuffer(refreshMode, fadingFix);
    int a, b, c, d;
    rehashTiles(a, b, c, d);
    noteFramePresented();
    return;
  }
  // Hashed BEFORE the call: the async present leaves the framebuffer flipped
  // to panel polarity until waitRefreshComplete() in dark mode
  // (HalDisplay::displayBufferAsync), and hashing it then recorded the flipped
  // frame (P0/P1 sweep 2026-11-07, sub-threshold).
  int a, b, c, d;
  rehashTiles(a, b, c, d);
  display.displayBufferAsync(refreshMode);
  noteFramePresented();
}

void GfxRenderer::waitRefreshComplete() const { display.waitRefreshComplete(); }

bool GfxRenderer::supportsAsyncRefresh() const { return !fadingFix && display.supportsAsyncRefresh(); }

bool GfxRenderer::isDisplayInverted() const { return display.isInverted(); }

size_t GfxRenderer::readFramebufferRegion(int x, int y, int w, int h, uint8_t* dst, size_t dstCapacity) const {
  if (dst == nullptr || w <= 0 || h <= 0) return 0;

  const AlignedMemRect mem = screenRectToAlignedMemRect(orientation, x, y, w, h, panelWidth, panelHeight);
  if (!mem.valid) return 0;

  const size_t rowBytes = mem.w / 8;  // exact: mem.w is a multiple of 8
  const size_t needed = rowBytes * mem.h;
  if (needed > dstCapacity) return 0;

  for (uint16_t row = 0; row < mem.h; ++row) {
    const uint8_t* srcRow = frameBuffer + (static_cast<uint32_t>(mem.y + row) * panelWidthBytes) + (mem.x / 8);
    uint8_t* dstRow = dst + (static_cast<size_t>(row) * rowBytes);
    memcpy(dstRow, srcRow, rowBytes);
  }
  return needed;
}

void GfxRenderer::writeFramebufferRegion(int x, int y, int w, int h, const uint8_t* src) {
  if (_textOnly) return;
  if (src == nullptr || w <= 0 || h <= 0) return;

  const AlignedMemRect mem = screenRectToAlignedMemRect(orientation, x, y, w, h, panelWidth, panelHeight);
  if (!mem.valid) return;

  const size_t rowBytes = mem.w / 8;  // exact: mem.w is a multiple of 8
  markDirtyRect(mem.x, mem.y, mem.x + mem.w - 1, mem.y + mem.h - 1);

  for (uint16_t row = 0; row < mem.h; ++row) {
    const uint8_t* srcRow = src + (static_cast<size_t>(row) * rowBytes);
    uint8_t* dstRow = frameBuffer + (static_cast<uint32_t>(mem.y + row) * panelWidthBytes) + (mem.x / 8);
    memcpy(dstRow, srcRow, rowBytes);
  }
}

std::string GfxRenderer::truncatedText(const int fontId, const char* text, const int maxWidth,
                                       const EpdFontFamily::Style style) const {
  if (!text || maxWidth <= 0) return "";

  std::string item = text;
  // U+2026 HORIZONTAL ELLIPSIS (UTF-8: 0xE2 0x80 0xA6)
  const char* ellipsis = "\xe2\x80\xa6";
  int textWidth = getTextWidth(fontId, item.c_str(), style);
  if (textWidth <= maxWidth) {
    // Text fits, return as is
    return item;
  }

  size_t charCount = 0;
  for (const unsigned char c : item) {
    if ((c & 0xC0) != 0x80) ++charCount;
  }

  std::string candidate;
  candidate.reserve(item.size() + 3);
  const auto setCandidate = [&](const size_t characterCount) {
    size_t end = 0;
    for (size_t count = 0; end < item.size() && count < characterCount; ++count) {
      ++end;
      while (end < item.size() && (static_cast<unsigned char>(item[end]) & 0xC0) == 0x80) ++end;
    }
    candidate.assign(item.data(), end);
    candidate += ellipsis;
  };

  // Binary search avoids repeatedly measuring nearly the entire long title.
  size_t low = 0;
  size_t high = charCount;
  while (low < high) {
    const size_t mid = low + (high - low + 1) / 2;
    setCandidate(mid);
    if (getTextWidth(fontId, candidate.c_str(), style) < maxWidth) {
      low = mid;
    } else {
      high = mid - 1;
    }
  }

  setCandidate(low);
  return candidate;
}

std::vector<std::string> GfxRenderer::wrappedText(const int fontId, const char* text, const int maxWidth,
                                                  const int maxLines, const EpdFontFamily::Style style) const {
  std::vector<std::string> lines;

  if (!text || maxWidth <= 0 || maxLines <= 0) return lines;

  std::string remaining = text;
  std::string currentLine;

  while (!remaining.empty()) {
    if (static_cast<int>(lines.size()) == maxLines - 1) {
      // Last available line: combine any word already started on this line with
      // the rest of the text, then let truncatedText fit it with an ellipsis.
      std::string lastContent = currentLine.empty() ? remaining : currentLine + " " + remaining;
      lines.push_back(truncatedText(fontId, lastContent.c_str(), maxWidth, style));
      return lines;
    }

    // Find next word
    size_t spacePos = remaining.find(' ');
    std::string word;

    if (spacePos == std::string::npos) {
      word = remaining;
      remaining.clear();
    } else {
      word = remaining.substr(0, spacePos);
      remaining.erase(0, spacePos + 1);
    }

    std::string testLine = currentLine.empty() ? word : currentLine + " " + word;

    if (getTextWidth(fontId, testLine.c_str(), style) <= maxWidth) {
      currentLine = testLine;
    } else {
      if (!currentLine.empty()) {
        lines.push_back(currentLine);
        // If the carried-over word itself exceeds maxWidth, truncate it and
        // push it as a complete line immediately — storing it in currentLine
        // would allow a subsequent short word to be appended after the ellipsis.
        if (getTextWidth(fontId, word.c_str(), style) > maxWidth) {
          lines.push_back(truncatedText(fontId, word.c_str(), maxWidth, style));
          currentLine.clear();
          if (static_cast<int>(lines.size()) >= maxLines) return lines;
        } else {
          currentLine = word;
        }
      } else {
        // Single word wider than maxWidth: truncate and stop to avoid complicated
        // splitting rules (different between languages). Results in an aesthetically
        // pleasing end.
        lines.push_back(truncatedText(fontId, word.c_str(), maxWidth, style));
        return lines;
      }
    }
  }

  if (!currentLine.empty() && static_cast<int>(lines.size()) < maxLines) {
    lines.push_back(currentLine);
  }

  return lines;
}

// Note: Internal driver treats screen in command orientation; this library exposes a logical orientation
// The /RENDER_SCALE is what pins layout to the real panel: panelWidth/Height are
// FRAMEBUFFER dimensions, which the simulator inflates, but every caller of
// these two lays out against the logical panel and must keep seeing 480x800 /
// 528x792. Divide here and nothing above the pixel-write layer can notice.
int GfxRenderer::getScreenWidth() const {
  switch (orientation) {
    case Portrait:
    case PortraitInverted:
      // 480px wide in portrait logical coordinates
      return panelHeight / cp::renderScale();
    case LandscapeClockwise:
    case LandscapeCounterClockwise:
      // 800px wide in landscape logical coordinates
      return panelWidth / cp::renderScale();
  }
  return panelHeight / cp::renderScale();
}

int GfxRenderer::getScreenHeight() const {
  switch (orientation) {
    case Portrait:
    case PortraitInverted:
      // 800px tall in portrait logical coordinates
      return panelWidth / cp::renderScale();
    case LandscapeClockwise:
    case LandscapeCounterClockwise:
      // 480px tall in landscape logical coordinates
      return panelHeight / cp::renderScale();
  }
  return panelWidth / cp::renderScale();
}

void GfxRenderer::tapToLogical(float nx, float ny, int& outX, int& outY) const {
  int phyX = static_cast<int>(nx * panelWidth);
  int phyY = static_cast<int>(ny * panelHeight);
  if (phyX < 0) phyX = 0;
  if (phyX > panelWidth - 1) phyX = panelWidth - 1;
  if (phyY < 0) phyY = 0;
  if (phyY > panelHeight - 1) phyY = panelHeight - 1;

  switch (orientation) {
    case Portrait:
      outX = panelHeight - 1 - phyY;
      outY = phyX;
      break;
    case PortraitInverted:
      outX = phyY;
      outY = panelWidth - 1 - phyX;
      break;
    case LandscapeClockwise:
      outX = panelWidth - 1 - phyX;
      outY = panelHeight - 1 - phyY;
      break;
    case LandscapeCounterClockwise:
    default:
      outX = phyX;
      outY = phyY;
      break;
  }
  // The inverse rotate lands in DEVICE pixels; callers want logical ones.
  outX /= cp::renderScale();
  outY /= cp::renderScale();
}

// Translate a logical rect through rotateCoordinates and take the bounding
// box of its four corners on the physical panel. Output coords are inclusive
// and clamped. Returns false if the rect ends up fully off-panel.
static bool logicalRectToPhysicalBounds(GfxRenderer::Orientation orientation, int lx, int ly, int lw, int lh,
                                        uint16_t panelWidth, uint16_t panelHeight, int* outX0, int* outY0, int* outX1,
                                        int* outY1) {
  if (lw <= 0 || lh <= 0) return false;
  // Corners in DEVICE pixels: rotateCoordinates is parameterised by the
  // framebuffer dims, which are RENDER_SCALE x the logical panel.
  const int S = cp::renderScale();
  lx *= S;
  ly *= S;
  lw *= S;
  lh *= S;
  int minX = INT32_MAX;
  int minY = INT32_MAX;
  int maxX = INT32_MIN;
  int maxY = INT32_MIN;
  const int corners[4][2] = {{lx, ly}, {lx + lw - 1, ly}, {lx, ly + lh - 1}, {lx + lw - 1, ly + lh - 1}};
  for (auto& c : corners) {
    int phyX;
    int phyY;
    rotateCoordinates(orientation, c[0], c[1], &phyX, &phyY, panelWidth, panelHeight);
    if (phyX < minX) minX = phyX;
    if (phyY < minY) minY = phyY;
    if (phyX > maxX) maxX = phyX;
    if (phyY > maxY) maxY = phyY;
  }
  if (minX < 0) minX = 0;
  if (minY < 0) minY = 0;
  if (maxX >= panelWidth) maxX = panelWidth - 1;
  if (maxY >= panelHeight) maxY = panelHeight - 1;
  if (minX > maxX || minY > maxY) return false;
  *outX0 = minX;
  *outY0 = minY;
  *outX1 = maxX;
  *outY1 = maxY;
  return true;
}

size_t GfxRenderer::getRegionByteSize(int lx, int ly, int lw, int lh) const {
  int x0, y0, x1, y1;
  if (!logicalRectToPhysicalBounds(orientation, lx, ly, lw, lh, panelWidth, panelHeight, &x0, &y0, &x1, &y1)) {
    return 0;
  }
  // x bounds are in pixels; widen to byte boundaries on either side so per-row
  // memcpy stays byte-aligned even when the logical rect doesn't.
  const int byteX0 = x0 / 8;
  const int byteX1 = x1 / 8;
  const int bytesPerRow = byteX1 - byteX0 + 1;
  const int rowCount = y1 - y0 + 1;
  return static_cast<size_t>(bytesPerRow) * static_cast<size_t>(rowCount);
}

bool GfxRenderer::copyRegionToBuffer(int lx, int ly, int lw, int lh, uint8_t* buf, size_t bufSize) const {
  int x0, y0, x1, y1;
  if (!logicalRectToPhysicalBounds(orientation, lx, ly, lw, lh, panelWidth, panelHeight, &x0, &y0, &x1, &y1)) {
    return false;
  }
  const int byteX0 = x0 / 8;
  const int byteX1 = x1 / 8;
  const int bytesPerRow = byteX1 - byteX0 + 1;
  const int rowCount = y1 - y0 + 1;
  const size_t needed = static_cast<size_t>(bytesPerRow) * static_cast<size_t>(rowCount);
  if (bufSize < needed || !frameBuffer || !buf) return false;
  for (int row = 0; row < rowCount; row++) {
    const uint8_t* src = frameBuffer + (y0 + row) * panelWidthBytes + byteX0;
    memcpy(buf + row * bytesPerRow, src, bytesPerRow);
  }
  return true;
}

bool GfxRenderer::copyBufferToRegion(int lx, int ly, int lw, int lh, const uint8_t* buf, size_t bufSize) const {
  int x0, y0, x1, y1;
  if (!logicalRectToPhysicalBounds(orientation, lx, ly, lw, lh, panelWidth, panelHeight, &x0, &y0, &x1, &y1)) {
    return false;
  }
  const int byteX0 = x0 / 8;
  const int byteX1 = x1 / 8;
  const int bytesPerRow = byteX1 - byteX0 + 1;
  const int rowCount = y1 - y0 + 1;
  const size_t needed = static_cast<size_t>(bytesPerRow) * static_cast<size_t>(rowCount);
  if (bufSize < needed || !frameBuffer || !buf) return false;
  markDirtyRect(byteX0 * 8, y0, byteX1 * 8 + 7, y1);
  for (int row = 0; row < rowCount; row++) {
    uint8_t* dst = frameBuffer + (y0 + row) * panelWidthBytes + byteX0;
    memcpy(dst, buf + row * bytesPerRow, bytesPerRow);
  }
  return true;
}

int GfxRenderer::getSpaceWidth(const int fontId, const EpdFontFamily::Style style) const {
  // Advance table fast-path for SD card fonts during layout
  auto sdIt = sdCardFonts_.find(fontId);
  if (sdIt != sdCardFonts_.end() && sdIt->second->hasAdvanceTable()) {
    const uint8_t resolvedStyle = resolveSdCardStyle(*sdIt->second, style);
    return fp4::toPixel(getSdCardSpaceAdvance(*sdIt->second, resolvedStyle));
  }

  const auto fontIt = fontMap.find(fontId);
  if (fontIt == fontMap.end()) {
    LOG_ERR("GFX", "Font %d not found", fontId);
    return 0;
  }

  const auto spaceGlyph = fontIt->second.getGlyph(' ', style);
  return spaceGlyph ? fp4::toPixel(spaceGlyph->advanceX) : 0;  // snap 12.4 fixed-point to nearest pixel
}

int GfxRenderer::getSpaceAdvance(const int fontId, const uint32_t leftCp, const uint32_t rightCp,
                                 const EpdFontFamily::Style style) const {
  // Advance table fast-path for SD card fonts during layout. The flanking
  // kerns are applied here since 2026-08-22 via the measure-kern rows
  // (docs/punctuation-kerning-audit-2026-08-22.md §4 P0). For every shipped
  // font kern('.',' ') and kern(' ',X) are 0 — space is not a kern partner —
  // so this is parity with the built-in path, not a visible change.
  auto sdIt = sdCardFonts_.find(fontId);
  if (sdIt != sdCardFonts_.end() && sdIt->second->hasAdvanceTable()) {
    const uint8_t resolvedStyle = resolveSdCardStyle(*sdIt->second, style);
    const int32_t spaceFP = getSdCardSpaceAdvance(*sdIt->second, resolvedStyle);
    const int32_t kernFP = static_cast<int32_t>(sdIt->second->getMeasureKern(leftCp, ' ', resolvedStyle)) +
                           static_cast<int32_t>(sdIt->second->getMeasureKern(' ', rightCp, resolvedStyle));
    return fp4::toPixel(spaceFP + kernFP);
  }

  const auto fontIt = fontMap.find(fontId);
  if (fontIt == fontMap.end()) return 0;
  const auto& font = fontIt->second;
  const auto spaceGlyph = font.getGlyph(' ', style);
  const int32_t spaceAdvanceFP = spaceGlyph ? static_cast<int32_t>(spaceGlyph->advanceX) : 0;
  // Combine space advance + flanking kern into one fixed-point sum before snapping.
  // Snapping the combined value avoids the +/-1 px error from snapping each component separately.
  const int32_t kernFP = static_cast<int32_t>(font.getKerning(leftCp, ' ', style)) +
                         static_cast<int32_t>(font.getKerning(' ', rightCp, style));
  return fp4::toPixel(spaceAdvanceFP + kernFP);
}

uint8_t GfxRenderer::drawnBoxOf(const int fontId, const int tier, const EpdFontFamily::Style style, const uint32_t cp,
                                uint16_t& advanceX, int& left, int& width) const {
  using DB = SdCardFont::DrawnBox;
  const uint8_t key = static_cast<uint8_t>((style & 0x03) | (tier ? 0x04 : 0));
  for (int i = 0; i < drawnBoxCount_; i++) {
    const DrawnBoxEntry e = drawnBoxes_[i];
    if (e.fontId != fontId || e.codepoint != cp || e.key != key) continue;
    // Move to front: the least recently used entry is always the last one.
    for (int j = i; j > 0; j--) drawnBoxes_[j] = drawnBoxes_[j - 1];
    drawnBoxes_[0] = e;
    advanceX = e.advanceX;
    left = e.left;
    width = e.width;
    return e.state;
  }

  DB state = DB::Failed;
  uint16_t adv = 0;
  int l = 0, w = 0;
  // A face read from the card answers from its file; a face in memory decodes
  // the glyph it holds. A codepoint the face does not carry -- including one it
  // would draw as a fallback or notdef box -- is NotCarried.
  auto resident = [&](const EpdFontFamily& family) {
    EpdFontFamily::GlyphSource source = EpdFontFamily::GlyphSource::Direct;
    EpdGlyph scratch;
    uint32_t glyphIndex = 0;
    const EpdGlyph* g = family.getGlyph(cp, scratch, style, &source, &glyphIndex);
    const EpdFontData* data = family.getData(style);
    if (!g || !data || source == EpdFontFamily::GlyphSource::Fallback) {
      state = DB::NotCarried;
      return;
    }
    int first = 0, last = -1;
    if (!spacedsign::drawnColumns(getGlyphBitmap(data, g, glyphIndex), g->width, g->height, data->is2Bit, first,
                                  last)) {
      state = DB::Blank;
      return;
    }
    adv = g->advanceX;
    l = g->left + first;
    w = last - first + 1;
    state = DB::Drawn;
  };
  if (tier == 0) {
    const auto sdIt = sdCardFonts_.find(fontId);
    const auto fontIt = fontMap.find(fontId);
    if (sdIt != sdCardFonts_.end() && sdIt->second) {
      state = sdIt->second->getDrawnBox(cp, resolveSdCardStyle(*sdIt->second, style), &adv, &l, &w);
    } else if (fontIt != fontMap.end()) {
      resident(fontIt->second);
    }
  }
#if CROSSPOINT_RENDER_SCALE > 1
  else {
    const auto hiSd = hiResSdFonts_.find(fontId);
    const EpdFontFamily* hiFamily = getHiResFamily(fontId);
    if (hiSd != hiResSdFonts_.end() && hiSd->second) {
      state = hiSd->second->getDrawnBox(cp, resolveSdCardStyle(*hiSd->second, style), &adv, &l, &w);
    } else if (hiFamily) {
      resident(*hiFamily);
    } else {
      state = DB::NotCarried;  // no companion: drawText replicates the 1x glyph
    }
  }
#endif

  DrawnBoxEntry e = {};
  e.fontId = fontId;
  e.codepoint = cp;
  e.key = key;
  e.state = static_cast<uint8_t>(state);
  // Out-of-range boxes (none at reading sizes) are recorded as failures.
  if (state == DB::Drawn && (l < INT16_MIN || l > INT16_MAX || w < 1 || w > 255)) {
    e.state = static_cast<uint8_t>(DB::Failed);
  }
  if (e.state == static_cast<uint8_t>(DB::Drawn)) {
    e.advanceX = adv;
    e.left = static_cast<int16_t>(l);
    e.width = static_cast<uint8_t>(w);
  }
  const int n = drawnBoxCount_ < kDrawnBoxCache ? drawnBoxCount_ + 1 : kDrawnBoxCache;
  for (int j = n - 1; j > 0; j--) drawnBoxes_[j] = drawnBoxes_[j - 1];
  drawnBoxes_[0] = e;
  drawnBoxCount_ = n;
  advanceX = e.advanceX;
  left = e.left;
  width = e.width;
  return e.state;
}

int GfxRenderer::getSpacedSignGap(const int fontId, const uint32_t leftCp, const EpdFontFamily::Style leftStyle,
                                  const uint32_t rightCp, const EpdFontFamily::Style rightStyle,
                                  const EpdFontFamily::Style signStyle) const {
  using DB = SdCardFont::DrawnBox;
  const int scale = renderScale();
  // One glyph as drawn, in device pixels. The cursor steps on the logical grid
  // by the 1x advance, so the advance is the 1x one times the scale; the ink is
  // the hi-res companion's when it carries the glyph (drawText's own test), or
  // the 1x glyph replicated scale x scale when it does not.
  auto boxOf = [&](const uint32_t cp, const EpdFontFamily::Style style, spacedsign::GlyphBox& out) -> bool {
    uint16_t adv = 0;
    int left = 0, width = 0;
    if (drawnBoxOf(fontId, 0, style, cp, adv, left, width) != static_cast<uint8_t>(DB::Drawn)) return false;
    out.advancePx = fp4::toPixel(adv) * scale;
    out.leftPx = left * scale;
    out.widthPx = width * scale;
#if CROSSPOINT_RENDER_SCALE > 1
    if (scale > 1) {
      uint16_t hiAdv = 0;
      int hiLeft = 0, hiWidth = 0;
      const uint8_t hi = drawnBoxOf(fontId, 1, style, cp, hiAdv, hiLeft, hiWidth);
      if (hi == static_cast<uint8_t>(DB::Drawn)) {
        out.leftPx = hiLeft;
        out.widthPx = hiWidth;
      } else if (hi != static_cast<uint8_t>(DB::NotCarried)) {
        return false;
      }
    }
#endif
    return true;
  };
  spacedsign::GlyphBox left, right, figure;
  if (!boxOf(leftCp, leftStyle, left) || !boxOf(rightCp, rightStyle, right) ||
      !boxOf(spacedsign::kTargetFigure, signStyle, figure)) {
    return -1;
  }
  const int figureSpacePx = getSpaceAdvance(fontId, spacedsign::kTargetFigure, spacedsign::kTargetFigure, signStyle);
  const int target = spacedsign::targetWhitePx(figure, figureSpacePx * scale);
  return spacedsign::spaceForWhite(left, right, target, scale);
}

int GfxRenderer::getKerning(const int fontId, const uint32_t leftCp, const uint32_t rightCp,
                            const EpdFontFamily::Style style) const {
  // SD fast path (2026-08-22, audit P0 corollary): during layout the per-page
  // mini kern matrix behind EpdFont::getKerning is either absent or STALE from
  // a previously rendered page, so ParsedText's attached-token calls got
  // non-deterministic values. The measure-kern rows are deterministic and
  // carry the same cells.
  auto sdIt = sdCardFonts_.find(fontId);
  if (sdIt != sdCardFonts_.end() && sdIt->second->hasAdvanceTable()) {
    const uint8_t styleIdx = resolveSdCardStyle(*sdIt->second, style);
    return fp4::toPixel(sdIt->second->getMeasureKern(leftCp, rightCp, styleIdx));
  }
  const auto fontIt = fontMap.find(fontId);
  if (fontIt == fontMap.end()) return 0;
  const int kernFP = fontIt->second.getKerning(leftCp, rightCp, style);  // 4.4 fixed-point
  return fp4::toPixel(kernFP);                                           // snap 4.4 fixed-point to nearest pixel
}

int GfxRenderer::getTextAdvanceX(const int fontId, const char* text, EpdFontFamily::Style style) const {
  // Match the font drawText would use for CJK-bearing strings (see resolveTextFontId).
  const int resolvedFontId = resolveTextFontId(fontId, text, style);
  // Measure the exact codepoint stream drawText renders: bidi-reordered and
  // Arabic-shaped (contextual presentation forms, Lam-Alef collapse).
  // Measuring the raw logical text counts the Alef a ligature absorbs and
  // uses base-letter advances instead of presentation-form advances, so RTL
  // lines come out wider than they draw — uneven word gaps and a ragged
  // right margin.
  std::string visual;
  text = resolveVisualText(text, visual, BidiUtils::BidiBaseDir::AUTO);

  // Advance table fast-path for SD card fonts during layout.
  //
  // Kerning is applied here since 2026-08-22. It used to be skipped
  // ("consistent with previous metadataOnly behavior"), which was the
  // punctuation-kerning audit's P0: drawText kerns (:770) so a word ending
  // "r." measured wider than it drew and justified gaps absorbed the error.
  // The kern comes from SdCardFont::getMeasureKern — full-matrix rows loaded
  // beside the advance table, deterministic during layout and byte-identical
  // to the cells drawText's per-page mini matrix reads. The
  // differential-rounding walk mirrors the generic path and drawText exactly:
  // snap (previous advance + current kern) as one unit, sever the pair across
  // a hole (B-036), and skip combining/transparent marks the way drawText's
  // cursor does (zero advance). Ligature collapse is still NOT applied on this
  // path — no ligature ever touches punctuation (audit §3d) and the pairs are
  // not resident during layout; that pre-existing fi/fl measure/draw delta is
  // out of this fix's scope.
  auto sdIt = sdCardFonts_.find(resolvedFontId);
  if (sdIt != sdCardFonts_.end() && sdIt->second->hasAdvanceTable()) {
    const bool isSupSub = (style & (EpdFontFamily::SUP | EpdFontFamily::SUB)) != 0;
    const uint8_t styleIdx = resolveSdCardStyle(*sdIt->second, style);
    const auto fontIt = fontMap.find(resolvedFontId);
    if (fontIt == fontMap.end()) {
      LOG_ERR("GFX", "Font %d not found", resolvedFontId);
      return 0;
    }
    const auto& font = fontIt->second;
    int widthPx = 0;
    uint32_t prevCp = 0;
    int32_t prevAdvanceFP = 0;  // 12.4 fixed-point
    while (uint32_t cp = utf8NextCodepoint(reinterpret_cast<const uint8_t**>(&text))) {
      // RTL vowel marks and combining marks are zero-advance overlays in
      // drawText — no width, and they do not sever a kern pair.
      if (BidiUtils::isTransparentMark(cp) || utf8IsCombiningMark(cp)) {
        continue;
      }
      int32_t advFP = sdIt->second->getAdvance(cp, styleIdx);
      if (advFP == 0 || (syntheticGlyph::isSolid(cp) && !font.hasCodepoint(cp, style))) {
        EpdGlyph scratch;
        const EpdGlyph* glyph = font.getGlyphMetrics(cp, scratch, style);
        advFP = glyph ? glyph->advanceX : 0;
      }
      if (prevCp != 0) {
        const int8_t kernFP = advFP != 0 ? sdIt->second->getMeasureKern(prevCp, cp, styleIdx) : 0;  // B-036
        widthPx += fp4::toPixel(prevAdvanceFP + kernFP);
      }
      prevAdvanceFP = isSupSub ? (advFP + 1) / 2 : advFP;
      prevCp = advFP != 0 ? cp : 0;  // B-036: no kern across a hole
    }
    widthPx += fp4::toPixel(prevAdvanceFP);
    return widthPx;
  }

  const auto fontIt = fontMap.find(resolvedFontId);
  if (fontIt == fontMap.end()) {
    LOG_ERR("GFX", "Font %d not found", resolvedFontId);
    return 0;
  }

  uint32_t cp;
  uint32_t prevCp = 0;
  int widthPx = 0;
  int32_t prevAdvanceFP = 0;  // 12.4 fixed-point: prev glyph's advance + next kern for snap
  const auto& font = fontIt->second;
  while ((cp = utf8NextCodepoint(reinterpret_cast<const uint8_t**>(&text)))) {
    // RTL vowel marks (niqqud/harakat) are zero-advance overlays in drawText — no width.
    if (BidiUtils::isTransparentMark(cp)) {
      continue;
    }
    if (utf8IsCombiningMark(cp)) {
      continue;
    }
    cp = font.applyLigatures(cp, text, style);

    EpdGlyph scratch;
    const EpdGlyph* glyph = font.getGlyphMetrics(cp, scratch, style);

    // Differential rounding: snap (previous advance + current kern) together,
    // matching drawText so measurement and rendering agree exactly.
    if (prevCp != 0) {
      const int8_t kernFP = glyph ? font.getKerning(prevCp, cp, style) : 0;  // B-036
      widthPx += fp4::toPixel(prevAdvanceFP + kernFP);                       // snap 12.4 FP to nearest pixel
    }
    prevAdvanceFP = glyph ? glyph->advanceX : 0;
    if ((style & (EpdFontFamily::SUP | EpdFontFamily::SUB)) != 0) {
      prevAdvanceFP = (prevAdvanceFP + 1) / 2;
    }
    prevCp = glyph ? cp : 0;  // B-036: see drawText -- no kern across a hole
  }
  widthPx += fp4::toPixel(prevAdvanceFP);  // final glyph's advance
  return widthPx;
}

int GfxRenderer::getFontAscenderSize(const int fontId) const {
  const auto fontIt = fontMap.find(fontId);
  if (fontIt == fontMap.end()) {
    LOG_ERR("GFX", "Font %d not found", fontId);
    return 0;
  }

  return fontIt->second.getData(EpdFontFamily::REGULAR)->ascender;
}

bool GfxRenderer::getTextInkBounds(const int fontId, const char* text, int& inkTop, int& inkBottom,
                                   const EpdFontFamily::Style style) const {
  inkTop = 0;
  inkBottom = 0;
  if (text == nullptr || *text == '\0') return false;

  const int resolvedFontId = resolveTextFontId(fontId, text, style);
  const auto fontIt = fontMap.find(resolvedFontId);
  if (fontIt == fontMap.end()) return false;

  const int ascender = getFontAscenderSize(resolvedFontId);
  bool any = false;
  int top = 0;
  int bottom = 0;

  const auto* cursor = reinterpret_cast<const unsigned char*>(text);
  while (*cursor) {
    const uint32_t cp = utf8NextCodepoint(&cursor);
    if (cp == 0) break;
    EpdGlyph scratch;
    const EpdGlyph* g = fontIt->second.getGlyphMetrics(cp, scratch, style);
    // A blank (space) has no bitmap and must not drag the box to the baseline.
    if (g == nullptr || g->width == 0 || g->height == 0) continue;
    // drawText places a glyph's upper-left at (baseline - glyph.top), and the
    // baseline is `ascender` below the y it was handed — so measured from that
    // same y, this glyph's ink runs from (ascender - top) down by its height.
    const int glyphTop = ascender - g->top;
    const int glyphBottom = glyphTop + g->height;
    if (!any) {
      top = glyphTop;
      bottom = glyphBottom;
      any = true;
    } else {
      if (glyphTop < top) top = glyphTop;
      if (glyphBottom > bottom) bottom = glyphBottom;
    }
  }

  if (!any) return false;
  inkTop = top;
  inkBottom = bottom;
  return true;
}

int GfxRenderer::getCapInkTrim(const int fontId) const {
  // One-entry cache: the reader paints with one body font at a time and a font
  // change just recomputes. Font ids are computeFontId hashes of family+size,
  // so a hit can never be a different face. Render-task only, like the rest of
  // the text path, so two plain statics need no lock.
  static int cachedFontId = 0;  // 0 is never a registered font id
  static int cachedTrim = 0;
  if (fontId != cachedFontId) {
    int inkTop = 0, inkBottom = 0;
    // A font with no 'H' (or not yet resident) trims nothing rather than
    // guessing — and the failure is NOT cached, so a late-loading SD font gets
    // measured on the first call where it is actually present.
    if (!getTextInkBounds(fontId, "H", inkTop, inkBottom)) return 0;
    cachedTrim = inkTop;
    cachedFontId = fontId;
  }
  return cachedTrim;
}

int GfxRenderer::getFontDescenderSize(const int fontId) const {
  const auto fontIt = fontMap.find(fontId);
  if (fontIt == fontMap.end()) {
    LOG_ERR("GFX", "Font %d not found", fontId);
    return 0;
  }

  // Stored negative (distance BELOW the baseline); callers want a depth.
  const int descender = fontIt->second.getData(EpdFontFamily::REGULAR)->descender;
  return descender < 0 ? -descender : descender;
}

int GfxRenderer::getLineHeight(const int fontId) const {
  const auto fontIt = fontMap.find(fontId);
  if (fontIt == fontMap.end()) {
    LOG_ERR("GFX", "Font %d not found", fontId);
    return 0;
  }

  return fontIt->second.getData(EpdFontFamily::REGULAR)->advanceY;
}

int GfxRenderer::getLineHeight(const int fontId, const float compression) const {
  // A reading face's line pitch is its point size (at FONT_RASTER_DPI) times the spacing, not its
  // advanceY (upstream 072b6fc74): every family spaces alike at one size and one setting. A face
  // with no point size (UI, editor) keeps advanceY times the factor.
  const auto fontIt = fontMap.find(fontId);
  if (fontIt == fontMap.end()) {
    LOG_ERR("GFX", "Font %d not found", fontId);
    return 0;
  }
  const float sizePx = fontIt->second.getSizeInPixels();
  if (sizePx > 0.0f) return static_cast<int>(sizePx * compression + 0.5f);
  return static_cast<int>(getLineHeight(fontId) * compression + 0.5f);
}

int GfxRenderer::getTextHeight(const int fontId) const {
  const auto fontIt = fontMap.find(fontId);
  if (fontIt == fontMap.end()) {
    LOG_ERR("GFX", "Font %d not found", fontId);
    return 0;
  }
  return fontIt->second.getData(EpdFontFamily::REGULAR)->ascender;
}

void GfxRenderer::drawTextRotated90CW(const int fontId, const int x, const int y, const char* text, const bool black,
                                      const EpdFontFamily::Style style) const {
  // Cannot draw a NULL / empty string
  if (text == nullptr || *text == '\0') {
    return;
  }

  // Route CJK-bearing strings to the fallback font (see resolveTextFontId).
  const int resolvedFontId = resolveTextFontId(fontId, text, style);
  // A scan pass draws nothing, exactly as drawText's does: it only records the
  // text for the prewarm. Without this, the idle prewarm of the NEXT page
  // painted its rotated table text into the framebuffer of the page on screen,
  // where the next windowed present could put it on the glass (fork survey
  // 2026-11-07, via Xerif 26d66ca2f9).
  if (fontCacheManager_ && fontCacheManager_->isScanning()) {
    fontCacheManager_->recordText(text, resolvedFontId, style);
    return;
  }
  // Redirected to the SD fallback: batch-load the string's glyphs so the draw
  // loop below doesn't fault them in one SD read at a time (#2725).
  if (resolvedFontId != fontId) {
    ensureSdGlyphsResident(resolvedFontId, text, style, false);
  }
  const auto fontIt = fontMap.find(resolvedFontId);
  if (fontIt == fontMap.end()) {
    LOG_ERR("GFX", "Font %d not found", resolvedFontId);
    return;
  }

  const auto& font = fontIt->second;

#if CROSSPOINT_RENDER_SCALE > 1
  // Hi-res glyph blit, same contract as drawText(): `font` stays the ONLY
  // source of metrics, so the cursor walk below is untouched and every glyph
  // lands on exactly the logical pixel it would at scale 1. The companion face
  // only supplies a denser bitmap, drawn on the device grid at
  // (logical * RENDER_SCALE). No companion registered => the 1x glyph
  // replicated, i.e. today's output. Without this the rotated side-button
  // hints were the one piece of chrome text left pixel-doubled at 2x.
  const EpdFontFamily* hiRes = getHiResFamily(resolvedFontId);
#endif

  int lastBaseY = y;
  int lastBaseLeft = 0;
  int lastBaseWidth = 0;
  int lastBaseTop = 0;
  int32_t prevAdvanceFP = 0;  // 12.4 fixed-point: prev glyph's advance + next kern for snap

  uint32_t cp;
  uint32_t prevCp = 0;
  while ((cp = utf8NextCodepoint(reinterpret_cast<const uint8_t**>(&text)))) {
    // RTL vowel marks (Hebrew niqqud, Arabic harakat) ride the combining-mark
    // path: zero-advance overlays on the preceding base glyph (applyBidiVisual
    // emits base-then-marks per UAX#9 L3). anchorFor pins position-sensitive
    // niqqud (dagesh, shin/sin dots, holam) to their spot on the base; other
    // marks stay centered, raised above the base or (kasra) at their
    // font-native position. Fonts without their glyphs — the built-ins — miss
    // the getGlyph lookup and skip them, as before.
    if (utf8IsCombiningMark(cp) || BidiUtils::isTransparentMark(cp)) {
      // getGlyph falls back to U+FFFD, which would be stamped over the base.
      if (!font.hasCodepoint(cp, style)) continue;
      const auto combiningGlyph = font.getGlyph(cp, style);
      if (!combiningGlyph) continue;
      const auto anchor = combiningMark::anchorFor(cp);
      const int raiseBy =
          combiningMark::raiseAboveBase(anchor, combiningGlyph->top, combiningGlyph->height, lastBaseTop);
      const int combiningX = x - raiseBy;
      const int combiningY = combiningMark::anchorOverRotated90CW(anchor, lastBaseY, lastBaseLeft, lastBaseWidth,
                                                                  combiningGlyph->left, combiningGlyph->width);
#if CROSSPOINT_RENDER_SCALE > 1
      if (hiRes && hiRes->getGlyph(cp, style)) {
        renderCharImpl<TextRotation::Rotated90CW, true>(*this, renderMode, *hiRes, cp, combiningX * renderScale(),
                                                        combiningY * renderScale(), black, style);
        continue;
      }
#endif
      renderCharImpl<TextRotation::Rotated90CW>(*this, renderMode, font, cp, combiningX, combiningY, black, style);
      continue;
    }

    cp = font.applyLigatures(cp, text, style);

    // Differential rounding: snap (previous advance + current kern) as one unit,
    // subtracting for the rotated coordinate direction.
    EpdGlyph scratch;
    uint32_t glyphIndex = 0;
    const EpdGlyph* glyph = font.getGlyphMetrics(cp, scratch, style, nullptr, &glyphIndex);
    const bool solidBlock = glyph && glyphIndex == GLYPH_INDEX_SOLID;  // drawn from the base face, see drawText

    if (prevCp != 0) {
      const int8_t kernFP = glyph ? font.getKerning(prevCp, cp, style) : 0;  // B-036
      lastBaseY -= fp4::toPixel(prevAdvanceFP + kernFP);                     // snap 12.4 FP to nearest pixel
    }

    lastBaseLeft = glyph ? glyph->left : 0;
    lastBaseWidth = glyph ? glyph->width : 0;
    lastBaseTop = glyph ? glyph->top : 0;
    prevAdvanceFP = glyph ? glyph->advanceX : 0;  // 12.4 fixed-point

#if CROSSPOINT_RENDER_SCALE > 1
    if (hiRes && !solidBlock && hiRes->getGlyph(cp, style)) {
      renderCharImpl<TextRotation::Rotated90CW, true>(*this, renderMode, *hiRes, cp, x * renderScale(),
                                                      lastBaseY * renderScale(), black, style);
      prevCp = glyph ? cp : 0;  // B-036
      continue;
    }
#endif
    renderCharImpl<TextRotation::Rotated90CW>(*this, renderMode, font, cp, x, lastBaseY, black, style);
    prevCp = glyph ? cp : 0;  // B-036
  }
}

// The 180-degree mirror of drawTextRotated90CW: the run DESCENDS the page and
// the glyphs are turned the other way, so the page reads when it is turned
// counter-clockwise -- the content turned CLOCKWISE, which is what the owner's
// "rotation is clockwise" names. Added for T-021, whose page it draws
// (lib/Epub/Epub/parsers/RotatedTablePlacement.h); the harness had been faking
// it by turning the whole framebuffer 180 degrees, which a page renderer cannot
// do.
void GfxRenderer::drawTextRotated90CCW(const int fontId, const int x, const int y, const char* text, const bool black,
                                       const EpdFontFamily::Style style) const {
  // Cannot draw a NULL / empty string
  if (text == nullptr || *text == '\0') {
    return;
  }

  // Route CJK-bearing strings to the fallback font (see resolveTextFontId).
  const int resolvedFontId = resolveTextFontId(fontId, text, style);
  // A scan pass draws nothing, exactly as drawText's does: it only records the
  // text for the prewarm. Without this, the idle prewarm of the NEXT page
  // painted its rotated table text into the framebuffer of the page on screen,
  // where the next windowed present could put it on the glass (fork survey
  // 2026-11-07, via Xerif 26d66ca2f9).
  if (fontCacheManager_ && fontCacheManager_->isScanning()) {
    fontCacheManager_->recordText(text, resolvedFontId, style);
    return;
  }
  // Redirected to the SD fallback: batch-load the string's glyphs so the draw
  // loop below doesn't fault them in one SD read at a time (#2725).
  if (resolvedFontId != fontId) {
    ensureSdGlyphsResident(resolvedFontId, text, style, false);
  }
  const auto fontIt = fontMap.find(resolvedFontId);
  if (fontIt == fontMap.end()) {
    LOG_ERR("GFX", "Font %d not found", resolvedFontId);
    return;
  }

  const auto& font = fontIt->second;

#if CROSSPOINT_RENDER_SCALE > 1
  // Hi-res glyph blit, same contract as drawText(): `font` stays the ONLY
  // source of metrics, so the cursor walk below is untouched and every glyph
  // lands on exactly the logical pixel it would at scale 1. The companion face
  // only supplies a denser bitmap, drawn on the device grid at
  // (logical * RENDER_SCALE). No companion registered => the 1x glyph
  // replicated, i.e. today's output. Without this the rotated side-button
  // hints were the one piece of chrome text left pixel-doubled at 2x.
  const EpdFontFamily* hiRes = getHiResFamily(resolvedFontId);
#endif

  int lastBaseY = y;
  int lastBaseLeft = 0;
  int lastBaseWidth = 0;
  int lastBaseTop = 0;
  int32_t prevAdvanceFP = 0;  // 12.4 fixed-point: prev glyph's advance + next kern for snap

  uint32_t cp;
  uint32_t prevCp = 0;
  while ((cp = utf8NextCodepoint(reinterpret_cast<const uint8_t**>(&text)))) {
    // RTL vowel marks (Hebrew niqqud, Arabic harakat) ride the combining-mark
    // path: zero-advance overlays on the preceding base glyph (applyBidiVisual
    // emits base-then-marks per UAX#9 L3). anchorFor pins position-sensitive
    // niqqud (dagesh, shin/sin dots, holam) to their spot on the base; other
    // marks stay centered, raised above the base or (kasra) at their
    // font-native position. Fonts without their glyphs — the built-ins — miss
    // the getGlyph lookup and skip them, as before.
    if (utf8IsCombiningMark(cp) || BidiUtils::isTransparentMark(cp)) {
      // getGlyph falls back to U+FFFD, which would be stamped over the base.
      if (!font.hasCodepoint(cp, style)) continue;
      const auto combiningGlyph = font.getGlyph(cp, style);
      if (!combiningGlyph) continue;
      const auto anchor = combiningMark::anchorFor(cp);
      const int raiseBy =
          combiningMark::raiseAboveBase(anchor, combiningGlyph->top, combiningGlyph->height, lastBaseTop);
      const int combiningX = x + raiseBy;
      // Marks reuse the CW anchor maths: the mark's offset from its base is the
      // same magnitude, and the base's own coordinates already carry the
      // direction, so no separate mirror is needed here.
      const int combiningY = combiningMark::anchorOverRotated90CW(anchor, lastBaseY, lastBaseLeft, lastBaseWidth,
                                                                  combiningGlyph->left, combiningGlyph->width);
#if CROSSPOINT_RENDER_SCALE > 1
      if (hiRes && hiRes->getGlyph(cp, style)) {
        renderCharImpl<TextRotation::Rotated90CCW, true>(*this, renderMode, *hiRes, cp, combiningX * renderScale(),
                                                         combiningY * renderScale(), black, style);
        continue;
      }
#endif
      renderCharImpl<TextRotation::Rotated90CCW>(*this, renderMode, font, cp, combiningX, combiningY, black, style);
      continue;
    }

    cp = font.applyLigatures(cp, text, style);

    EpdGlyph scratch;
    uint32_t glyphIndex = 0;
    const EpdGlyph* glyph = font.getGlyphMetrics(cp, scratch, style, nullptr, &glyphIndex);
    const bool solidBlock = glyph && glyphIndex == GLYPH_INDEX_SOLID;  // drawn from the base face, see drawText

    // Differential rounding, as in the CW twin -- ADDING here, because this
    // rotation runs the other way down the page.
    if (prevCp != 0) {
      const int8_t kernFP = glyph ? font.getKerning(prevCp, cp, style) : 0;  // B-036
      lastBaseY += fp4::toPixel(prevAdvanceFP + kernFP);                     // +: this run DESCENDS the page
    }

    lastBaseLeft = glyph ? glyph->left : 0;
    lastBaseWidth = glyph ? glyph->width : 0;
    lastBaseTop = glyph ? glyph->top : 0;
    prevAdvanceFP = glyph ? glyph->advanceX : 0;  // 12.4 fixed-point

#if CROSSPOINT_RENDER_SCALE > 1
    if (hiRes && !solidBlock && hiRes->getGlyph(cp, style)) {
      renderCharImpl<TextRotation::Rotated90CCW, true>(*this, renderMode, *hiRes, cp, x * renderScale(),
                                                       lastBaseY * renderScale(), black, style);
      prevCp = glyph ? cp : 0;  // B-036
      continue;
    }
#endif
    renderCharImpl<TextRotation::Rotated90CCW>(*this, renderMode, font, cp, x, lastBaseY, black, style);
    prevCp = glyph ? cp : 0;  // B-036
  }
}

uint8_t* GfxRenderer::getFrameBuffer() const { return frameBuffer; }

size_t GfxRenderer::getBufferSize() const { return frameBufferSize; }

// unused
// void GfxRenderer::grayscaleRevert() const { display.grayscaleRevert(); }

void GfxRenderer::displayGrayscaleBase(HalDisplay::RefreshMode fallback) const {
  display.displayGrayscaleBase(fallback, fadingFix);
  int a, b, c, d;
  rehashTiles(a, b, c, d);
  noteFramePresented();
}

void GfxRenderer::preconditionGrayscale() const { display.preconditionGrayscale(); }

void GfxRenderer::preconditionGrayscale(int x, int y, int w, int h) const {
  if (w <= 0 || h <= 0) return;
  // Rotate the logical rect's opposite corners to physical panel coords; the
  // physical bbox stays axis-aligned for all four orientations.
  const int S = cp::renderScale();
  int ax, ay, bx, by;
  rotateCoordinates(orientation, x * S, y * S, &ax, &ay, panelWidth, panelHeight);
  rotateCoordinates(orientation, (x + w) * S - 1, (y + h) * S - 1, &bx, &by, panelWidth, panelHeight);
  int x0 = ax < bx ? ax : bx, x1 = ax > bx ? ax : bx;
  int y0 = ay < by ? ay : by, y1 = ay > by ? ay : by;
  if (x0 < 0) x0 = 0;
  if (y0 < 0) y0 = 0;
  if (x1 >= panelWidth) x1 = panelWidth - 1;
  if (y1 >= panelHeight) y1 = panelHeight - 1;
  if (x1 < x0 || y1 < y0) return;
  display.preconditionGrayscale(static_cast<uint16_t>(x0), static_cast<uint16_t>(y0),
                                static_cast<uint16_t>(x1 - x0 + 1), static_cast<uint16_t>(y1 - y0 + 1));
}

void GfxRenderer::copyGrayscaleLsbBuffers() const { display.copyGrayscaleLsbBuffers(frameBuffer); }

void GfxRenderer::copyGrayscaleMsbBuffers() const { display.copyGrayscaleMsbBuffers(frameBuffer); }

void GfxRenderer::displayGrayBuffer() const {
  display.displayGrayBuffer(fadingFix);
  _grayShownSinceHash = true;  // the glass is no longer the plain BW frame the tiles describe
}

void GfxRenderer::writeGrayscalePlaneStrip(bool lsbPlane, const uint8_t* scratch, int yStart, int numRows) const {
  // Guard the uint16_t casts below: a negative would wrap to a huge length.
  assert(yStart >= 0 && numRows > 0 && yStart <= static_cast<int>(panelHeight) - numRows);
  display.writeGrayscalePlaneStrip(lsbPlane, scratch, static_cast<uint16_t>(yStart), static_cast<uint16_t>(numRows));
}

bool GfxRenderer::supportsStripGrayscale() const { return display.supportsStripGrayscale(); }

void GfxRenderer::freeBwBufferChunks() {
  for (auto& bwBufferChunk : bwBufferChunks) {
    if (bwBufferChunk) {
      free(bwBufferChunk);
      bwBufferChunk = nullptr;
    }
  }
}

/**
 * This should be called before grayscale buffers are populated.
 * A `restoreBwBuffer` call should always follow the grayscale render if this method was called.
 * Uses chunked allocation to avoid needing 48KB of contiguous memory.
 * Returns true if buffer was stored successfully, false if allocation failed.
 */
bool GfxRenderer::storeBwBuffer() {
  // Allocate and copy each chunk
  for (size_t i = 0; i < bwBufferChunks.size(); i++) {
    // Check if any chunks are already allocated
    if (bwBufferChunks[i]) {
      LOG_ERR("GFX", "!! BW buffer chunk %zu already stored - this is likely a bug, freeing chunk", i);
      free(bwBufferChunks[i]);
      bwBufferChunks[i] = nullptr;
    }

    const size_t offset = i * BW_BUFFER_CHUNK_SIZE;
    const size_t chunkSize = std::min(BW_BUFFER_CHUNK_SIZE, static_cast<size_t>(frameBufferSize - offset));
    bwBufferChunks[i] = static_cast<uint8_t*>(malloc(chunkSize));

    if (!bwBufferChunks[i]) {
      LOG_ERR("GFX", "!! Failed to allocate BW buffer chunk %zu (%zu bytes)", i, chunkSize);
      // Free previously allocated chunks
      freeBwBufferChunks();
      return false;
    }

    memcpy(bwBufferChunks[i], frameBuffer + offset, chunkSize);
  }

  LOG_DBG("GFX", "Stored BW buffer in %zu chunks (%zu bytes each)", bwBufferChunks.size(), BW_BUFFER_CHUNK_SIZE);
  return true;
}

/**
 * This can only be called if `storeBwBuffer` was called prior to the grayscale render.
 * It should be called to restore the BW buffer state after grayscale rendering is complete.
 * Uses chunked restoration to match chunked storage.
 */
void GfxRenderer::restoreBwBuffer() {
  // Check if all chunks are allocated
  bool missingChunks = false;
  for (const auto& bwBufferChunk : bwBufferChunks) {
    if (!bwBufferChunk) {
      missingChunks = true;
      break;
    }
  }

  if (missingChunks) {
    freeBwBufferChunks();
    return;
  }

  markAllDirty();
  for (size_t i = 0; i < bwBufferChunks.size(); i++) {
    const size_t offset = i * BW_BUFFER_CHUNK_SIZE;
    const size_t chunkSize = std::min(BW_BUFFER_CHUNK_SIZE, static_cast<size_t>(frameBufferSize - offset));
    memcpy(frameBuffer + offset, bwBufferChunks[i], chunkSize);
  }

  display.cleanupGrayscaleBuffers(frameBuffer);

  freeBwBufferChunks();
  LOG_DBG("GFX", "Restored and freed BW buffer chunks");
}

/**
 * Cleanup grayscale buffers using the current frame buffer.
 * Use this when BW buffer was re-rendered instead of stored/restored.
 */
void GfxRenderer::cleanupGrayscaleWithFrameBuffer() const {
  if (frameBuffer) {
    display.cleanupGrayscaleBuffers(frameBuffer);
  }
}

void GfxRenderer::getOrientedViewableTRBL(int* outTop, int* outRight, int* outBottom, int* outLeft) const {
  switch (orientation) {
    case Portrait:
      *outTop = VIEWABLE_MARGIN_TOP;
      *outRight = VIEWABLE_MARGIN_RIGHT;
      *outBottom = VIEWABLE_MARGIN_BOTTOM;
      *outLeft = VIEWABLE_MARGIN_LEFT;
      break;
    case LandscapeClockwise:
      *outTop = VIEWABLE_MARGIN_LEFT;
      *outRight = VIEWABLE_MARGIN_TOP;
      *outBottom = VIEWABLE_MARGIN_RIGHT;
      *outLeft = VIEWABLE_MARGIN_BOTTOM;
      break;
    case PortraitInverted:
      *outTop = VIEWABLE_MARGIN_BOTTOM;
      *outRight = VIEWABLE_MARGIN_LEFT;
      *outBottom = VIEWABLE_MARGIN_TOP;
      *outLeft = VIEWABLE_MARGIN_RIGHT;
      break;
    case LandscapeCounterClockwise:
      *outTop = VIEWABLE_MARGIN_RIGHT;
      *outRight = VIEWABLE_MARGIN_BOTTOM;
      *outBottom = VIEWABLE_MARGIN_LEFT;
      *outLeft = VIEWABLE_MARGIN_TOP;
      break;
  }
}
