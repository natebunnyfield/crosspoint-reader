// Pixel-identity gate for the packed built-in font tables (upstream 7e1476442).
//
// Built twice by build.sh: once against a BASELINE tree with its committed
// headers (GATE_NEW_API undefined), once against the PORTED tree with the
// headers share_builtin_tables.py writes (GATE_NEW_API defined). Both binaries
// walk every face in all.h the same way and print one line per measurement;
// the gate is `cmp` of the two reports. docs/font-tables-2026-12-04.md.
//
// Per face, at RENDER_SCALE 1 (every face, hi-res tiers included, drawn as a
// face of its own):
//   G lines  every codepoint in the face's intervals: the glyph record as the
//            renderer sees it (w h adv left top len off) and an FNV-1a hash of
//            its bitmap bytes as getGlyphBitmap returns them;
//   P lines  the whole repertoire laid out in wrapped lines, page by page,
//            drawn in BW, GRAYSCALE_LSB and GRAYSCALE_MSB, then BW again after
//            FontCacheManager::prewarmCache (the page-buffer bitmap path):
//            framebuffer hash and black-pixel count;
//   V lines  one page of variants: SUP (renderCharScaled), rotated CW and CCW,
//            the solid-block synthesis (U+2588, U+25A0) and a missing
//            codepoint (replacement / notdef box).
// At RENDER_SCALE 2 and 3, each 1x face that has a companion at that tier is
// registered with it (registerHiResBuiltinFont) and the P/V pages are drawn
// again: the device-space glyph path the simulator and iOS use.
#include <EpdFontFamily.h>
#include <FontCacheManager.h>
#include <FontDecompressor.h>
#include <GfxRenderer.h>
#include <Utf8.h>

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "HalDisplay.h"

struct GateFace {
  const char* name;
  const EpdFontData* data;
};
extern const GateFace kGateFaces[];
extern const int kGateFaceCount;

HalDisplay display;
GfxRenderer renderer(display);
FontDecompressor fontDecompressor;
FontCacheManager fontCacheManager(renderer.getFontMap(), renderer.getSdCardFonts()
#if CROSSPOINT_RENDER_SCALE > 1
                                                             ,
                                  renderer.getHiResSdCardFonts()
#endif
);

