// Variation selectors (U+FE00..U+FE0F) are skipped by the chapter parser, like the BOM beside them.
//
// THE REPORT (docs/albo-what-next-2026-12-14.md A1 in the private Albo repo, counted 2026-12-14): 125
// footnote back-links in 9 of the owner's books are written U+21A9 U+FE0E ("↩︎", text presentation). No
// reader face carries U+FE0E -- the SD recipes' `reading` interval preset has no FE00..FE0F and the converter
// drops out-of-interval codepoints -- so getGlyph fell back to U+FFFD and every back-link drew as the arrow
// followed by the missing-glyph diamond. A variation selector only picks a presentation of the character
// before it; dropping it leaves that character as the font draws it, which is what a reader without emoji
// presentation shows anyway.
//
// WHAT THIS SUITE PINS:
//   1. "↩︎" lays out as "↩" alone (the report)
//   2. U+FE0F (emoji presentation) and the range's ends U+FE00 and U+FE0F are dropped too
//   3. the neighbors are untouched: U+FE10 (EF B8 90, the next codepoint) and U+FDFF survive
//   4. the BOM skip beside it still works

#include <FontCacheManager.h>
#include <FontDecompressor.h>
#include <GfxRenderer.h>
#include <builtinFonts/all.h>
#include <gtest/gtest.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "Epub.h"
#include "Epub/AutoJustify.h"
#include "Epub/Page.h"
#include "Epub/converters/ImageDecoderFactory.h"
#include "Epub/css/CssParser.h"
#include "Epub/hyphenation/Hyphenator.h"
#include "Epub/parsers/ChapterHtmlSlimParser.h"
#include "fontIds.h"

HalDisplay display;

// Images are the only thing the parser asks its Epub for, and no fixture here
// has one. Defined rather than linked: Epub.cpp drags in the zip reader, the
// metadata cache and the cover pipeline for a call that never happens.
bool Epub::readItemContentsToStream(const std::string&, Print&, size_t, bool) const { return false; }

// Likewise the image DECODERS: linking them pulls in JPEGDEC and the PNG
// pipeline, both of which come from PlatformIO's lib_deps rather than the repo.
ImageToFramebufferDecoder* ImageDecoderFactory::getDecoder(const std::string&) { return nullptr; }
bool ImageDecoderFactory::isFormatSupported(const std::string&) { return false; }

namespace {

// A page-shaped viewport, same reasoning as table_keep_together's: not the
// device's to the pixel, but fixed, and tall enough that a <dt> can be
// stranded at the foot of one. `extraParagraphSpacing` is TRUE below because
// that is CrossPointSettings' shipped default.
constexpr uint16_t kViewportWidth = 600;
constexpr uint16_t kViewportHeight = 700;

class Gfx {
 public:
  static Gfx& instance() {
    static Gfx g;
    return g;
  }
  GfxRenderer& renderer() { return renderer_; }

 private:
  Gfx() : renderer_(display), cache_(renderer_.getFontMap(), renderer_.getSdCardFonts()) {
    renderer_.begin();
    if (!decompressor_.init()) {
      ADD_FAILURE() << "font decompressor init failed";
    }
    cache_.setFontDecompressor(&decompressor_);
    renderer_.setFontCacheManager(&cache_);
    // 14 pt is CrossPointSettings::DEFAULT_FONT_POINT_SIZE, the size a reader
    // who has changed nothing is looking at.
    renderer_.insertFont(LIBREFRANKLIN_READER_14_FONT_ID, lfReader14_);
    Hyphenator::setPreferredLanguage("en");
  }

