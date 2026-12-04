// Tight line spacing must not push ink off the page or under a rule (upstream 072b6fc74's guard).
//
// Since 2026-12-04 line spacing is a percent of the reading face's point size, and its tight steps
// (0%, +10%) set lines closer than the face's own ink. Two things then go wrong unless guarded:
//   1. The last line of a page used to fit by min(ink, leading), so at a pitch below the ink its
//      descenders ran past the viewport's bottom.
//   2. A rule after text started at the cursor, which is the leading's bottom, above the ink.
// Same real chain as TocAnchorPageTest (parser, layout engine, built-in reader face, a real XHTML file
// on disk); it shares that suite's executable and its storage stub.

#include <FontCacheManager.h>
#include <FontDecompressor.h>
#include <GfxRenderer.h>
#include <builtinFonts/all.h>
#include <gtest/gtest.h>
#include <unistd.h>

#include <cstdio>
#include <string>
#include <vector>

#include "Epub/AutoJustify.h"
#include "Epub/Page.h"
#include "Epub/hyphenation/Hyphenator.h"
#include "Epub/parsers/ChapterHtmlSlimParser.h"
#include "fontIds.h"

extern HalDisplay display;

namespace {

constexpr uint16_t kWidth = 600;
constexpr float kZeroPercent = 1.0f;  // the 0% step: pitch = the point size in pixels

class TightGfx {
 public:
  static TightGfx& instance() {
    static TightGfx g;
    return g;
  }
  GfxRenderer& renderer() { return renderer_; }

 private:
  TightGfx() : renderer_(display), cache_(renderer_.getFontMap(), renderer_.getSdCardFonts()) {
    renderer_.begin();
    if (!decompressor_.init()) ADD_FAILURE() << "font decompressor init failed";
    cache_.setFontDecompressor(&decompressor_);
    renderer_.setFontCacheManager(&cache_);
    family_.setPointSize(14);  // as main.cpp registers the reading face
    renderer_.insertFont(LIBREFRANKLIN_READER_14_FONT_ID, family_);
    Hyphenator::setPreferredLanguage("en");
  }

  GfxRenderer renderer_;
  FontDecompressor decompressor_;
  FontCacheManager cache_;
  EpdFont r_{&librefranklin_reader_14_regular}, b_{&librefranklin_reader_14_bold}, i_{&librefranklin_reader_14_italic},
      bi_{&librefranklin_reader_14_bolditalic};
  EpdFontFamily family_{&r_, &b_, &i_, &bi_};
};

struct Element {
  bool line;
  int y;
};
using LaidPage = std::vector<Element>;

std::vector<LaidPage> layout(const std::string& body, const uint16_t height) {
  const std::string doc =
      "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
      "<html xmlns=\"http://www.w3.org/1999/xhtml\" lang=\"en\"><head><title>t</title></head><body>" +
      body + "</body></html>";
  std::string path("/tmp/cp_tightspacing_XXXXXX");
  const int fd = mkstemp(path.data());
  if (fd < 0) {
    ADD_FAILURE() << "mkstemp failed";
    return {};
  }
  const bool wroteAll = ::write(fd, doc.data(), doc.size()) == static_cast<ssize_t>(doc.size());
  ::close(fd);
  if (!wroteAll) {
    ADD_FAILURE() << "short write of the fixture";
    ::remove(path.c_str());
    return {};
  }
  std::vector<LaidPage> pages;
  ChapterHtmlSlimParser parser(
      nullptr, path, TightGfx::instance().renderer(), LIBREFRANKLIN_READER_14_FONT_ID, /*smallFontId=*/0,
      kZeroPercent, /*extraParagraphSpacing=*/true, /*paragraphAlignment=*/0, kWidth, height,
      /*hyphenationEnabled=*/false, /*focusReadingEnabled=*/false, /*lineGridEnabled=*/false,
      autojustify::THRESHOLD_CHARS,
      [&pages](std::unique_ptr<Page> page, uint16_t, uint16_t, uint32_t) {
        LaidPage laid;
        for (const auto& element : page->elements) {
          laid.push_back({element->getTag() == TAG_PageLine, element->yPos});
        }
        pages.push_back(std::move(laid));
      },
      /*embeddedStyle=*/false, "", "", /*imageRendering=*/0, {}, nullptr, nullptr);
  parser.parseAndBuildPages();
  ::remove(path.c_str());
  return pages;
}

// The ink a line of the reading face spans below its y, as the parser measures it (lineFitExtentOf).
int inkExtent() {
  GfxRenderer& r = TightGfx::instance().renderer();
  const int id = LIBREFRANKLIN_READER_14_FONT_ID;
  return r.getFontAscenderSize(id) + r.getFontDescenderSize(id) - r.getCapInkTrim(id);
}

std::string prose(const int paragraphs) {
  std::string out;
  for (int i = 0; i < paragraphs; i++) {
    out += "<p>Paragraph " + std::to_string(i) +
           " is long enough to wrap onto a second and a third line at this measure, so every page foot the "
           "sweep reaches has a line on it whose descenders could run past the bottom.</p>";
  }
  return out;
}

}  // namespace

TEST(TightLineSpacing, ThePitchIsThePointSizeAndTighterThanTheInk) {
  // The premise of both guards: at 0% the pitch (14 pt at 150 DPI = 29 px) is less than the ink.
  GfxRenderer& r = TightGfx::instance().renderer();
  EXPECT_EQ(r.getLineHeight(LIBREFRANKLIN_READER_14_FONT_ID, kZeroPercent), 29);
  EXPECT_GT(inkExtent(), r.getLineHeight(LIBREFRANKLIN_READER_14_FONT_ID, kZeroPercent));
}

TEST(TightLineSpacing, TheLastLinesInkStaysOnThePage) {
  const int ink = inkExtent();
  // Every viewport height across two line pitches, so some page foot lands in the band where the
  // leading fits and the ink does not.
  for (uint16_t height = 400; height < 460; height++) {
    const auto pages = layout(prose(6), height);
    ASSERT_GT(pages.size(), 1u) << "the fixture must break a page at height " << height;
    for (size_t p = 0; p < pages.size(); p++) {
      for (const Element& e : pages[p]) {
        if (!e.line) continue;
        EXPECT_LE(e.y + ink, height) << "a line's ink runs past the page bottom at height " << height << ", page "
                                     << p << ", y " << e.y;
      }
    }
  }
}

TEST(TightLineSpacing, ARuleStartsBelowThePreviousLinesInk) {
  const int ink = inkExtent();
  for (int lead = 0; lead < 4; lead++) {
    const auto pages = layout(prose(lead) + "<p>The line just above the rule.</p><hr/><p>After the rule.</p>", 2000);
    ASSERT_EQ(pages.size(), 1u);
    const LaidPage& page = pages[0];
    for (size_t i = 1; i < page.size(); i++) {
      if (page[i].line || !page[i - 1].line) continue;
      EXPECT_GE(page[i].y, page[i - 1].y + ink) << "the rule cuts the descenders of the line above it";
    }
  }
}