namespace {

uint64_t fnv(const uint8_t* p, size_t n, uint64_t h = 1469598103934665603ULL) {
  for (size_t i = 0; i < n; i++) {
    h ^= p[i];
    h *= 1099511628211ULL;
  }
  return h;
}

void appendUtf8(std::string& s, uint32_t cp) {
  if (cp < 0x80) {
    s += static_cast<char>(cp);
  } else if (cp < 0x800) {
    s += static_cast<char>(0xC0 | (cp >> 6));
    s += static_cast<char>(0x80 | (cp & 0x3F));
  } else if (cp < 0x10000) {
    s += static_cast<char>(0xE0 | (cp >> 12));
    s += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
    s += static_cast<char>(0x80 | (cp & 0x3F));
  } else {
    s += static_cast<char>(0xF0 | (cp >> 18));
    s += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
    s += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
    s += static_cast<char>(0x80 | (cp & 0x3F));
  }
}

struct FbStat {
  uint64_t hash;
  long ink;
};

// `ink` counts the pixels a pass changed from its clear color: black (0) bits
// on the BW pass's white page, set (1) bits on a gray plane, which the firmware
// draws on a 0x00-cleared buffer (GfxRenderer::GRAYSCALE_LSB/MSB).
FbStat fbStat(bool grayPlane = false) {
  const uint8_t* fb = renderer.getFrameBuffer();
  const size_t n = renderer.getBufferSize();
  long ink = 0;
  for (size_t i = 0; i < n; i++) ink += __builtin_popcount(static_cast<uint8_t>(grayPlane ? fb[i] : ~fb[i]));
  return {fnv(fb, n), ink};
}

long gGlyphs = 0, gPages = 0, gDraws = 0, gInk = 0;

// The glyph record and its bitmap, through the API each tree has.
void dumpGlyphs(FILE* out, const char* name, const EpdFont& font) {
  const EpdFontData* d = font.data;
  for (uint32_t k = 0; k < d->intervalCount; k++) {
    for (uint32_t cp = d->intervals[k].first; cp <= d->intervals[k].last; cp++) {
#ifdef GATE_NEW_API
      EpdGlyph scratch;
      uint32_t index = 0;
      const EpdGlyph* g = font.getGlyph(cp, scratch, nullptr, &index);
      const uint8_t* bm = g ? renderer.getGlyphBitmap(d, g, index) : nullptr;
#else
      const EpdGlyph* g = font.getGlyph(cp);
      const uint8_t* bm = g ? renderer.getGlyphBitmap(d, g) : nullptr;
#endif
      if (!g) {
        fprintf(out, "G %s %X none\n", name, cp);
        continue;
      }
      const EpdGlyph copy = *g;  // read before the next lookup can reuse a buffer
      const uint64_t h = bm ? fnv(bm, copy.dataLength) : 0;
      fprintf(out, "G %s %X %u %u %u %d %d %u %u %016llx\n", name, cp, copy.width, copy.height, copy.advanceX,
              copy.left, copy.top, copy.dataLength, copy.dataOffset, static_cast<unsigned long long>(h));
      gGlyphs++;
    }
  }
}

std::vector<std::string> layoutLines(int id, const EpdFontData* d, int maxW) {
  std::vector<std::string> lines;
  std::string line;
  for (uint32_t k = 0; k < d->intervalCount; k++) {
    for (uint32_t cp = d->intervals[k].first; cp <= d->intervals[k].last; cp++) {
      if (cp < 0x20 || (cp >= 0x7F && cp < 0xA0) || (cp >= 0xD800 && cp <= 0xDFFF)) continue;
      std::string next = line;
      appendUtf8(next, cp);
      if (!line.empty() && renderer.getTextWidth(id, next.c_str()) > maxW) {
        lines.push_back(line);
        line.clear();
        appendUtf8(line, cp);
      } else {
        line = std::move(next);
      }
    }
  }
  if (!line.empty()) lines.push_back(line);
  return lines;
}

void drawPages(FILE* out, const char* tag, int id, const EpdFontData* d) {
  const int W = renderer.getScreenWidth();
  const int H = renderer.getScreenHeight();
  const int lineH = d->advanceY > 0 ? d->advanceY : 10;
  const std::vector<std::string> lines = layoutLines(id, d, W - 16);
  const int perPage = std::max(1, (H - 8) / lineH);
  static const GfxRenderer::RenderMode kModes[] = {GfxRenderer::BW, GfxRenderer::GRAYSCALE_LSB,
                                                   GfxRenderer::GRAYSCALE_MSB};
  static const char* kModeNames[] = {"bw", "lsb", "msb"};
  for (size_t start = 0, page = 0; start < lines.size(); start += perPage, page++) {
    const size_t end = std::min(lines.size(), start + perPage);
    for (int m = 0; m < 4; m++) {
      if (m == 3) {
        std::string text;
        for (size_t i = start; i < end; i++) text += lines[i];
        fontCacheManager.prewarmCache(id, text.c_str(), 0x01, false);
      }
      const bool gray = m == 1 || m == 2;
      renderer.setRenderMode(kModes[m == 3 ? 0 : m]);
      renderer.clearScreen(gray ? 0x00 : 0xFF);
      int y = 4;
      for (size_t i = start; i < end; i++, y += lineH) renderer.drawText(id, 8, y, lines[i].c_str());
      const FbStat s = fbStat(gray);
      fprintf(out, "P %s %zu %s %016llx %ld\n", tag, page, m == 3 ? "prewarm" : kModeNames[m],
              static_cast<unsigned long long>(s.hash), s.ink);
      gDraws++;
      gInk += s.ink;
      if (m == 3) fontCacheManager.clearCache();
    }
    gPages++;
  }
  renderer.setRenderMode(GfxRenderer::BW);

  // Variants: sup/sub halving, both rotations, solid blocks, a missing codepoint.
  renderer.clearScreen();
  const std::string first = lines.empty() ? std::string("Ag") : lines[0];
  std::string probes =
      "\xE2\x96\x88\xE2\x96\xA0\xEE\x80\x80"
      "A\xE2\x96\x88";  // U+2588 U+25A0 U+E000 A U+2588
  renderer.drawText(id, 8, 4, first.c_str(), true, EpdFontFamily::SUP);
  renderer.drawText(id, 8, 4 + lineH, first.c_str(), true, EpdFontFamily::SUB);
  renderer.drawText(id, 8, 4 + 2 * lineH, probes.c_str());
  renderer.drawText(id, 8, 4 + 3 * lineH, probes.c_str(), true, EpdFontFamily::SUP);
  renderer.drawTextRotated90CW(id, 8, H - 8, first.substr(0, 40).c_str());
  renderer.drawTextRotated90CCW(id, W - 8 - lineH, 8, first.substr(0, 40).c_str());
  const FbStat s = fbStat();
  fprintf(out, "V %s %016llx %ld\n", tag, static_cast<unsigned long long>(s.hash), s.ink);
  gDraws++;
  gInk += s.ink;
}

bool endsWith(const std::string& s, const std::string& suffix) {
  return s.size() >= suffix.size() && s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    fprintf(stderr, "usage: %s REPORT\n", argv[0]);
    return 2;
  }
  FILE* out = fopen(argv[1], "w");
  if (!out) return 2;
  renderer.begin();
  if (!fontDecompressor.init()) return 3;
  fontCacheManager.setFontDecompressor(&fontDecompressor);
  renderer.setFontCacheManager(&fontCacheManager);

  const int S = CROSSPOINT_RENDER_SCALE;
  std::vector<EpdFont*> fonts;
  int faces = 0;
  for (int i = 0; i < kGateFaceCount; i++) {
    const std::string name = kGateFaces[i].name;
    const bool hires = endsWith(name, "_2x") || endsWith(name, "_3x");
    const int id = 1000 + i;
    auto* font = new EpdFont(kGateFaces[i].data);
    fonts.push_back(font);
    if (S == 1) {
      renderer.insertFont(id, EpdFontFamily(font));
      dumpGlyphs(out, name.c_str(), *font);
      drawPages(out, name.c_str(), id, font->data);
      faces++;
      continue;
    }
    if (hires) continue;
    const std::string companion = name + "_" + std::to_string(S) + "x";
    const GateFace* hi = nullptr;
    for (int j = 0; j < kGateFaceCount; j++)
      if (companion == kGateFaces[j].name) hi = &kGateFaces[j];
    if (!hi) continue;
    auto* hiFont = new EpdFont(hi->data);
    fonts.push_back(hiFont);
    renderer.insertFont(id, EpdFontFamily(font));
#if CROSSPOINT_RENDER_SCALE > 1
    renderer.registerHiResBuiltinFont(id, EpdFontFamily(hiFont));
#endif
    drawPages(out, companion.c_str(), id, font->data);
    faces++;
  }
  fprintf(out, "SUMMARY scale=%d faces=%d glyphs=%ld pages=%ld draws=%ld ink=%ld\n", S, faces, gGlyphs, gPages, gDraws,
          gInk);
  fclose(out);
  printf("scale=%d faces=%d glyphs=%ld pages=%ld draws=%ld ink=%ld\n", S, faces, gGlyphs, gPages, gDraws, gInk);
  return 0;
}