  GfxRenderer renderer_;
  FontDecompressor decompressor_;
  FontCacheManager cache_;
  EpdFont lfr14R_{&librefranklin_reader_14_regular}, lfr14B_{&librefranklin_reader_14_bold},
      lfr14I_{&librefranklin_reader_14_italic}, lfr14BI_{&librefranklin_reader_14_bolditalic};
  EpdFontFamily lfReader14_{&lfr14R_, &lfr14B_, &lfr14I_, &lfr14BI_};
};

// One laid-out line: its text, and the x it was placed at. The x is what
// carries the indent -- placeLineOnPage writes the block's leftInset() into
// PageLine::xPos -- and a test that reads only the words cannot tell a
// definition from its term.
struct Line {
  std::string text;
  int x;
  std::string styles;  // one char per word: B bold, I italic, X both, - neither
};
using PageLines = std::vector<Line>;

std::string writeTemp(const char* pattern, const std::string& contents) {
  std::string path(pattern);
  const int fd = mkstemp(path.data());
  if (fd < 0) {
    ADD_FAILURE() << "mkstemp failed";
    return {};
  }
  const ssize_t wrote = ::write(fd, contents.data(), contents.size());
  ::close(fd);
  if (wrote != static_cast<ssize_t>(contents.size())) {
    ADD_FAILURE() << "short write of the fixture";
    ::remove(path.c_str());
    return {};
  }
  return path;
}

std::vector<PageLines> layout(const std::string& bodyHtml, const CssParser* css = nullptr,
                              const bool lineGrid = false) {
  const std::string doc =
      "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
      "<html xmlns=\"http://www.w3.org/1999/xhtml\" lang=\"en\"><head><title>t</title></head><body>" +
      bodyHtml + "</body></html>";
  const std::string path = writeTemp("/tmp/cp_varsel_XXXXXX", doc);
  if (path.empty()) return {};

  std::vector<PageLines> pages;
  ChapterHtmlSlimParser parser(
      nullptr, path, Gfx::instance().renderer(), LIBREFRANKLIN_READER_14_FONT_ID,
      /*smallFontId=*/0, /*lineCompression=*/1.0f, /*extraParagraphSpacing=*/true,
      /*paragraphAlignment=*/0, kViewportWidth, kViewportHeight, /*hyphenationEnabled=*/false,
      /*focusReadingEnabled=*/false, /*lineGridEnabled=*/lineGrid,
      /*justifyThresholdChars=*/autojustify::THRESHOLD_CHARS,
      [&pages](std::unique_ptr<Page> page, uint16_t, uint16_t, uint32_t) {
        PageLines lines;
        for (const auto& element : page->elements) {
          const auto line = dynamic_cast<const PageLine*>(element.get());
          if (!line || !line->getBlock()) continue;
          const TextBlock& block = *line->getBlock();
          std::string text;
          std::string styles;
          for (uint16_t i = 0; i < block.wordCount(); i++) {
            if (!text.empty()) text += ' ';
            text += block.wordText(i);
            const bool b = (block.wordStyle(i) & EpdFontFamily::BOLD) != 0;
            const bool it = (block.wordStyle(i) & EpdFontFamily::ITALIC) != 0;
            styles += b && it ? 'X' : b ? 'B' : it ? 'I' : '-';
          }
          lines.push_back({std::move(text), line->xPos, std::move(styles)});
        }
        pages.push_back(std::move(lines));
      },
      /*embeddedStyle=*/css != nullptr, /*contentBase=*/"", /*imageBasePath=*/"",
      /*imageRendering=*/0, /*tocAnchors=*/{}, /*popupFn=*/nullptr, css);
  parser.parseAndBuildPages();
  ::remove(path.c_str());
  // CROSSPOINT_DUMP_PAGES=1 prints what actually landed on each page, with the
  // x of every line. When one of these fails the only useful next question is
  // what the pages hold.
  if (getenv("CROSSPOINT_DUMP_PAGES")) {
    for (size_t p = 0; p < pages.size(); p++) {
      printf("--- page %zu ---\n", p);
      for (const Line& l : pages[p]) printf("  x=%3d | %s\n", l.x, l.text.c_str());
    }
  }
  return pages;
}

// Every line of every page, in document order. Most cases here are about
// adjacency rather than about which page a thing landed on.
std::vector<Line> allLines(const std::vector<PageLines>& pages) {
  std::vector<Line> out;
  for (const auto& page : pages) out.insert(out.end(), page.begin(), page.end());
  return out;
}

std::string allText(const std::vector<PageLines>& pages) {
  std::string out;
  for (const auto& page : pages)
    for (const Line& l : page) {
      if (!out.empty()) out += ' ';
      out += l.text;
    }
  return out;
}

bool contains(const std::string& haystack, const std::string& needle) {
  return haystack.find(needle) != std::string::npos;
}

// UTF-8 of the codepoints under test, spelled out so the source file carries no invisible characters.
const std::string kArrow = "\xE2\x86\xA9";  // U+21A9 LEFTWARDS ARROW WITH HOOK
const std::string kVs15 = "\xEF\xB8\x8E";   // U+FE0E VARIATION SELECTOR-15 (text)
const std::string kVs16 = "\xEF\xB8\x8F";   // U+FE0F VARIATION SELECTOR-16 (emoji)
const std::string kVs1 = "\xEF\xB8\x80";    // U+FE00 VARIATION SELECTOR-1
const std::string kFe10 = "\xEF\xB8\x90";   // U+FE10 PRESENTATION FORM FOR VERTICAL COMMA (not a selector)
const std::string kFdff = "\xEF\xB7\xBF";   // U+FDFF (not a selector)
const std::string kBom = "\xEF\xBB\xBF";    // U+FEFF

}  // namespace

TEST(VariationSelector, FootnoteBackLinkDrawsTheArrowAlone) {
  const std::string text = allText(layout("<p>The note ends.<a href=\"#r1\">" + kArrow + kVs15 + "</a></p>"));
  EXPECT_TRUE(contains(text, kArrow)) << text;
  EXPECT_FALSE(contains(text, kVs15)) << "U+FE0E reached a word, so it draws as the missing-glyph diamond: " << text;
}

TEST(VariationSelector, EveryVariationSelectorIsDropped) {
  const std::string text =
      allText(layout("<p>alpha" + kVs16 + " beta" + kVs1 + " gamma" + kVs15 + kVs16 + "delta</p>"));
  EXPECT_FALSE(contains(text, kVs16)) << text;
  EXPECT_FALSE(contains(text, kVs1)) << text;
  EXPECT_FALSE(contains(text, kVs15)) << text;
  // The selectors carried no space, so the words around a pair of them stay one word.
  EXPECT_TRUE(contains(text, "gammadelta")) << text;
  EXPECT_TRUE(contains(text, "alpha")) << text;
  EXPECT_TRUE(contains(text, "beta")) << text;
}

TEST(VariationSelector, TheNeighboringCodepointsSurvive) {
  const std::string text = allText(layout("<p>one" + kFe10 + "two three" + kFdff + "four</p>"));
  EXPECT_TRUE(contains(text, "one" + kFe10 + "two")) << "U+FE10 is not a selector: " << text;
  EXPECT_TRUE(contains(text, "three" + kFdff + "four")) << "U+FDFF is not a selector: " << text;
}

TEST(VariationSelector, TheBomIsStillSkipped) {
  const std::string text = allText(layout("<p>left" + kBom + "right</p>"));
  EXPECT_TRUE(contains(text, "leftright")) << text;
  EXPECT_FALSE(contains(text, kBom)) << text;
}
