#include "ParsedText.h"

#include <BidiUtils.h>
#include <GfxRenderer.h>
#include <Logging.h>
#include <Memory.h>
#include <SpacedSignWhite.h>
#include <Utf8.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <functional>
#include <limits>
#include <vector>

#include "AutoJustify.h"
#include "BookNotes.h"
#include "CjkBreaks.h"
#include "KnuthPlassBreaker.h"
#include "LineBreakMode.h"
#include "TokenBoundary.h"
#include "hyphenation/Hyphenator.h"

constexpr int MAX_COST = std::numeric_limits<int>::max();

namespace {

// Soft hyphen byte pattern used throughout EPUBs (UTF-8 for U+00AD).
constexpr char SOFT_HYPHEN_UTF8[] = "\xC2\xAD";
constexpr size_t SOFT_HYPHEN_BYTES = 2;
// Paragraph-level direction: scan the first N words to find base direction.
constexpr size_t RTL_PARAGRAPH_PROBE_WORDS = 3;
// Per-word: scan enough chars to see through leading neutrals (quotes, numbers)
// before giving up. 64 is a hedge for pathological cases like long numeric tokens.
constexpr int RTL_PER_WORD_PROBE_DEPTH = 64;
constexpr size_t MIN_JUSTIFY_GAPS = 1;

// Byte-level pre-check: Hebrew UTF-8 lead bytes 0xD6-0xD7, Arabic/Syriac 0xD8-0xDB.
bool mayContainRtlBytes(const char* str) {
  for (const auto* p = reinterpret_cast<const unsigned char*>(str); *p; ++p) {
    if (*p >= 0xD6 && *p <= 0xDB) return true;
  }
  return false;
}

// Byte-level pre-check for the CJK break scan below. The lowest breakable
// codepoint is U+1100 (Hangul Jamo), whose UTF-8 lead byte is 0xE1; every
// 2-byte sequence and every continuation byte is below that, so a word with no
// byte >= 0xE1 provably contains nothing utf8IsCjkBreakable() answers true for.
// It is a NECESSARY condition, not a sufficient one -- Ethiopic still gets the
// full scan and still comes back empty.
//
// This runs on every word of every book. The scan it skips allocates a vector
// sized to the word, decodes the word, and asks ESP.getMaxAllocHeap() first --
// and that last one is a free-list walk under the heap lock on the device while
// being a constant in the simulator, so the saving is invisible to a host
// profile and real on hardware.
bool mayContainCjkBreakableBytes(const char* str) {
  for (const auto* p = reinterpret_cast<const unsigned char*>(str); *p; ++p) {
    if (*p >= 0xE1) return true;
  }
  return false;
}

// Returns the first rendered codepoint of a word (skipping leading soft hyphens).
uint32_t firstCodepoint(const std::string& word) {
  const auto* ptr = reinterpret_cast<const unsigned char*>(word.c_str());
  while (true) {
    const uint32_t cp = utf8NextCodepoint(&ptr);
    if (cp == 0) return 0;
    if (cp != 0x00AD) return cp;  // skip soft hyphens
  }
}

// Returns the last codepoint of a word by scanning backward for the start of the last UTF-8 sequence.
uint32_t lastCodepoint(const std::string& word) {
  if (word.empty()) return 0;
  // UTF-8 continuation bytes start with 10xxxxxx; scan backward to find the leading byte.
  size_t i = word.size() - 1;
  while (i > 0 && (static_cast<uint8_t>(word[i]) & 0xC0) == 0x80) {
    --i;
  }
  const auto* ptr = reinterpret_cast<const unsigned char*>(word.c_str() + i);
  return utf8NextCodepoint(&ptr);
}

bool containsSoftHyphen(const std::string& word) { return word.find(SOFT_HYPHEN_UTF8) != std::string::npos; }

// The last codepoint of a word that draws ink of its own: a trailing combining
// mark rides on the base before it (x̄), so the base is what the white is
// measured from.
uint32_t lastBaseCodepoint(const std::string& word) {
  const auto* ptr = reinterpret_cast<const unsigned char*>(word.c_str());
  uint32_t base = 0;
  uint32_t cp;
  while ((cp = utf8NextCodepoint(&ptr)) != 0) {
    if (!utf8IsCombiningMark(cp)) base = cp;
  }
  return base;
}

bool isSupSub(const EpdFontFamily::Style style) { return (style & (EpdFontFamily::SUP | EpdFontFamily::SUB)) != 0; }

// The token at `far` seen from a lone sign, across the gap before token
// `gapToken` (the sign's other gap). Indices are into the same arrays the
// caller's words come from; out of range means a paragraph or line edge.
template <typename Styles, typename Flags>
spacedsign::FarSide farSide(const long far, const long gapToken, const Styles& styles, const Flags& continues,
                            const Flags& noSpaceBefore) {
  spacedsign::FarSide f;
  const long n = static_cast<long>(styles.size());
  if (far < 0 || far >= n || gapToken < 0 || gapToken >= n) return f;
  f.exists = true;
  f.spaced = !continues[gapToken] && !noSpaceBefore[gapToken];
  f.supSub = isSupSub(styles[far]);
  return f;
}

// The ordinary word space between `left` and `right`: the font's space with its
// flanking kerns, exactly as before -- unless one of the two words is a lone
// math sign that spacedsign::decide rules, in which case the space gives the
// drawn white on this side of the sign the sign's target (SpacedSignWhite.h).
// `k` is the index of `right` in styles/continues/noSpaceBefore; the sign's
// far side is read from k-2 (left sign) or k+1 (right sign).
template <typename Styles, typename Flags>
int wordSpace(const GfxRenderer& renderer, const int fontId, const std::string& left, const std::string& right,
              const long k, const Styles& styles, const Flags& continues, const Flags& noSpaceBefore) {
  const EpdFontFamily::Style leftStyle = styles[k - 1];
  const EpdFontFamily::Style rightStyle = styles[k];
  const int plain = renderer.getSpaceAdvance(fontId, lastCodepoint(left), firstCodepoint(right), leftStyle);
  const spacedsign::Sign sign = spacedsign::decide(
      left.c_str(), isSupSub(leftStyle), right.c_str(), isSupSub(rightStyle),
      farSide(k - 2, k - 1, styles, continues, noSpaceBefore), farSide(k + 1, k + 1, styles, continues, noSpaceBefore));
  if (sign == spacedsign::Sign::None) return plain;
  const EpdFontFamily::Style signStyle = sign == spacedsign::Sign::Right ? rightStyle : leftStyle;
  const int ruled = renderer.getSpacedSignGap(fontId, lastBaseCodepoint(left), leftStyle, firstCodepoint(right),
                                              rightStyle, signStyle);
  return ruled >= 0 ? ruled : plain;
}

// Alphabet length: the width of a-z set in this face at this size, which is
// what the automatic-justification estimate divides the measure by (see
// AutoJustify.h). Measured through the same getTextAdvanceX the line breaker
// measures words with, so the estimate and the layout cannot disagree -- that
// call carries kerning on the SD advance-table path since 2026-08-22
// (docs/punctuation-kerning-audit-2026-08-22.md, P0), and the alphabet's own
// pairs are kerned exactly as a word's would be.
//
// Not cached. It is 26 advance lookups against a paragraph's hundreds of
// words, and a memo keyed on fontId would go stale the moment a font unload
// hands the same id to a different face (test/font_switch_churn).
int measureLowercaseAlphabet(const GfxRenderer& renderer, const int fontId) {
  // The persistent advance table is built from the paragraph's own words, so
  // a letter this paragraph happens not to use (q, z) may not be resident.
  // Regular style only -- the alphabet length is a metric of the roman.
  if (renderer.isSdCardFont(fontId)) {
    renderer.ensureSdCardFontReady(fontId, autojustify::ALPHABET, /*styleMask=*/0x01);
  }
  return renderer.getTextAdvanceX(fontId, autojustify::ALPHABET, EpdFontFamily::REGULAR);
}

bool isNoBreakBeforeCjkPunctuation(const uint32_t cp) {
  // A line may end after a visible hyphen or dash, never begin with one (upstream 9dfa92ba2).
  if (TokenBoundary::allowsBreakAfterExplicitHyphen(cp)) {
    return true;
  }
  switch (cp) {
    case '.':
    case ',':
    case ':':
    case ';':
    case '!':
    case '?':
    case ')':
    case ']':
    case '}':
    case 0x00BB:  // »
    case 0x2019:  // ’
    case 0x201D:  // ”
    case 0x3001:  // 、
    case 0x3002:  // 。
    case 0x3009:  // 〉
    case 0x300B:  // 》
    case 0x300D:  // 」
    case 0x300F:  // 』
    case 0x3011:  // 】
    case 0x3015:  // 〕
    case 0x3017:  // 〗
    case 0x3019:  // 〙
    case 0x301B:  // 〛
    case 0xFF01:  // ！
    case 0xFF09:  // ）
    case 0xFF0C:  // ，
    case 0xFF0E:  // ．
    case 0xFF1A:  // ：
    case 0xFF1B:  // ；
    case 0xFF1F:  // ？
    case 0xFF3D:  // ］
    case 0xFF5D:  // ｝
      return true;
    default:
      return false;
  }
}

bool isNoBreakAfterCjkPunctuation(const uint32_t cp) {
  switch (cp) {
    case '(':
    case '[':
    case '{':
    case 0x00AB:  // «
    case 0x2018:  // ‘
    case 0x201C:  // “
    case 0x3008:  // 〈
    case 0x300A:  // 《
    case 0x300C:  // 「
    case 0x300E:  // 『
    case 0x3010:  // 【
    case 0x3014:  // 〔
    case 0x3016:  // 〖
    case 0x3018:  // 〘
    case 0x301A:  // 〚
    case 0xFF08:  // （
    case 0xFF3B:  // ［
    case 0xFF5B:  // ｛
      return true;
    default:
      return false;
  }
}

bool containsCjkBreakableCodepoint(const std::string& text) {
  if (!mayContainCjkBreakableBytes(text.c_str())) return false;

  const auto* ptr = reinterpret_cast<const unsigned char*>(text.c_str());
  while (*ptr) {
    const uint32_t cp = utf8NextCodepoint(&ptr);
    if (utf8IsCjkBreakable(cp)) {
      return true;
    }
  }
  return false;
}

bool cjkBoundaryAllowsBreak(const uint32_t leftCp, const uint32_t rightCp) {
  if (TokenBoundary::allowsBreakAfterExplicitHyphen(leftCp)) {
    return !isNoBreakBeforeCjkPunctuation(rightCp);
  }
  if (!utf8IsCjkBreakable(leftCp) && !utf8IsCjkBreakable(rightCp)) return false;
  if (isNoBreakAfterCjkPunctuation(leftCp) || isNoBreakBeforeCjkPunctuation(rightCp)) return false;
  if (utf8IsCombiningMark(rightCp)) return false;
  return true;
}

// Korean separates words with spaces, so a boundary touching Hangul is not a gap-less break inside
// a line (upstream 794ac97f4). hangulLineEndBreaks() still lets a Hangul word split there at a line end.
bool hasCjkBreakOpportunityBetween(const uint32_t leftCp, const uint32_t rightCp) {
  if (TokenBoundary::allowsBreakAfterExplicitHyphen(leftCp)) {
    return cjkBoundaryAllowsBreak(leftCp, rightCp);
  }
  if (utf8IsHangul(leftCp) || utf8IsHangul(rightCp)) return false;
  return cjkBoundaryAllowsBreak(leftCp, rightCp);
}

// Line-end split points inside a Hangul word, using the CJK boundary rules (no hyphen is drawn).
std::vector<Hyphenator::BreakInfo> hangulLineEndBreaks(const std::string& word) {
  std::vector<Hyphenator::BreakInfo> breaks;
  // Hangul lead bytes are >= 0xE1 (see mayContainCjkBreakableBytes); skip every other word cheaply.
  if (word.empty() || !mayContainCjkBreakableBytes(word.c_str())) return breaks;
  const auto* const start = reinterpret_cast<const unsigned char*>(word.c_str());
  const auto* ptr = start;
  uint32_t prev = utf8NextCodepoint(&ptr);
  while (*ptr) {
    const size_t offset = static_cast<size_t>(ptr - start);
    const uint32_t cur = utf8NextCodepoint(&ptr);
    if ((utf8IsHangul(prev) || utf8IsHangul(cur)) && cjkBoundaryAllowsBreak(prev, cur)) {
      breaks.push_back({offset, false});
    }
    prev = cur;
  }
  return breaks;
}

// Every legal split point of a word: Hangul line-end splits first, then the hyphenator's. A hyphenator
// point at an offset a Hangul split already covers is dropped, so the hyphen-free split wins the tie.
std::vector<Hyphenator::BreakInfo> wordBreakCandidates(const std::string& word, const bool allowFallbackBreaks) {
  auto breaks = hangulLineEndBreaks(word);
  auto hyphenBreaks = Hyphenator::breakOffsets(word, allowFallbackBreaks);
  if (breaks.empty()) return hyphenBreaks;
  for (const auto& info : hyphenBreaks) {
    const bool covered = std::any_of(breaks.begin(), breaks.end(), [&](const Hyphenator::BreakInfo& hangulBreak) {
      return hangulBreak.byteOffset == info.byteOffset;
    });
    if (!covered) breaks.push_back(info);
  }
  return breaks;
}

std::vector<size_t> cjkCharacterBreakByteOffsets(const std::string& text) {
  if (!mayContainCjkBreakableBytes(text.c_str())) return {};

  // Two passes over the UTF-8, no staging (upstream 3e2af4878): the first counts
  // the accepted boundaries, the second records them. The old version staged one
  // {codepoint, offset} entry per BYTE of the paragraph before filtering.
  const auto* ptr = reinterpret_cast<const unsigned char*>(text.c_str());
  const auto* const start = ptr;
  uint32_t previous = utf8NextCodepoint(&ptr);
  if (previous == 0) return {};
  bool hasCjkBreakable = utf8IsCjkBreakable(previous);
  size_t boundaryCount = 0;
  while (*ptr) {
    const uint32_t current = utf8NextCodepoint(&ptr);
    if (current == 0) break;
    if (utf8IsCjkBreakable(current)) hasCjkBreakable = true;
    if (hasCjkBreakOpportunityBetween(previous, current)) ++boundaryCount;
    previous = current;
  }

  if (!hasCjkBreakable || boundaryCount == 0) return {};

  // B-032. The one allocation left is still sized from the CONTENT, and a failed
  // reserve() aborts under -fno-exceptions exactly as a bare `new` does. A single
  // enormous paragraph is a real EPUB (crosspoint-jp's CJK crash), so ask whether
  // the block exists first. Returning empty costs this paragraph its CJK break
  // opportunities; it does not cost the reader the book.
  const size_t offsetBytes = boundaryCount * sizeof(size_t);
  if (offsetBytes > ESP.getMaxAllocHeap()) {
    LOG_ERR("PTX", "No room for CJK break offsets (%u bytes needed)", static_cast<unsigned>(offsetBytes));
    return {};
  }
  std::vector<size_t> allowedOffsets;
  allowedOffsets.reserve(boundaryCount);
  ptr = start;
  previous = utf8NextCodepoint(&ptr);
  while (*ptr) {
    const size_t offset = static_cast<size_t>(ptr - start);
    const uint32_t current = utf8NextCodepoint(&ptr);
    if (current == 0) break;
    if (hasCjkBreakOpportunityBetween(previous, current)) allowedOffsets.push_back(offset);
    previous = current;
  }
  return allowedOffsets;
}

// `maxShrinkPerGap` > 0 lets a NEGATIVE spare narrow the gaps (owner ruling
// 2026-09-26, "Just ship shrink"): only for a line the Knuth-Plass breaker
// set, which it did knowing each gap may lose at most a third of a space. The
// per-gap narrowing rounds AWAY from zero so the line fits, and is capped at
// maxShrinkPerGap, so a line nobody chose to shrink (a forced overfull one)
// can never have its words driven into each other -- it overflows, as before.
// Every other caller passes 0 and gets exactly the old stretch-only answer.
// Scans text for explicit hyphens or dashes and returns byte offsets where a line break is permitted right after
// the hyphen/dash. Multi-character hyphen/dash runs are kept together as an indivisible unit.
std::vector<size_t> explicitHyphenBreakByteOffsets(const std::string& text, const bool attachToPrevious) {
  std::vector<size_t> breakOffsets;
  const auto* ptr = reinterpret_cast<const unsigned char*>(text.c_str());
  const auto* const start = ptr;
  const auto* const end = ptr + text.size();

  bool hasLeadingContent = attachToPrevious;

  while (ptr < end) {
    const uint32_t cp = utf8NextCodepoint(&ptr);
    if (cp == 0) break;

    if (TokenBoundary::allowsBreakAfterExplicitHyphen(cp)) {
      while (ptr < end) {
        const auto* const nextStart = ptr;
        const uint32_t nextCp = utf8NextCodepoint(&ptr);
        if (!TokenBoundary::allowsBreakAfterExplicitHyphen(nextCp)) {
          ptr = nextStart;
          break;
        }
      }

      if (hasLeadingContent && ptr < end) {
        breakOffsets.push_back(static_cast<size_t>(ptr - start));
      }
      hasLeadingContent = true;
    } else {
      hasLeadingContent = true;
    }
  }

  return breakOffsets;
}

int computeJustifyExtra(const int spareSpace, const size_t gapCount, const int maxShrinkPerGap = 0) {
  if (gapCount < MIN_JUSTIFY_GAPS) return 0;
  if (spareSpace < 0 && maxShrinkPerGap > 0) {
    const int n = static_cast<int>(gapCount);
    return -std::min((-spareSpace + n - 1) / n, maxShrinkPerGap);
  }
  if (spareSpace <= 0) return 0;
  // Distribute the spare space evenly across gaps. Do NOT bail out to 0 when the
  // per-gap stretch is large: a sparse line (few words on a wide page) legitimately
  // needs big gaps to reach the margin. Returning 0 there disables justification for
  // that line, leaving it right-aligned (RTL) / left-aligned (LTR) — the mismatched
  // alignment bug. Match the un-capped behavior of the old code.
  return spareSpace / static_cast<int>(gapCount);
}

// Removes every soft hyphen in-place so rendered glyphs match measured widths.
void stripSoftHyphensInPlace(std::string& word) {
  size_t pos = 0;
  while ((pos = word.find(SOFT_HYPHEN_UTF8, pos)) != std::string::npos) {
    word.erase(pos, SOFT_HYPHEN_BYTES);
  }
}

// Returns the advance width for a word while ignoring soft hyphen glyphs and optionally appending a visible hyphen.
// Uses advance width (sum of glyph advances + kerning) rather than bounding box width so that italic glyph overhangs
// don't inflate inter-word spacing.
uint16_t measureWordWidth(const GfxRenderer& renderer, const int fontId, const std::string& word,
                          const EpdFontFamily::Style style, const bool appendHyphen = false) {
  if (word.size() == 1 && word[0] == ' ' && !appendHyphen) {
    return renderer.getSpaceWidth(fontId, style);
  }
  const bool hasSoftHyphen = containsSoftHyphen(word);
  if (!hasSoftHyphen && !appendHyphen) {
    return renderer.getTextAdvanceX(fontId, word.c_str(), style);
  }

  std::string sanitized = word;
  if (hasSoftHyphen) {
    stripSoftHyphensInPlace(sanitized);
  }
  if (appendHyphen) {
    sanitized.push_back('-');
  }
  return renderer.getTextAdvanceX(fontId, sanitized.c_str(), style);
}

// True when a token ends with a hyphen or dash that allows a line break after it. U+00AD is
// excluded because it renders as nothing, so only a hyphenation break -- which substitutes a
// visible '-' -- may use it; U+2011 because forbidding that break is its purpose.
bool endsWithBreakableHyphen(const std::string& token) {
  if (token.empty()) return false;
  return TokenBoundary::allowsBreakAfterExplicitHyphen(lastCodepoint(token));
}

// Focus Reading renders the first `focusBoundary` bytes of a token bold and the rest at the
// token's own style; 0 means no emphasis. The bold run is at most 9 codepoints (see addWord),
// so it is copied to a stack buffer rather than a substring.
constexpr size_t FOCUS_PREFIX_BUF_SIZE = 40;

// Bold prefix width plus the kerning across the weight change. In LTR this is also the offset
// to the regular suffix; in RTL (upstream 31dc683f9) the suffix is drawn on the left, so the
// kern is the visual pair (suffix's first, prefix's last) in the suffix's style, and the offset
// to the second run comes from measureFocusRtlSplitAdvance.
uint16_t measureFocusPrefixAdvance(const GfxRenderer& renderer, const int fontId, const std::string& word,
                                   const EpdFontFamily::Style style, const uint8_t focusBoundary) {
  char prefixBuf[FOCUS_PREFIX_BUF_SIZE];
  const size_t prefixLen = std::min<size_t>(focusBoundary, FOCUS_PREFIX_BUF_SIZE - 1);
  memcpy(prefixBuf, word.data(), prefixLen);
  prefixBuf[prefixLen] = '\0';

  const auto boldStyle = static_cast<EpdFontFamily::Style>(style | EpdFontFamily::BOLD);
  const auto* suffixPtr = reinterpret_cast<const unsigned char*>(word.c_str() + focusBoundary);
  const uint32_t suffixFirst = utf8NextCodepoint(&suffixPtr);
  const bool rtl = BidiUtils::startsWithRtl(prefixBuf);
  const int kerning = rtl ? renderer.getKerning(fontId, suffixFirst, lastCodepoint(prefixBuf), style)
                          : renderer.getKerning(fontId, lastCodepoint(prefixBuf), suffixFirst, boldStyle);
  return static_cast<uint16_t>(renderer.getTextAdvanceX(fontId, prefixBuf, boldStyle) + kerning);
}

// RTL draws the regular suffix on the left and the bold prefix on the right: the bold run starts
// after the suffix's width plus the kern between them (upstream 31dc683f9).
uint16_t measureFocusRtlSplitAdvance(const GfxRenderer& renderer, const int fontId, const std::string& word,
                                     const EpdFontFamily::Style style, const uint8_t boundary) {
  const std::string suffix = word.substr(boundary);
  const int kerning =
      renderer.getKerning(fontId, firstCodepoint(suffix), lastCodepoint(word.substr(0, boundary)), style);
  return static_cast<uint16_t>(renderer.getTextAdvanceX(fontId, suffix.c_str(), style) + kerning);
}

// Advance width of a whole token, accounting for a bold focus prefix when it has one.
uint16_t measureFocusWordWidth(const GfxRenderer& renderer, const int fontId, const std::string& word,
                               const EpdFontFamily::Style style, const uint8_t focusBoundary,
                               const bool appendHyphen = false) {
  if (focusBoundary == 0) {
    return measureWordWidth(renderer, fontId, word, style, appendHyphen);
  }
  if (focusBoundary >= word.size()) {
    // The bold run covers the whole token, as for a split candidate ending on the boundary.
    return measureWordWidth(renderer, fontId, word, static_cast<EpdFontFamily::Style>(style | EpdFontFamily::BOLD),
                            appendHyphen);
  }
  const uint16_t suffixWidth =
      appendHyphen ? measureWordWidth(renderer, fontId, word.substr(focusBoundary), style, true)
                   : static_cast<uint16_t>(renderer.getTextAdvanceX(fontId, word.c_str() + focusBoundary, style));
  return measureFocusPrefixAdvance(renderer, fontId, word, style, focusBoundary) + suffixWidth;
}

// Focus boundaries for the two halves of a token split at `splitOffset`.
uint8_t focusBoundaryBefore(const uint8_t focusBoundary, const size_t splitOffset) {
  return static_cast<uint8_t>(std::min<size_t>(focusBoundary, splitOffset));
}
uint8_t focusBoundaryAfter(const uint8_t focusBoundary, const size_t splitOffset) {
  return focusBoundary > splitOffset ? static_cast<uint8_t>(focusBoundary - splitOffset) : 0;
}

// Optical margin alignment (hanging punctuation), both edges.
//
// One table, two columns: the fraction of a glyph's OWN advance that may hang
// past the measure when the glyph ENDS a line and when it BEGINS one, counted
// in quarters (4 = the full advance, 2 = half, 1 = a quarter, 0 = no hang).
// Two columns rather than two tables: a glyph that hangs on both edges must be
// worth the same air on both, or the page's two margins disagree.
//
// Trailing: the FULL advance for '.' and ',' (near-invisible ink; the classical
// full hang) and HALF for the rest of the terminal set — quotes, hyphens
// (including the one hyphenation appends), semicolon, colon, '!' and '?' —
// whose taller ink reads wrong fully outside the measure.
//
// Leading: the shared glyphs keep their trailing fraction. ';' ':' '!' '?'
// never legitimately begin a line, so they hang 0 there rather than dragging
// real ink into the margin for what is a parse artifact. Opening parens,
// brackets and braces are leading-only and hang a QUARTER: their ink runs the
// full body height with almost no side bearing, so a larger hang reads as a
// misaligned line rather than an optical correction. The en/em dashes and the
// horizontal bar hang a quarter for a different reason: half an em is wider
// than the page's whole left margin at the tightest Screen Margin, and a hang
// that big is capped away rather than drawn (see extractLine). The leading-only quote
// forms («, ‹, ‚, „) and the em/en dashes carry a trailing 0, so no line that
// hung before this table existed hangs differently now.
//
// Measured from the glyph's OWN advance in the word's own style — italic '.'
// carries roughly twice the roman right side bearing
// (docs/punctuation-kerning-audit-2026-08-22.md §4 P3), so a roman-derived
// hang would under-hang italics. Any kern INTO the punctuation (T. −4.56 in
// LibreFranklin 16) is already inside the word's measured width and is NOT
// re-added here, so nothing is double-counted.
struct HangFraction {
  uint32_t cp;
  uint8_t trailingQuarters;
  uint8_t leadingQuarters;
};

constexpr HangFraction HANG_FRACTIONS[] = {
    {'.', 4, 4},    {',', 4, 4}, {';', 2, 0},  {':', 2, 0}, {'!', 2, 0},
    {'?', 2, 0},    {'-', 2, 2}, {'\'', 2, 2}, {'"', 2, 2}, {0x2010, 2, 2},  // hyphen
    {0x2018, 2, 2},                                                          // ‘
    {0x2019, 2, 2},                                                          // ’
    {0x201C, 2, 2},                                                          // “
    {0x201D, 2, 2},                                                          // ”
    {0x201A, 0, 2},                                                          // ‚
    {0x201E, 0, 2},                                                          // „
    {0x00AB, 0, 2},                                                          // «
    {0x2039, 0, 2},                                                          // ‹
    {0x2013, 0, 1},                                                          // –
    {0x2014, 0, 1},                                                          // —
    {0x2015, 0, 1},                                                          // ―
    {'(', 0, 1},    {'[', 0, 1}, {'{', 0, 1},
};

uint8_t hangQuarters(const uint32_t cp, const bool leading) {
  for (const auto& entry : HANG_FRACTIONS) {
    if (entry.cp == cp) return leading ? entry.leadingQuarters : entry.trailingQuarters;
  }
  return 0;
}

// `glyph` is a NUL-terminated single UTF-8 sequence, so the advance measured is
// the punctuation's alone and never the word it sits in.
int hangWidthOfGlyph(const GfxRenderer& renderer, const int fontId, const char* glyph, const EpdFontFamily::Style style,
                     const bool leading) {
  const auto* ptr = reinterpret_cast<const unsigned char*>(glyph);
  const uint32_t cp = utf8NextCodepoint(&ptr);
  const uint8_t quarters = hangQuarters(cp, leading);
  if (quarters == 0) return 0;
  return renderer.getTextAdvanceX(fontId, glyph, style) * quarters / 4;
}

int trailingHangWidth(const GfxRenderer& renderer, const int fontId, const std::string& word,
                      const EpdFontFamily::Style style) {
  if (word.empty()) return 0;
  // Find the start of the last UTF-8 sequence; it runs to the word's own NUL.
  size_t i = word.size() - 1;
  while (i > 0 && (static_cast<uint8_t>(word[i]) & 0xC0) == 0x80) {
    --i;
  }
  return hangWidthOfGlyph(renderer, fontId, word.c_str() + i, style, false);
}

int leadingHangWidth(const GfxRenderer& renderer, const int fontId, const std::string& word,
                     const EpdFontFamily::Style style) {
  if (word.empty()) return 0;
  // Copy out the first UTF-8 sequence: unlike the trailing case there is no NUL
  // after it, and measuring from word.c_str() would measure the whole word.
  size_t len = 1;
  while (len < word.size() && (static_cast<uint8_t>(word[len]) & 0xC0) == 0x80) {
    ++len;
  }
  if (len > 4) return 0;
  char glyph[5] = {0};
  std::memcpy(glyph, word.c_str(), len);
  return hangWidthOfGlyph(renderer, fontId, glyph, style, true);
}

// A line must never BEGIN with a dash (block-rendering audit 2026-08-22,
// docs/block-rendering-audit-2026-08-22.md): a spaced em dash — tokenized as
// its own word — was an ordinary break opportunity, so "quiet — almost" could
// wrap to a line starting "— almost". Typographically the dash hangs with the
// word BEFORE it; both breakers treat a dash-initial token like a continuation
// word and move the preceding word down with it. En dash (U+2013), em dash
// (U+2014) and horizontal bar (U+2015) only: the ASCII hyphen stays breakable
// (it ends hyphenated prefixes and plain-text bullets legitimately).
bool startsWithLineForbiddenDash(const std::string& word) {
  const auto* ptr = reinterpret_cast<const unsigned char*>(word.c_str());
  const uint32_t cp = utf8NextCodepoint(&ptr);
  return cp == 0x2013 || cp == 0x2014 || cp == 0x2015;
}

// Checks if a UTF-8 codepoint should be counted as part of a word for Focus Reading
bool isWordCharacter(uint32_t cp) {
  // ASCII range (Catches 95%+ of characters immediately)
  if (cp < 128) {
    // Bitwise trick: (cp | 0x20) converts uppercase ASCII to lowercase.
    // This checks for A-Z and a-z mathematically, avoiding memory lookups and <cctype>
    return ((cp | 0x20) >= 'a' && (cp | 0x20) <= 'z') || cp == '\'';
  }

  // General Punctuation Block, Currency, Math, Arrows, & Symbols (0x2000 - 0x2BFF)
  if (cp >= 0x2000 && cp <= 0x2BFF) {
    // Explicitly allow smart quotes, reject all other general punctuation (em-dashes, etc.)
    return cp == 0x2018 || cp == 0x2019;
  }

  // Latin-1 Punctuation Block (0x00A1 - 0x00BF)
  if (cp >= 0x00A1 && cp <= 0x00BF) {
    // Allow ordinal indicators and micro sign, reject the rest (¡, ¿, «, », etc.)
    return cp == 0x00AA || cp == 0x00B5 || cp == 0x00BA;
  }

  // Rejects Two-em dash, Three-em dash, Double oblique hyphen, etc.
  if (cp >= 0x2E00 && cp <= 0x2E7F) return false;

  // Rejects Modifier Minus (0x02D7), Small Hyphen (0xFE63), and Fullwidth Hyphen (0xFF0D)
  if (cp == 0x02D7 || cp == 0xFE63 || cp == 0xFF0D) return false;
  // Assume all other Unicode ranges (accented letters, Cyrillic, Greek, etc.) are valid

  return true;
}

// The Knuth-Plass breaker's view of a ParsedText block (KnuthPlassBreaker.h,
// "The model a caller supplies"). Read-only: nothing here mutates the block,
// so a breaker that declines leaves greedy a block exactly as it found it.
//
// Every width is measured the way the rest of this file measures it, so the
// breaker's lines are the lines extractLine will paint:
//   * gaps as computeHyphenatedLineBreaks and extractLine take them -- a
//     no-space-before token adds nothing but is a stretchable gap, a
//     continuation token adds its cross-boundary kerning and stretches only
//     when it is a no-break space, any other token adds the kerned space;
//   * hyphen pieces with measureWordWidth, exactly as hyphenateWordAtIndex
//     measures a prefix (soft hyphens stripped, '-' appended when required)
//     and splitWordAt measures a remainder.
struct KnuthPlassModel {
  const GfxRenderer& renderer;
  int fontId;
  const std::deque<std::string>& words;
  const std::vector<EpdFontFamily::Style>& styles;
  const std::vector<uint16_t>& widths;
  const std::vector<bool>& continues;
  const std::vector<bool>& noSpaceBefore;
  const std::vector<uint8_t>& focusBoundaries;

  int tokenCount() const { return static_cast<int>(words.size()); }
  int fullWidth(const int k) const { return widths[k]; }
  // Same order as computeLineBreaks (upstream #2892): an attachment -- breakable
  // or not -- is kerned, a CJK break is zero, everything else is a space.
  int gapBefore(const int k) const {
    if (continues[k]) {
      return renderer.getKerning(fontId, lastCodepoint(words[k - 1]), firstCodepoint(words[k]), styles[k - 1]);
    }
    if (noSpaceBefore[k]) return 0;
    return wordSpace(renderer, fontId, words[k - 1], words[k], k, styles, continues, noSpaceBefore);
  }
  bool gapStretches(const int k) const {
    return TokenBoundary::isJustifiableGap(continues[k], words[k] == " " && k + 1 < tokenCount() && continues[k + 1]);
  }
  // extractLine's lineShrinkCap, gap for gap: a plain word space may lose a
  // third of its OWN style's space; a CJK break (no natural width) and a
  // no-break space may lose nothing.
  int gapShrinkCap(const int k) const {
    if (noSpaceBefore[k] || continues[k]) return 0;
    return kpbreak::shrinkPerGapPx(renderer.getSpaceAdvance(fontId, 'n', 'n', styles[k - 1]));
  }
  bool mayBreakBefore(const int k) const {
    return TokenBoundary::allowsBreak(continues[k], noSpaceBefore[k]) && !startsWithLineForbiddenDash(words[k]);
  }
  template <typename F>
  void forEachHyphenPoint(const int k, const bool includeFallback, F&& emit) const {
    const std::string& word = words[k];
    if (word.size() < 2) return;  // no interior byte to break at
    auto infos = wordBreakCandidates(word, includeFallback);
    if (infos.empty()) return;
    std::sort(infos.begin(), infos.end(), [](const auto& a, const auto& b) { return a.byteOffset < b.byteOffset; });
    size_t last = 0;
    for (const auto& bi : infos) {
      if (bi.byteOffset == 0 || bi.byteOffset >= word.size() || bi.byteOffset == last) continue;
      last = bi.byteOffset;
      const int prefix =
          measureFocusWordWidth(renderer, fontId, word.substr(0, bi.byteOffset), styles[k],
                                focusBoundaryBefore(focusBoundaries[k], bi.byteOffset), bi.requiresInsertedHyphen);
      const int suffix = measureFocusWordWidth(renderer, fontId, word.substr(bi.byteOffset), styles[k],
                                               focusBoundaryAfter(focusBoundaries[k], bi.byteOffset));
      emit(static_cast<int>(bi.byteOffset), bi.requiresInsertedHyphen, prefix, suffix);
    }
  }
  int pieceWidth(const int k, const int from, const int to, const bool hyphen) const {
    return measureWordWidth(renderer, fontId, words[k].substr(from, to - from), styles[k], hyphen);
  }
};

}  // namespace

std::vector<size_t> CjkBreaks::characterBreakByteOffsets(const std::string& text) {
  return cjkCharacterBreakByteOffsets(text);
}

void ParsedText::addWord(std::string word, const EpdFontFamily::Style fontStyle, const bool underline,
                         const bool attachToPrevious) {
  if (word.empty()) return;

  // The device fonts carry no combining-mark positioning, so EPUB text stored in NFD
  // (a base letter followed by separate combining accents -- common for Vietnamese,
  // and used for many EPUB <h1> chapter headings) renders with the marks detached or
  // misplaced. Compose to NFC here, the single funnel every word passes through, so a
  // precomposed glyph is used instead. This runs once per word at layout time (the
  // result is cached in the section file) and is a cheap no-op for mark-free text.
  word = utf8ComposeNfc(word);

  // Source-position anchor for this call. Every fragment the tokenizers below
  // produce (CJK segments, focus splits, punctuation slices) belongs to this
  // one source word, so they all carry the SAME offset — the padding resize at
  // the end of this function stamps it without each push site needing to know.
  // The offset is what survives a reflow: line breaking and hyphenation depend
  // on the font, but the sequence of addWord() calls does not.
  const uint16_t srcOff = static_cast<uint16_t>(std::min<uint32_t>(sourceBytesTotal_, 0xFFFFu));
  sourceBytesTotal_ += static_cast<uint32_t>(word.size());
  // Scope guard: on every return path, stamp srcOff onto whatever fragments
  // this call appended, keeping wordSourceStart parallel to words.
  struct AnchorPad {
    std::deque<std::string>& words;
    std::vector<uint16_t>& anchors;
    std::vector<uint8_t>& hyphenInserted;
    uint16_t off;
    ~AnchorPad() {
      anchors.resize(words.size(), off);
      hyphenInserted.resize(words.size(), 0);
    }
  } anchorPad{words, wordSourceStart, wordHyphenInserted, srcOff};

  EpdFontFamily::Style baseStyle = fontStyle;
  if (underline) {
    baseStyle = static_cast<EpdFontFamily::Style>(baseStyle | EpdFontFamily::UNDERLINE);
  }
  const bool wordStartsRtl = !hasRtlWord && mayContainRtlBytes(word.c_str()) &&
                             BidiUtils::startsWithRtl(word.c_str(), RTL_PER_WORD_PROBE_DEPTH);

  const auto pushToken = [&](std::string token, const bool continues, const bool noSpaceBefore,
                             const uint8_t focusBoundary) {
    words.push_back(std::move(token));
    wordStyles.push_back(baseStyle);
    wordContinues.push_back(continues);
    wordNoSpaceBefore.push_back(noSpaceBefore);
    wordFocusBoundary.push_back(focusBoundary);
    if (!rubyTexts.empty()) {
      rubyTexts.push_back("");
    }
  };

  bool effectiveAttachToPrevious = attachToPrevious;
  bool effectiveNoSpaceBefore = false;
  // Only a glued token (attachToPrevious == true, i.e. no whitespace separated it from the
  // previous one in the source) may be turned into a gap-less break opportunity. When real
  // whitespace separated the two words, that space is content and must be rendered: Korean
  // is a space-delimited script written in Hangul, which utf8IsCjkBreakable() covers.
  if (attachToPrevious && !words.empty() && endsWithBreakableHyphen(words.back())) {
    // Glued to a token that ends in a visible hyphen or dash: stays attached when unbroken, may break.
    effectiveAttachToPrevious = true;
    effectiveNoSpaceBefore = true;
  } else if (attachToPrevious && !words.empty() &&
             hasCjkBreakOpportunityBetween(lastCodepoint(words.back()), firstCodepoint(word))) {
    effectiveAttachToPrevious = false;
    effectiveNoSpaceBefore = true;
  }

  // Bulk-reserve the per-token parallel arrays before a burst of pushes so they
  // don't repeatedly double. Only the std::vector arrays are reserved: words and
  // rubyTexts are std::deque (chunked growth, no reserve()/capacity() and no large
  // contiguous reallocation to avoid). wordStyles' capacity gauges them all since
  // pushToken() keeps every array in lockstep.
  const auto ensureTokenCapacity = [&](const size_t additionalTokens) {
    if (additionalTokens == 0) return;
    const size_t requiredSize = words.size() + additionalTokens;
    if (wordStyles.capacity() >= requiredSize) return;

    size_t newCapacity = wordStyles.capacity() < 16 ? 16 : wordStyles.capacity();
    while (newCapacity < requiredSize) {
      newCapacity *= 2;
    }

    // Four parallel arrays, so the doubling costs four blocks at once. Skipping
    // the reservation is SAFE: the pushes below still work, they just grow the
    // vectors the slow way -- and growth one element at a time asks for smaller
    // blocks than this bulk reserve does, which is exactly what a tight heap can
    // still satisfy.
    const size_t bulkBytes = newCapacity * (sizeof(EpdFontFamily::Style) + sizeof(uint8_t) * 3);
    if (bulkBytes > ESP.getMaxAllocHeap() / 2) {
      LOG_DBG("PTX", "Skipping bulk token reserve (%u bytes) on a tight heap", static_cast<unsigned>(bulkBytes));
      return;
    }

    wordStyles.reserve(newCapacity);
    wordContinues.reserve(newCapacity);
    wordNoSpaceBefore.reserve(newCapacity);
    wordFocusBoundary.reserve(newCapacity);
  };

  if (auto breakOffsets = cjkCharacterBreakByteOffsets(word); !breakOffsets.empty()) {
    // CJK-heavy paragraphs can push hundreds of tiny tokens quickly when CSS toggles
    // inline styles. Reserve once up front to avoid repeated vector growth reallocations.
    ensureTokenCapacity(breakOffsets.size() + 1);
    bool firstToken = true;
    size_t tokenStart = 0;
    for (const size_t breakOffset : breakOffsets) {
      if (breakOffset <= tokenStart || breakOffset > word.size()) continue;
      const bool attach =
          firstToken ? effectiveAttachToPrevious : (!words.empty() && endsWithBreakableHyphen(words.back()));
      pushToken(word.substr(tokenStart, breakOffset - tokenStart), attach, firstToken ? effectiveNoSpaceBefore : true,
                /*focusBoundary=*/0);
      firstToken = false;
      tokenStart = breakOffset;
    }
    if (tokenStart < word.size()) {
      const bool attach =
          firstToken ? effectiveAttachToPrevious : (!words.empty() && endsWithBreakableHyphen(words.back()));
      pushToken(word.substr(tokenStart), attach, firstToken ? effectiveNoSpaceBefore : true, /*focusBoundary=*/0);
    }
    if (wordStartsRtl) {
      hasRtlWord = true;
    }
    return;
  }

  if (containsCjkBreakableCodepoint(word)) {
    pushToken(std::move(word), effectiveAttachToPrevious, effectiveNoSpaceBefore, /*focusBoundary=*/0);
    if (wordStartsRtl) {
      hasRtlWord = true;
    }
    return;
  }

  // Already-bold text should stay fully bold; focus splitting would make its suffix regular later.
  if (!this->focusReadingEnabled || (baseStyle & EpdFontFamily::BOLD) != 0) {
    // foo-bar and foo\xe2\x80\x94bar: break allowed after the visible hyphen or dash, text stays attached
    // when unbroken (continues + noSpaceBefore), which is how the focus-reading path below already
    // treats them (upstream 9dfa92ba2).
    if (auto breakOffsets = explicitHyphenBreakByteOffsets(word, effectiveAttachToPrevious); !breakOffsets.empty()) {
      ensureTokenCapacity(breakOffsets.size() + 1);
      bool firstToken = true;
      size_t tokenStart = 0;
      for (const size_t breakOffset : breakOffsets) {
        if (breakOffset <= tokenStart || breakOffset > word.size()) continue;
        pushToken(word.substr(tokenStart, breakOffset - tokenStart), firstToken ? effectiveAttachToPrevious : true,
                  firstToken ? effectiveNoSpaceBefore : true, /*focusBoundary=*/0);
        firstToken = false;
        tokenStart = breakOffset;
      }
      if (tokenStart < word.size()) {
        pushToken(word.substr(tokenStart), firstToken ? effectiveAttachToPrevious : true,
                  firstToken ? effectiveNoSpaceBefore : true, /*focusBoundary=*/0);
      }
      if (wordStartsRtl) {
        hasRtlWord = true;
      }
      return;
    }

    pushToken(std::move(word), effectiveAttachToPrevious, effectiveNoSpaceBefore, /*focusBoundary=*/0);
    if (wordStartsRtl) {
      hasRtlWord = true;
    }
    return;
  }

  // --- FOCUS READING LOGIC BELOW ---

  // Worst case: a segment boundary on each byte (highly punctuated UTF-8 text).
  ensureTokenCapacity(word.length());

  // Lambda helper to process and push individual sub-segments of the string
  // Use std::string_view to avoid heap allocations when slicing
  auto processSegment = [&](std::string_view segment, bool isWord, bool attach, bool noSpaceBefore) {
    if (!isWord) {
      // Punctuation and Numbers stay regular
      words.emplace_back(segment);
      wordStyles.push_back(baseStyle);
      wordContinues.push_back(attach);
      wordNoSpaceBefore.push_back(noSpaceBefore);
      wordFocusBoundary.push_back(0);
    } else {
      size_t charCount = 0;
      const unsigned char* countPtr = reinterpret_cast<const unsigned char*>(segment.data());
      const unsigned char* countEnd = countPtr + segment.length();

      while (countPtr < countEnd) {
        utf8NextCodepoint(&countPtr);
        charCount++;
      }

      // Target 45% for 1-bold at 4 chars and 3-bold at 7 chars with floor truncation
      constexpr size_t FOCUS_READING_PERCENT = 45;
      size_t targetBoldChars = (charCount * FOCUS_READING_PERCENT) / 100;
      targetBoldChars = std::clamp<size_t>(targetBoldChars, 1, 9);

      if (targetBoldChars >= charCount) {
        // Whole segment is bold - no suffix split needed
        words.emplace_back(segment);
        wordStyles.push_back(static_cast<EpdFontFamily::Style>(baseStyle | EpdFontFamily::BOLD));
        wordContinues.push_back(attach);
        wordNoSpaceBefore.push_back(noSpaceBefore);
        wordFocusBoundary.push_back(0);
      } else {
        countPtr = reinterpret_cast<const unsigned char*>(segment.data());
        for (size_t i = 0; i < targetBoldChars; ++i) {
          utf8NextCodepoint(&countPtr);
        }
        size_t splitByteOffset = countPtr - reinterpret_cast<const unsigned char*>(segment.data());

        // One token carrying the emphasis as a byte boundary, so the word stays whole for the
        // hyphenator and the line breaker. The renderer applies BOLD to bytes [0, splitByteOffset).
        words.emplace_back(segment);
        wordStyles.push_back(baseStyle);
        wordContinues.push_back(attach);
        wordNoSpaceBefore.push_back(noSpaceBefore);
        wordFocusBoundary.push_back(static_cast<uint8_t>(std::min<size_t>(splitByteOffset, 255)));
      }
    }
  };

  // Tokenize the string by alternating states (Word vs. Non-Word)
  const unsigned char* ptr = reinterpret_cast<const unsigned char*>(word.c_str());
  const unsigned char* end = ptr + word.length();

  const unsigned char* segmentStart = ptr;
  uint32_t firstCp = utf8NextCodepoint(&ptr);  // Consume the first char to determine initial state
  bool inWordSegment = isWordCharacter(firstCp);

  bool isFirstSegment = true;

  while (ptr < end) {
    const unsigned char* currentCpStart = ptr;
    uint32_t cp = utf8NextCodepoint(&ptr);
    bool isWordChar = isWordCharacter(cp);

    // Whenever the character type flips, slice off the segment we just completed and process it
    if (isWordChar != inWordSegment) {
      size_t segmentLen = currentCpStart - segmentStart;
      std::string_view segment(reinterpret_cast<const char*>(segmentStart), segmentLen);

      // Only the very first segment inherits the original attachToPrevious flag.
      // Every subsequent segment MUST attach=true so it glues seamlessly to the prefix.
      // Every subsequent segment glues seamlessly to the prefix. After a visible explicit-hyphen
      // character, continues=true + noSpaceBefore=true records a breakable attachment: it may wrap,
      // but when it stays on the line it receives kerning only, never a space or justification.
      const bool breakAfterPrev = !isFirstSegment && !words.empty() && endsWithBreakableHyphen(words.back());
      processSegment(segment, inWordSegment, isFirstSegment ? effectiveAttachToPrevious : true,
                     isFirstSegment ? effectiveNoSpaceBefore : breakAfterPrev);

      // Setup for the next segment
      segmentStart = currentCpStart;
      inWordSegment = isWordChar;
      isFirstSegment = false;
    }
  }

  // Process the final remaining segment
  size_t segmentLen = end - segmentStart;
  std::string_view segment(reinterpret_cast<const char*>(segmentStart), segmentLen);
  const bool breakAfterPrev = !isFirstSegment && !words.empty() && endsWithBreakableHyphen(words.back());
  processSegment(segment, inWordSegment, isFirstSegment ? effectiveAttachToPrevious : true,
                 isFirstSegment ? effectiveNoSpaceBefore : breakAfterPrev);
  if (wordStartsRtl) {
    hasRtlWord = true;
  }
}

void ParsedText::setRubyForWordAt(size_t index, const std::string& ruby) {
  if (index >= words.size()) return;
  if (rubyTexts.size() <= index) {
    rubyTexts.resize(words.size());
  }
  rubyTexts[index] = ruby;
}

void ParsedText::setRubyGroupAt(size_t startIndex, size_t count, const std::string& ruby) {
  if (startIndex >= words.size()) return;
  if (rubyTexts.size() <= startIndex) {
    rubyTexts.resize(words.size());
  }
  rubyTexts[startIndex] = ruby;
  for (size_t i = 1; i < count; i++) {
    size_t idx = startIndex + i;
    if (idx >= words.size()) break;
    if (rubyTexts.size() <= idx) {
      rubyTexts.resize(words.size());
    }
    rubyTexts[idx] = "";
    wordStyles[idx] =
        static_cast<EpdFontFamily::Style>(static_cast<uint8_t>(wordStyles[idx]) | EpdFontFamily::RUBY_CONTINUE);
    wordContinues[idx] = true;       // Prevent page breaker from splitting the Group Ruby!
    wordNoSpaceBefore[idx] = false;  // Ensure allowsBreak returns false!
  }
}

void ParsedText::ensureRubyCapacity() {
  // No-op: rubyTexts is a std::deque (chunked growth, no capacity to pre-reserve
  // and no large contiguous reallocation to avoid). Kept for call-site stability.
}

int ParsedText::resolveFirstLineIndent(const bool isFirstLine, const GfxRenderer& renderer, const int fontId) const {
  if (firstLineConsumed || !isFirstLine || !isNaturalAlign) {
    return 0;
  }
  if (blockStyle.textIndentDefined) {
    if (blockStyle.textIndent < 0 || !extraParagraphSpacing) {
      return blockStyle.textIndent;
    }
    return 0;
  }
  if (!extraParagraphSpacing) {
    return renderer.getSpaceWidth(fontId, EpdFontFamily::REGULAR) * 3;
  }
  return 0;
}
// Consumes data to minimize memory usage
void ParsedText::layoutAndExtractLines(const GfxRenderer& renderer, const int fontId, const uint16_t viewportWidth,
                                       const std::function<void(std::unique_ptr<TextBlock>)>& processLine,
                                       const bool includeLastLine, const int justifyThresholdChars) {
  if (words.empty()) {
    return;
  }

  // Per-paragraph RTL auto-detection: only when CSS/HTML didn't explicitly set direction.
  // Explicit dir="ltr" must be respected and not overridden by content heuristic.
  if (!blockStyle.directionDefined && hasRtlWord) {
    // Check the first few words for RTL letter codepoints (no heap allocation).
    const size_t wordsToScan = std::min(words.size(), RTL_PARAGRAPH_PROBE_WORDS);
    for (size_t i = 0; i < wordsToScan; ++i) {
      if (BidiUtils::startsWithRtl(words[i].c_str(), BidiUtils::RTL_PARAGRAPH_PROBE_DEPTH)) {
        blockStyle.isRtl = true;
        break;
      }
    }
  }

  // Ensure SD card font glyph metrics are loaded before measuring word widths.
  // For flash-based fonts isSdCardFont() returns false and this block is skipped
  // entirely — no heap allocation. For SD card fonts this reads glyph metadata
  // (advanceX only, no bitmaps) for all unique codepoints in this paragraph so
  // that calculateWordWidths() can measure text without on-demand SD I/O.
  if (renderer.isSdCardFont(fontId)) {
    // Style mask: only ask the SD font to load advances for styles actually
    // used in this paragraph. Style index is the low two bits (regular/bold/
    // italic/bold-italic); the underline bit is irrelevant to advance metrics.
    uint8_t styleMask = 0;
    for (size_t i = 0; i < wordStyles.size(); ++i) {
      const auto s = wordStyles[i];
      styleMask |= static_cast<uint8_t>(1u << (static_cast<uint8_t>(s) & 0x03));
      // A Focus Reading word carries its bold prefix as a byte boundary, not a
      // style, so the bold face it paints with would otherwise go unloaded.
      if (wordFocusBoundary[i] != 0) {
        styleMask |= static_cast<uint8_t>(1u << ((static_cast<uint8_t>(s) | EpdFontFamily::BOLD) & 0x03));
      }
    }
    if (styleMask == 0) styleMask = 0x01;  // defensive: regular only
    // includeHyphen is UNCONDITIONALLY true, and used to be this flag. Both
    // breakers can emit '-': the total-fit one still splits a word too wide to
    // fit a line even on its own (its pre-pass, computeLineBreaks below). While
    // the flag was frozen at 1 that distinction could not be reached; unfreezing
    // it made `false` reachable for the first time, and with it a hyphen whose
    // advance is absent from the table -- so getTextAdvanceX would fall to an
    // on-demand SD read mid-layout, and SdCardFont loads measure-kern rows only
    // for the codepoints handed to buildAdvanceTable, so a hyphen-terminated
    // line could measure without a kern drawText then applies. It is one glyph.
    renderer.ensureSdCardFontReady(fontId, words, /*includeHyphen=*/true, styleMask);
  }

  // Automatic justification (owner ruling 2026-08-23, replacing the Text
  // Alignment setting): a block that asks to be justified keeps it only when
  // its OWN measure is wide enough to justify well. viewportWidth here is this
  // block's measure -- the page viewport already reduced by the block's
  // margins and padding at the call site -- so a blockquote or a table cell
  // decides for itself and can come out ragged on a page whose body text is
  // justified. The first line's text-indent is deliberately not subtracted:
  // the body measure is what the paragraph is set to, not its opening line.
  //
  // Idempotent by construction. The demotion only ever reads Justify and only
  // ever writes Left/Right, and the paginator calls this method repeatedly on
  // one block as it fills successive pages, always with the same measure and
  // font -- so the second call sees Left, matches nothing, and no block can
  // oscillate between pages. See AutoJustify.h for the threshold and its
  // source, the ladder the Justified Text settings row offers, and
  // docs/auto-justification.md for the measurement method.
  // Automatic line breaking needs this block's own characters-per-line, and the
  // only place it is measured is inside the justification decision below. Zero
  // means "not measured", which resolveAutomatic reads as "no claim that
  // hyphens would help" -- the correct answer for a block that never asked to
  // be justified, since those are exactly the blocks it leaves alone.
  int charsPerLineEstimate = 0;
  if (blockStyle.alignment == CssTextAlign::Justify) {
    const int alphabetPx = measureLowercaseAlphabet(renderer, fontId);
    charsPerLineEstimate = autojustify::charsPerLine(viewportWidth, alphabetPx);
    if (!autojustify::shouldJustify(viewportWidth, alphabetPx, justifyThresholdChars)) {
      blockStyle.alignment = blockStyle.isRtl ? CssTextAlign::Right : CssTextAlign::Left;
      // The reader sees a ragged edge in a book that asked to be justified and
      // has no way to find out why. Record the narrowest measure responsible --
      // the note quotes that character count, which is the whole argument.
      booknotes::current().raiseWithCharsPerLine(
          booknotes::Note::JustificationDemoted,
          static_cast<uint16_t>(autojustify::charsPerLine(viewportWidth, alphabetPx)));
    }
    // One line per distinct (measure, face) rather than one per block: a page
    // holds dozens of blocks at the same measure and the repeat says nothing.
    // The comparison keeps the statics live at LOG_LEVEL 1, where LOG_DBG is
    // empty and a write-only static would warn.
    // The THRESHOLD joins the key, not just the measure and the face: it is a
    // settings row now, and a run that changed it would otherwise print one
    // line for the old value and stay silent about the new one -- which is
    // exactly the reading a headless A/B of this feature depends on.
    static int lastLoggedMeasure = -1;
    static int lastLoggedAlphabet = -1;
    static int lastLoggedThreshold = -1;
    if (viewportWidth != lastLoggedMeasure || alphabetPx != lastLoggedAlphabet ||
        justifyThresholdChars != lastLoggedThreshold) {
      lastLoggedMeasure = viewportWidth;
      lastLoggedAlphabet = alphabetPx;
      lastLoggedThreshold = justifyThresholdChars;
      LOG_DBG("PTX", "auto-justify: measure %u px, alphabet %d px, ~%d chars/line, threshold %d -> %s", viewportWidth,
              alphabetPx, autojustify::charsPerLine(viewportWidth, alphabetPx), justifyThresholdChars,
              blockStyle.alignment == CssTextAlign::Justify ? "justified" : "ragged");
    }
  }

  isNaturalAlign =
      blockStyle.alignment == CssTextAlign::Justify ||
      (blockStyle.isRtl ? blockStyle.alignment == CssTextAlign::Right : blockStyle.alignment == CssTextAlign::Left);

  const int pageWidth = viewportWidth;
  auto wordWidths = calculateWordWidths(renderer, fontId);

  // The flag selects an ALGORITHM, not a glyph. Routed through linebreak:: so
  // the mapping from the stored byte to the breaker has one definition and a
  // test that fails if anyone re-points it -- see lib/Epub/Epub/LineBreakMode.h
  // for why the two are coupled to one flag at all.
  // Automatic resolves HERE and not at the settings row, because its whole
  // question is about this block: its measure, its face, and whether it is
  // still justified after auto-justification demoted what it could. A block
  // that came out ragged, or that is wide enough to justify cleanly on its
  // own, sets whole words. See LineBreakMode.h for the bar and its sources.
  const bool blockIsJustified = blockStyle.alignment == CssTextAlign::Justify;
  const linebreak::Mode breaker = linebreak::resolvedMode(hyphenationEnabled, blockIsJustified, charsPerLineEstimate);
  if (linebreak::isAutomatic(hyphenationEnabled)) {
    // Same one-line-per-distinct-configuration guard as the auto-justify log
    // above, and for the same reason: a page holds dozens of blocks and the
    // repeat says nothing.
    static int lastAutoChars = -1;
    static bool lastAutoJustified = false;
    if (charsPerLineEstimate != lastAutoChars || blockIsJustified != lastAutoJustified) {
      lastAutoChars = charsPerLineEstimate;
      lastAutoJustified = blockIsJustified;
      LOG_DBG("PTX", "auto-hyphen: %s, ~%d chars/line, bound %d -> %s", blockIsJustified ? "justified" : "ragged",
              charsPerLineEstimate, linebreak::HELPFUL_MAX_CHARS,
              linebreak::splitsWordsAtLineEnds(breaker) ? "hyphenated" : "whole words");
    }
  }

  std::vector<size_t> lineBreakIndices;
  // Set by computeKnuthPlassLineBreaks only when IT chose this call's lines;
  // every other breaker's lines are painted stretch-only, as before.
  shrinkJustify_ = false;
  if (linebreak::splitsWordsAtLineEnds(breaker)) {
    // A JUSTIFIED block that would hyphenate is set by Knuth-Plass total fit
    // (owner ruling 2026-09-26, "go with k-p"; KnuthPlassBreaker.h and
    // docs/knuth-plass-line-breaking-2026-09-25.md). blockIsJustified is read
    // AFTER automatic justification, so a block the measure demoted to ragged
    // keeps the greedy breaker and its ragged hyphen gate, unchanged. Greedy
    // is also the fallback whenever Knuth-Plass declines or cannot allocate.
    if (!blockIsJustified || !computeKnuthPlassLineBreaks(renderer, fontId, pageWidth, wordWidths, lineBreakIndices)) {
      // Use greedy layout that can split words mid-loop when a hyphenated prefix fits.
      lineBreakIndices =
          computeHyphenatedLineBreaks(renderer, fontId, pageWidth, wordWidths, wordContinues, wordNoSpaceBefore);
    }
  } else {
    // Total-fit: minimizes the sum of squared trailing slack over the whole
    // paragraph. Whole words only, apart from its own pre-pass on a word too
    // wide to fit a line even alone.
    lineBreakIndices = computeLineBreaks(renderer, fontId, pageWidth, wordWidths, wordContinues, wordNoSpaceBefore);
  }
  const size_t lineCount = includeLastLine ? lineBreakIndices.size() : lineBreakIndices.size() - 1;

  for (size_t i = 0; i < lineCount; ++i) {
    extractLine(i, pageWidth, wordWidths, wordContinues, wordNoSpaceBefore, lineBreakIndices, processLine, renderer,
                fontId);
  }

  // Remove consumed words so size() reflects only remaining words
  if (lineCount > 0) {
    firstLineConsumed = true;

    const size_t consumed = lineBreakIndices[lineCount - 1];
    words.erase(words.begin(), words.begin() + consumed);
    wordStyles.erase(wordStyles.begin(), wordStyles.begin() + consumed);
    wordContinues.erase(wordContinues.begin(), wordContinues.begin() + consumed);
    wordNoSpaceBefore.erase(wordNoSpaceBefore.begin(), wordNoSpaceBefore.begin() + consumed);
    wordFocusBoundary.erase(wordFocusBoundary.begin(), wordFocusBoundary.begin() + consumed);
    wordSourceStart.erase(wordSourceStart.begin(), wordSourceStart.begin() + consumed);
    wordHyphenInserted.erase(wordHyphenInserted.begin(), wordHyphenInserted.begin() + consumed);
    if (!rubyTexts.empty()) {
      const size_t rtConsumed = std::min(consumed, rubyTexts.size());
      rubyTexts.erase(rubyTexts.begin(), rubyTexts.begin() + rtConsumed);
    }
  }
}

// The first word of a line may have its ruby characters wider than the word (the base text). In that case, we need to
// move the base text to the right a bit so that ruby text doesn't overflow the left border, and it is still centered
// over the base text. This function calculates how much we need to move the base text to the right.
int ParsedText::calculateRubyExtraStartOffset(const size_t wordIdx, const size_t maxWordIdx,
                                              const GfxRenderer& renderer, const int fontId) const {
  if (rubyTexts.empty() || wordIdx >= rubyTexts.size() || rubyTexts[wordIdx].empty() ||
      (wordStyles[wordIdx] & EpdFontFamily::RUBY_CONTINUE) != 0) {
    return 0;
  }

  size_t groupWordCount = 1;
  while (wordIdx + groupWordCount < maxWordIdx &&
         (wordStyles[wordIdx + groupWordCount] & EpdFontFamily::RUBY_CONTINUE) != 0) {
    groupWordCount++;
  }
  int groupActualWidth = 0;
  for (size_t k = 0; k < groupWordCount; ++k) {
    groupActualWidth += measureWordWidth(renderer, fontId, words[wordIdx + k], wordStyles[wordIdx + k]);
  }
  const int rubyWidth = renderer.getTextAdvanceX(fontId, rubyTexts[wordIdx].c_str(), EpdFontFamily::SUP);
  if (rubyWidth <= groupActualWidth) {
    return 0;
  }

  // The ruby extends past the first base character by 1 unit (1 / 2M of the difference).
  // At the start of a line there is no preceding character to absorb overhang, so this
  // 1 unit must be reserved as a visual indent so ruby does not overflow the left margin.
  return (rubyWidth - groupActualWidth) / (2 * static_cast<int>(groupWordCount));
}

// The last ruby group on a line may have its ruby characters wider than the group's base text.
// The right unit of overhang protrudes past the last base character. This function returns
// the amount of right-margin space that must be reserved so the ruby does not overflow the right
// border. It mirrors calculateRubyExtraStartOffset.
int ParsedText::calculateRubyExtraEndOffset(const size_t lineStartIdx, const size_t lineBreakIdx,
                                            const GfxRenderer& renderer, const int fontId) const {
  if (rubyTexts.empty() || lineBreakIdx == 0 || lineStartIdx >= lineBreakIdx) {
    return 0;
  }

  // Walk backwards from the last word to find the leader of the last ruby group on the line.
  size_t leaderIdx = lineBreakIdx - 1;
  while (leaderIdx > lineStartIdx && (wordStyles[leaderIdx] & EpdFontFamily::RUBY_CONTINUE) != 0) {
    leaderIdx--;
  }

  // leaderIdx must be a ruby group leader (non-empty ruby, no RUBY_CONTINUE flag).
  if (leaderIdx >= rubyTexts.size() || rubyTexts[leaderIdx].empty() ||
      (wordStyles[leaderIdx] & EpdFontFamily::RUBY_CONTINUE) != 0) {
    return 0;
  }

  // Measure the group.
  int groupActualWidth = 0;
  for (size_t k = leaderIdx; k < lineBreakIdx; ++k) {
    groupActualWidth += measureWordWidth(renderer, fontId, words[k], wordStyles[k]);
  }
  const int rubyWidth = renderer.getTextAdvanceX(fontId, rubyTexts[leaderIdx].c_str(), EpdFontFamily::SUP);
  if (rubyWidth <= groupActualWidth) {
    return 0;
  }

  const int m = static_cast<int>(lineBreakIdx - leaderIdx);
  const int delta = rubyWidth - groupActualWidth;
  return delta - (delta * (2 * m - 1)) / (2 * m);
}

std::vector<uint16_t> ParsedText::calculateWordWidths(const GfxRenderer& renderer, const int fontId) {
  std::vector<uint16_t> wordWidths;
  wordWidths.reserve(words.size());

  for (size_t i = 0; i < words.size(); ++i) {
    wordWidths.push_back(measureFocusWordWidth(renderer, fontId, words[i], wordStyles[i], wordFocusBoundary[i]));
  }

  // Adjust widths for ruby groups to comply with JLReq standards
  if (!rubyTexts.empty()) {
    struct RubyGroupInfo {
      size_t start;
      size_t count;
      int baseWidth;
      int rubyWidth;
      int leftStickOut;
      int rightStickOut;
      int firstCharWidth;
      int lastCharWidth;
    };

    std::vector<RubyGroupInfo> groups;
    for (size_t i = 0; i < words.size(); ++i) {
      if (i < rubyTexts.size() && !rubyTexts[i].empty() && (wordStyles[i] & EpdFontFamily::RUBY_CONTINUE) == 0) {
        RubyGroupInfo g;
        g.start = i;
        g.baseWidth = wordWidths[i];
        g.count = 1;
        while (i + g.count < words.size() && (wordStyles[i + g.count] & EpdFontFamily::RUBY_CONTINUE) != 0) {
          g.baseWidth += wordWidths[i + g.count];
          g.count++;
        }
        g.rubyWidth = renderer.getTextAdvanceX(fontId, rubyTexts[i].c_str(), EpdFontFamily::SUP);

        const int delta = g.rubyWidth - g.baseWidth;
        if (delta > 0) {
          const int totalUnits = 2 * static_cast<int>(g.count);
          g.leftStickOut = delta / totalUnits;
          g.rightStickOut = delta - (delta * (totalUnits - 1)) / totalUnits;
        } else {
          g.leftStickOut = 0;
          g.rightStickOut = 0;
        }

        std::string firstChar;
        std::string lastChar;
        utf8AppendCodepoint(firstCodepoint(rubyTexts[i]), firstChar);
        utf8AppendCodepoint(lastCodepoint(rubyTexts[i]), lastChar);
        g.firstCharWidth = renderer.getTextAdvanceX(fontId, firstChar.c_str(), EpdFontFamily::SUP);
        g.lastCharWidth = renderer.getTextAdvanceX(fontId, lastChar.c_str(), EpdFontFamily::SUP);

        groups.push_back(g);
        i += g.count - 1;
      }
    }

    // Adjust widths based on adjacent characters and group-to-group spacing (upstream ad53eb645: Chromium's
    // ruby-align: space-around and ruby-overhang: auto).
    for (size_t gIdx = 0; gIdx < groups.size(); ++gIdx) {
      const auto& g = groups[gIdx];
      const size_t nextIdx = g.start + g.count;
      const int delta = g.rubyWidth - g.baseWidth;

      // 1. Spacing between base characters inside the group (if M >= 2 and ruby is wider)
      if (g.count >= 2 && delta > 0) {
        const int totalUnits = 2 * static_cast<int>(g.count);
        int prevCumulative = g.leftStickOut;
        for (size_t k = 0; k + 1 < g.count; ++k) {
          const int targetUnits = 1 + 2 * (static_cast<int>(k) + 1);
          const int nextCumulative = (delta * targetUnits) / totalUnits;
          wordWidths[g.start + k] += (nextCumulative - prevCumulative);
          prevCumulative = nextCumulative;
        }
      }

      const bool prevIsAdjacentRuby = (gIdx > 0 && groups[gIdx - 1].start + groups[gIdx - 1].count == g.start);
      const bool nextIsAdjacentRuby = (gIdx + 1 < groups.size() && groups[gIdx + 1].start == nextIdx);

      // 2. Preceding character (left overhang into regular text). Chromium would allow half the preceding word;
      // a quarter keeps two wide annotations either side of one half-width letter from touching (upstream's note).
      if (g.start > 0 && !prevIsAdjacentRuby && g.leftStickOut > 0) {
        const int maxLeftOverhang = std::min(g.firstCharWidth / 2, wordWidths[g.start - 1] / 4);
        if (g.leftStickOut > maxLeftOverhang) {
          wordWidths[g.start - 1] += (g.leftStickOut - maxLeftOverhang);
        }
      }

      // 3. Succeeding character (adjacent ruby collision or right overhang into regular text)
      if (nextIdx < words.size()) {
        if (nextIsAdjacentRuby) {
          const int collision = g.rightStickOut + groups[gIdx + 1].leftStickOut;
          if (collision > 0) {
            wordWidths[g.start + g.count - 1] += collision;
          }
        } else if (g.rightStickOut > 0) {
          const int maxRightOverhang = std::min(g.lastCharWidth / 2, wordWidths[nextIdx] / 4);
          if (g.rightStickOut > maxRightOverhang) {
            wordWidths[g.start + g.count - 1] += (g.rightStickOut - maxRightOverhang);
          }
        }
      }
    }
  }

  return wordWidths;
}

std::vector<size_t> ParsedText::computeLineBreaks(const GfxRenderer& renderer, const int fontId, const int pageWidth,
                                                  std::vector<uint16_t>& wordWidths, std::vector<bool>& continuesVec,
                                                  std::vector<bool>& noSpaceBeforeVec) {
  if (words.empty()) {
    return {};
  }

  const int firstLineIndent = resolveFirstLineIndent(true, renderer, fontId);

  // Ensure any word that would overflow even as the first entry on a line is split using fallback hyphenation.
  for (size_t i = 0; i < wordWidths.size(); ++i) {
    // First word needs to fit in reduced width if there's an indent
    const int effectiveWidth = i == 0 ? pageWidth - firstLineIndent : pageWidth;
    while (wordWidths[i] > effectiveWidth) {
      if (!hyphenateWordAtIndex(i, effectiveWidth, renderer, fontId, wordWidths, /*allowFallbackBreaks=*/true)) {
        break;
      }
    }
  }

  const size_t totalWordCount = words.size();

  // DP table to store the minimum badness (cost) of lines starting at index i
  std::vector<int> dp(totalWordCount);
  // 'ans[i]' stores the index 'j' of the *last word* in the optimal line starting at 'i'
  std::vector<size_t> ans(totalWordCount);

  // Base Case
  dp[totalWordCount - 1] = 0;
  ans[totalWordCount - 1] = totalWordCount - 1;

  for (int i = totalWordCount - 2; i >= 0; --i) {
    int currlen = 0;
    dp[i] = MAX_COST;

    // First line has reduced width due to text-indent
    const int effectivePageWidth = i == 0 ? pageWidth - firstLineIndent : pageWidth;

    for (size_t j = i; j < totalWordCount; ++j) {
      // Add space before word j, unless it's the first word on the line or a continuation
      int gap = 0;
      if (j > static_cast<size_t>(i) && continuesVec[j]) {
        // Attached and breakable-attached boundaries both use kerning when kept on one line.
        gap = renderer.getKerning(fontId, lastCodepoint(words[j - 1]), firstCodepoint(words[j]), wordStyles[j - 1]);
      } else if (j > static_cast<size_t>(i) && noSpaceBeforeVec[j]) {
        gap = 0;
      } else if (j > static_cast<size_t>(i)) {
        gap = wordSpace(renderer, fontId, words[j - 1], words[j], static_cast<long>(j), wordStyles, continuesVec,
                        noSpaceBeforeVec);
      }

      // Calculate extraStartOffset for the first word on the line (i) (protect left margin)
      const int extraStartOffset =
          (j == static_cast<size_t>(i)) ? calculateRubyExtraStartOffset(i, totalWordCount, renderer, fontId) : 0;

      currlen += wordWidths[j] + gap + (j == static_cast<size_t>(i) ? extraStartOffset : 0);

      if (currlen > effectivePageWidth) {
        break;
      }

      // A normal continuation is unbreakable. continues=true + noSpaceBefore=true is the compact
      // breakable-attachment state used after explicit hyphen characters.
      if (j + 1 < totalWordCount && !TokenBoundary::allowsBreak(continuesVec[j + 1], noSpaceBeforeVec[j + 1])) {
        continue;
      }

      // Cannot break before a dash token — the dash hangs with the word before it
      // (see startsWithLineForbiddenDash).
      if (j + 1 < totalWordCount && startsWithLineForbiddenDash(words[j + 1])) {
        continue;
      }

      const int extraEndOffset = calculateRubyExtraEndOffset(i, j + 1, renderer, fontId);

      if (currlen + extraEndOffset > effectivePageWidth) {
        continue;  // Cannot split here as it would overflow the right margin
      }

      int cost;
      if (j == totalWordCount - 1) {
        cost = 0;  // Last line
      } else {
        const int remainingSpace = effectivePageWidth - currlen;
        // Use long long for the square to prevent overflow
        const long long cost_ll = static_cast<long long>(remainingSpace) * remainingSpace + dp[j + 1];

        if (cost_ll > MAX_COST) {
          cost = MAX_COST;
        } else {
          cost = static_cast<int>(cost_ll);
        }
      }

      // Favor longer lines when line-breaking costs are equal, to avoid unnecessary short lines in Chinese and Japanese
      // text.
      if (cost <= dp[i]) {
        dp[i] = cost;
        ans[i] = j;  // j is the index of the last word in this optimal line
      }
    }

    // Handle oversized word: if no valid configuration found, force single-word line
    // This prevents cascade failure where one oversized word breaks all preceding words
    if (dp[i] == MAX_COST) {
      ans[i] = i;  // Just this word on its own line
      // Inherit cost from next word to allow subsequent words to find valid configurations
      if (i + 1 < static_cast<int>(totalWordCount)) {
        dp[i] = dp[i + 1];
      } else {
        dp[i] = 0;
      }
    }
  }

  // Stores the index of the word that starts the next line (last_word_index + 1)
  std::vector<size_t> lineBreakIndices;
  size_t currentWordIndex = 0;

  while (currentWordIndex < totalWordCount) {
    size_t nextBreakIndex = ans[currentWordIndex] + 1;

    // Safety check: prevent infinite loop if nextBreakIndex doesn't advance
    if (nextBreakIndex <= currentWordIndex) {
      // Force advance by at least one word to avoid infinite loop
      nextBreakIndex = currentWordIndex + 1;
    }

    lineBreakIndices.push_back(nextBreakIndex);
    currentWordIndex = nextBreakIndex;
  }

  return lineBreakIndices;
}

bool ParsedText::computeKnuthPlassLineBreaks(const GfxRenderer& renderer, const int fontId, const int pageWidth,
                                             std::vector<uint16_t>& wordWidths, std::vector<size_t>& lineBreakIndices) {
  kpbreak::Config cfg;
#ifdef CROSSPOINT_KNUTH_PLASS_TUNABLE
  auto& tune = kpbreak::tuning();
  if (!tune.enabled) return false;
  cfg.allocLimitBytes = tune.allocLimitBytes;
  cfg.windowPositions = tune.windowPositions;
  cfg.windowTokens = tune.windowTokens;
  tune.attempts++;
#endif
  if (words.empty()) return false;
  // Ruby widens its base's first and last tokens by overlaps that depend on
  // where the line breaks (computeLineBreaks' extraStartOffset/extraEndOffset).
  // The model has no term for that, so a ruby block keeps the greedy breaker.
  for (const auto& rt : rubyTexts) {
    if (!rt.empty()) return false;
  }

  cfg.measure = pageWidth;
  cfg.firstLineIndent = resolveFirstLineIndent(true, renderer, fontId);
  cfg.spaceAdvance = renderer.getSpaceAdvance(fontId, 'n', 'n', EpdFontFamily::REGULAR);
  // An SD font loads metrics only for the styles a paragraph USES, so a
  // paragraph with no regular word reads a regular space of 0 -- and the
  // breaker refused it as Invalid, silently handing every all-italic or
  // all-bold SD-font paragraph to greedy (found 2026-09-26 while testing
  // shrink on styled Albo). The unit is then the paragraph's own style's space.
  if (cfg.spaceAdvance <= 0) cfg.spaceAdvance = renderer.getSpaceAdvance(fontId, 'n', 'n', wordStyles.front());
#ifdef CROSSPOINT_KNUTH_PLASS_TUNABLE
  cfg.shrink = tune.shrink;
#endif

  const KnuthPlassModel model{renderer,          fontId,           words, wordStyles, wordWidths, wordContinues,
                              wordNoSpaceBefore, wordFocusBoundary};
  std::vector<kpbreak::Cut> cuts;
  kpbreak::Stats stats;
  const kpbreak::Result result = kpbreak::breakParagraph(model, cfg, cuts, &stats);
#ifdef CROSSPOINT_KNUTH_PLASS_TUNABLE
  tune.lastResult = result;
  tune.lastStats = stats;
#endif
  if (result != kpbreak::Result::Ok) {
    // An allocation failure, or no path (an unbreakable run past the token
    // window). Uncommon on body text, so logged every time.
    LOG_DBG("PTX", "knuth-plass declined (%d) on %u tokens, greedy instead", static_cast<int>(result),
            static_cast<unsigned>(words.size()));
    return false;
  }

  // The breaker let a line shrink by at most (its gaps) x (its smallest gap
  // cap), so the rounded-up share ceil(N / gaps) extractLine paints on every
  // gap never exceeds any gap's own cap. extractLine recomputes that smallest
  // cap per line (lineShrinkCap) the same way KnuthPlassModel::gapShrinkCap does.
  shrinkJustify_ = cfg.shrink;

  // Split the chosen words, LAST cut first, so every earlier cut's token index
  // is still the one the breaker saw. A token cut twice (a word longer than a
  // line) is split at its later offset first; its prefix then still begins at
  // byte 0 and the earlier offset still names the same byte.
  for (size_t c = cuts.size(); c-- > 0;) {
    const kpbreak::Cut& cut = cuts[c];
    if (cut.offset == 0) continue;
    const size_t w = cut.word;
    const uint16_t prefixWidth =
        measureWordWidth(renderer, fontId, words[w].substr(0, cut.offset), wordStyles[w], cut.hyphen);
    splitWordAt(w, cut.offset, cut.hyphen, prefixWidth, renderer, fontId, wordWidths);
  }

  // Cut -> "index of the token that starts the next line", after the splits:
  // every split before a cut shifts it right by one.
  lineBreakIndices.clear();
  lineBreakIndices.reserve(cuts.size());
  size_t shift = 0;
  for (const kpbreak::Cut& cut : cuts) {
    if (cut.offset > 0) {
      lineBreakIndices.push_back(cut.word + shift + 1);
      shift++;
    } else {
      lineBreakIndices.push_back(cut.word + shift);
    }
  }
  return true;
}

// Builds break indices while opportunistically splitting the word that would overflow the current line.
std::vector<size_t> ParsedText::computeHyphenatedLineBreaks(const GfxRenderer& renderer, const int fontId,
                                                            const int pageWidth, std::vector<uint16_t>& wordWidths,
                                                            std::vector<bool>& continuesVec,
                                                            std::vector<bool>& noSpaceBeforeVec) {
  const int firstLineIndent = resolveFirstLineIndent(true, renderer, fontId);

  std::vector<size_t> lineBreakIndices;
  size_t currentIndex = 0;
  bool isFirstLine = !firstLineConsumed;

  while (currentIndex < wordWidths.size()) {
    const size_t lineStart = currentIndex;
    int lineWidth = 0;

    // First line has reduced width due to text-indent
    const int effectivePageWidth = isFirstLine ? pageWidth - firstLineIndent : pageWidth;

    // Consume as many words as possible for current line, splitting when prefixes fit
    while (currentIndex < wordWidths.size()) {
      const bool isFirstWord = currentIndex == lineStart;
      int spacing = 0;
      if (!isFirstWord && continuesVec[currentIndex]) {
        // Attached and breakable-attached boundaries both use kerning when kept on one line.
        spacing = renderer.getKerning(fontId, lastCodepoint(words[currentIndex - 1]),
                                      firstCodepoint(words[currentIndex]), wordStyles[currentIndex - 1]);
      } else if (!isFirstWord && noSpaceBeforeVec[currentIndex]) {
        spacing = 0;
      } else if (!isFirstWord) {
        spacing = wordSpace(renderer, fontId, words[currentIndex - 1], words[currentIndex],
                            static_cast<long>(currentIndex), wordStyles, continuesVec, noSpaceBeforeVec);
      }
      const int candidateWidth = spacing + wordWidths[currentIndex];

      // Word fits on current line
      if (lineWidth + candidateWidth <= effectivePageWidth) {
        lineWidth += candidateWidth;
        ++currentIndex;
        continue;
      }

      // Word would overflow — try to split based on hyphenation points
      const int availableWidth = effectivePageWidth - lineWidth - spacing;
      const bool allowFallbackBreaks = isFirstWord;  // Only for first word on line

      // Ragged right (any non-justified alignment): hyphenation is only a
      // RESCUE against a conspicuously short line. Once the line has reached
      // linebreak::RAGGED_HYPHEN_GATE_PCT of the measure the ragged edge is
      // accepted and the word moves down whole; under it (and always for an
      // oversized first word, where lineWidth is 0) the split logic runs
      // exactly as for justified text.
      //
      // The gate and the 2026-08-27 sweep that kept it at 70 are in
      // LineBreakMode.h. This read `lineWidth * 10 >= effectivePageWidth * 7`;
      // the x100 form is that same comparison scaled by ten on BOTH sides, so
      // it is exact and not merely equivalent at the default.
      const bool raggedSkipsHyphen = blockStyle.alignment != CssTextAlign::Justify && !isFirstWord &&
                                     lineWidth * 100 >= effectivePageWidth * linebreak::raggedHyphenGatePct();

      if (!raggedSkipsHyphen && availableWidth > 0 &&
          hyphenateWordAtIndex(currentIndex, availableWidth, renderer, fontId, wordWidths, allowFallbackBreaks)) {
        // Prefix now fits; append it to this line and move to next line
        lineWidth += spacing + wordWidths[currentIndex];
        ++currentIndex;
        break;
      }

      // Could not split: force at least one word per line to avoid infinite loop
      if (currentIndex == lineStart) {
        lineWidth += candidateWidth;
        ++currentIndex;
      }
      break;
    }

    // Don't break before a continuation word (e.g., orphaned "?" after "question").
    // Backtrack to the start of the continuation group so the whole group moves to the next line.
    // A dash-initial token (spaced em/en dash) is treated the same way: the dash must not
    // start a line, so the word before it backs off and the pair travels down together
    // (see startsWithLineForbiddenDash).
    while (currentIndex > lineStart + 1 && currentIndex < wordWidths.size() &&
           (!TokenBoundary::allowsBreak(continuesVec[currentIndex], noSpaceBeforeVec[currentIndex]) ||
            (currentIndex < words.size() && startsWithLineForbiddenDash(words[currentIndex])))) {
      --currentIndex;
    }

    lineBreakIndices.push_back(currentIndex);
    isFirstLine = false;
  }

  return lineBreakIndices;
}

// Splits words[wordIndex] into prefix (adding a hyphen only when needed) and remainder when a legal breakpoint fits the
// available width.
bool ParsedText::hyphenateWordAtIndex(const size_t wordIndex, const int availableWidth, const GfxRenderer& renderer,
                                      const int fontId, std::vector<uint16_t>& wordWidths,
                                      const bool allowFallbackBreaks) {
  // Guard against invalid indices or zero available width before attempting to split.
  if (availableWidth <= 0 || wordIndex >= words.size()) {
    return false;
  }

  const std::string& word = words[wordIndex];
  const auto style = wordStyles[wordIndex];
  const uint8_t focusBoundary = wordFocusBoundary[wordIndex];

  // Collect candidate breakpoints (byte offsets and hyphen requirements). Focus emphasis is a byte
  // annotation, so the hyphenator sees the whole word and every legal break is reachable.
  // Hangul breaks come first so they win a tie against a hyphenated break at the same width.
  const auto breakInfos = wordBreakCandidates(word, allowFallbackBreaks);
  if (breakInfos.empty()) {
    return false;
  }

  size_t chosenOffset = 0;
  int chosenWidth = -1;
  bool chosenNeedsHyphen = true;

  // Iterate over each legal breakpoint and retain the widest prefix that still fits.
  for (const auto& info : breakInfos) {
    const size_t offset = info.byteOffset;
    if (offset == 0 || offset >= word.size()) {
      continue;
    }

    const bool needsHyphen = info.requiresInsertedHyphen;
    const int prefixWidth = measureFocusWordWidth(renderer, fontId, word.substr(0, offset), style,
                                                  focusBoundaryBefore(focusBoundary, offset), needsHyphen);
    if (prefixWidth > availableWidth || prefixWidth <= chosenWidth) {
      continue;  // Skip if too wide or not an improvement
    }

    chosenWidth = prefixWidth;
    chosenOffset = offset;
    chosenNeedsHyphen = needsHyphen;
  }

  if (chosenWidth < 0) {
    // No hyphenation point produced a prefix that fits in the remaining space.
    return false;
  }

  splitWordAt(wordIndex, chosenOffset, chosenNeedsHyphen, static_cast<uint16_t>(chosenWidth), renderer, fontId,
              wordWidths);
  return true;
}

void ParsedText::splitWordAt(const size_t wordIndex, const size_t chosenOffset, const bool chosenNeedsHyphen,
                             const uint16_t prefixWidth, const GfxRenderer& renderer, const int fontId,
                             std::vector<uint16_t>& wordWidths) {
  const auto style = wordStyles[wordIndex];
  // Split the word at the selected breakpoint and append a hyphen if required.
  std::string remainder = words[wordIndex].substr(chosenOffset);
  words[wordIndex].resize(chosenOffset);
  if (chosenNeedsHyphen) {
    words[wordIndex].push_back('-');
  }

  // Insert the remainder word (with matching style and continuation flag) directly after the prefix.
  words.insert(words.begin() + wordIndex + 1, remainder);
  wordStyles.insert(wordStyles.begin() + wordIndex + 1, style);
  // The remainder is still the same source word: it inherits the prefix's
  // anchor so a page that begins mid-word repositions to that word's start.
  wordSourceStart.insert(wordSourceStart.begin() + wordIndex + 1, wordSourceStart[wordIndex]);
  // The prefix now ends in a hyphen of ours when one was appended above; the remainder starts clean.
  wordHyphenInserted.insert(wordHyphenInserted.begin() + wordIndex + 1, 0);
  wordHyphenInserted[wordIndex] = chosenNeedsHyphen ? 1 : 0;
  // Emphasis follows the text across the split, so a break at or after the boundary leaves the
  // remainder fully regular.
  const uint8_t focusBoundary = wordFocusBoundary[wordIndex];
  wordFocusBoundary.insert(wordFocusBoundary.begin() + wordIndex + 1, focusBoundaryAfter(focusBoundary, chosenOffset));
  wordFocusBoundary[wordIndex] = focusBoundaryBefore(focusBoundary, chosenOffset);
  // Invariant: a boundary is always strictly inside its token, so an all-bold part carries BOLD in
  // its style with boundary 0 and nothing downstream special-cases boundary == size.
  if (wordFocusBoundary[wordIndex] != 0 && wordFocusBoundary[wordIndex] >= words[wordIndex].size()) {
    wordStyles[wordIndex] = static_cast<EpdFontFamily::Style>(wordStyles[wordIndex] | EpdFontFamily::BOLD);
    wordFocusBoundary[wordIndex] = 0;
  }
  if (wordIndex + 1 <= rubyTexts.size()) {
    rubyTexts.insert(rubyTexts.begin() + wordIndex + 1, "");
  }

  // Continuation flag handling after splitting a word into prefix + remainder.
  //
  // The prefix keeps the original word's continuation flag so that no-break-space groups
  // stay linked. The remainder always gets continues=false because it starts on the next
  // line and is not attached to the prefix.
  //
  // Example: "200&#xA0;Quadratkilometer" produces tokens:
  //   [0] "200"               continues=false
  //   [1] " "                 continues=true
  //   [2] "Quadratkilometer"  continues=true   <-- the word being split
  //
  // After splitting "Quadratkilometer" at "Quadrat-" / "kilometer":
  //   [0] "200"         continues=false
  //   [1] " "           continues=true
  //   [2] "Quadrat-"    continues=true   (KEPT — still attached to the no-break group)
  //   [3] "kilometer"   continues=false  (NEW — starts fresh on the next line)
  //
  // This lets the backtracking loop keep the entire prefix group ("200 Quadrat-") on one
  // line, while "kilometer" moves to the next line.
  // wordContinues[wordIndex] is intentionally left unchanged — the prefix keeps its original attachment.
  wordContinues.insert(wordContinues.begin() + wordIndex + 1, false);
  wordNoSpaceBefore.insert(wordNoSpaceBefore.begin() + wordIndex + 1, false);

  // Update cached widths to reflect the new prefix/remainder pairing.
  wordWidths[wordIndex] = prefixWidth;
  const uint16_t remainderWidth =
      measureFocusWordWidth(renderer, fontId, remainder, style, wordFocusBoundary[wordIndex + 1]);
  wordWidths.insert(wordWidths.begin() + wordIndex + 1, remainderWidth);
}

void ParsedText::extractLine(const size_t breakIndex, const int pageWidth, const std::vector<uint16_t>& wordWidths,
                             const std::vector<bool>& continuesVec, const std::vector<bool>& noSpaceBeforeVec,
                             const std::vector<size_t>& lineBreakIndices,
                             const std::function<void(std::unique_ptr<TextBlock>)>& processLine,
                             const GfxRenderer& renderer, const int fontId) {
  const size_t lineBreak = lineBreakIndices[breakIndex];
  size_t lastBreakAt = breakIndex > 0 ? lineBreakIndices[breakIndex - 1] : 0;
  // A no-break space carried across a soft wrap must not indent the next line (upstream
  // 8b2ba5e9f). Only on a wrapped line: a paragraph's own leading space is the book's.
  if (breakIndex > 0 || firstLineConsumed) {
    while (lastBreakAt + 1 < lineBreak && continuesVec[lastBreakAt] && words[lastBreakAt] == " ") {
      ++lastBreakAt;
    }
  }
  const size_t lineWordCount = lineBreak - lastBreakAt;

  // Source anchor of this line's first fragment, published BEFORE processLine
  // so the page-break path inside it (ChapterHtmlSlimParser::addLineToPage)
  // reads the position the new page will start at. Logical order, not visual:
  // RTL reordering below shuffles display order only.
  if (lastBreakAt < wordSourceStart.size()) {
    lastLineSourceStart_ = wordSourceStart[lastBreakAt];
  }

  const int firstLineIndent = resolveFirstLineIndent(breakIndex == 0, renderer, fontId);

  // Sized only when the block has ruby: an empty vector is "no ruby" to TextBlock,
  // and a line of empty strings was an allocation per word for nothing.
  std::vector<std::string> lineRubyTexts;
  if (!rubyTexts.empty() && lastBreakAt < rubyTexts.size()) {
    lineRubyTexts.resize(lineWordCount);
    const size_t copyCount = std::min(lineBreak, rubyTexts.size()) - lastBreakAt;
    std::copy(rubyTexts.begin() + lastBreakAt, rubyTexts.begin() + lastBreakAt + copyCount, lineRubyTexts.begin());
  }

  const int extraStartOffset = calculateRubyExtraStartOffset(lastBreakAt, lineBreak, renderer, fontId);
  const int extraEndOffset = calculateRubyExtraEndOffset(lastBreakAt, lineBreak, renderer, fontId);

  std::vector<std::string> lineWords;
  lineWords.reserve(lineWordCount);
  std::vector<EpdFontFamily::Style> lineWordStyles;
  lineWordStyles.reserve(lineWordCount);

  for (size_t i = 0; i < lineWordCount; ++i) {
    std::string word = std::move(words[lastBreakAt + i]);
    if (containsSoftHyphen(word)) {
      stripSoftHyphensInPlace(word);
    }
    lineWords.push_back(std::move(word));
    lineWordStyles.push_back(wordStyles[lastBreakAt + i]);
  }

  // How this line's last token joins the first token of the NEXT line, for the read-aloud capture
  // (TextBlock::lineEndJoin). A word wrapped at a hyphen the hyphenator inserted drops that hyphen
  // when rejoined ("ex-" + "ample" = "example"); one wrapped at a hyphen or dash that is part of the
  // source word, glued to its follower with no space ("well-" + "known"), keeps it, joined with no
  // space. Anything else (a paragraph's last line, a word that merely ends in a hyphen before a space)
  // does not join.
  uint8_t endJoin = TextBlock::JOIN_NONE;
  if (lineBreak < words.size() && lineBreak < continuesVec.size() && !lineWords.empty()) {
    if (lastBreakAt + lineWordCount - 1 < wordHyphenInserted.size() &&
        wordHyphenInserted[lastBreakAt + lineWordCount - 1] != 0) {
      endJoin = TextBlock::JOIN_DROP_HYPHEN;
    } else if (continuesVec[lineBreak] && endsWithBreakableHyphen(lineWords.back())) {
      endJoin = TextBlock::JOIN_KEEP;
    }
  }

  // Calculate total word width for this line, count actual word gaps,
  // and accumulate total natural gap widths (including space kerning adjustments).
  int lineWordWidthSum = 0;
  size_t actualGapCount = 0;
  int totalNaturalGaps = 0;
  // The smallest shrink cap among this line's counted gaps (KnuthPlassModel::
  // gapShrinkCap): only read when Knuth-Plass set the line with shrink.
  int lineShrinkCap = std::numeric_limits<int>::max();

  for (size_t wordIdx = 0; wordIdx < lineWordCount; wordIdx++) {
    lineWordWidthSum += wordWidths[lastBreakAt + wordIdx];
    if (wordIdx == 0) continue;
    const size_t boundaryIdx = lastBreakAt + wordIdx;
    const bool continues = continuesVec[boundaryIdx];
    const bool noSpace = noSpaceBeforeVec[boundaryIdx];
    // TokenBoundary decides which boundaries take justification (upstream #2892):
    // a word space, a CJK zero-width break, and a no-break space token with an
    // attached token after it on this line (upstream 8b2ba5e9f). A breakable
    // attachment after a visible hyphen does not.
    const bool isStretchableSpace =
        lineWords[wordIdx] == " " && wordIdx + 1 < lineWordCount && continuesVec[boundaryIdx + 1];
    if (TokenBoundary::isJustifiableGap(continues, isStretchableSpace)) {
      actualGapCount++;
      if (!continues && !noSpace) {
        if (shrinkJustify_) {
          lineShrinkCap = std::min(lineShrinkCap, kpbreak::shrinkPerGapPx(renderer.getSpaceAdvance(
                                                      fontId, 'n', 'n', lineWordStyles[wordIdx - 1])));
        }
      } else {
        // A CJK break has no natural width to give up, and a no-break space is
        // not always painted with the extra.
        lineShrinkCap = 0;
      }
    }
    if (continues) {
      // Cross-boundary kerning for continuation words (e.g. nonbreaking spaces, attached punctuation)
      totalNaturalGaps += renderer.getKerning(fontId, lastCodepoint(lineWords[wordIdx - 1]),
                                              firstCodepoint(lineWords[wordIdx]), lineWordStyles[wordIdx - 1]);
    } else if (!noSpace) {
      totalNaturalGaps += wordSpace(renderer, fontId, lineWords[wordIdx - 1], lineWords[wordIdx],
                                    static_cast<long>(boundaryIdx), wordStyles, continuesVec, noSpaceBeforeVec);
    }
  }

  // Calculate spacing (account for indent reducing effective page width on first line)
  const int effectivePageWidth = pageWidth - firstLineIndent;
  const bool isLastLine = breakIndex == lineBreakIndices.size() - 1;

  // For RTL, implicit/default Left alignment becomes Right alignment.
  // Explicit text-align:left must remain left for CSS correctness.
  const CssTextAlign effectiveAlignment =
      (blockStyle.isRtl && !blockStyle.textAlignDefined && blockStyle.alignment == CssTextAlign::Left)
          ? CssTextAlign::Right
          : blockStyle.alignment;

  // Optical margin alignment: on a justified line whose last glyph is terminal
  // punctuation, that glyph hangs (fully or half — see trailingHangWidth) into
  // the right margin so the WORD edge, not the punctuation's air, lands on the
  // measure. Implemented purely as extra justification slack: line BREAKS were
  // already decided against the full width including the punctuation
  // (computeLineBreaks/computeHyphenatedLineBreaks are untouched), so
  // pagination is byte-identical — only the space distribution and the paint x
  // of the trailing word change. RTL/bidi lines are left out: after visual
  // reordering the trailing LOGICAL token is not the trailing VISUAL one.
  const int hangWidth = (effectiveAlignment == CssTextAlign::Justify && !isLastLine && !blockStyle.isRtl &&
                         !hasRtlWord && !lineWords.empty())
                            ? trailingHangWidth(renderer, fontId, lineWords.back(), lineWordStyles.back())
                            : 0;

  // Optical margin alignment, left edge: a line that BEGINS with an opening
  // quote, an opening bracket or a dash is shifted LEFT by that glyph's hang
  // (see leadingHangWidth), so the word edge rather than the punctuation's air
  // lands on the measure -- and this is the edge the eye reads down. Paint-time
  // only, for the same reason the trailing hang is: line BREAKS were decided
  // against the unshifted measure, and a left shift moves ink AWAY from the
  // right margin, so pagination is byte-identical. Right/Center lines are
  // skipped -- their left edge is ragged, so there is nothing to align to.
  // RTL/bidi lines are left out for the trailing hang's reason: after visual
  // reordering the leading LOGICAL token is not the leading VISUAL one.
  // The reader insets both sides of the page equally, so the space to the left
  // of the measure is half of what the screen has spare -- screenMargin 0 leaves
  // 4 px on an X3 and a half-em dash would hang 14. Hanging past it does not
  // wrap into the margin, it walks off the panel and the glyph is clipped, so
  // the budget caps the hang rather than the other way round. Recovered here
  // instead of plumbed in because ParsedText is handed a width, not a margin;
  // every layout it is used for is centered in the same way.
  const int leftHangBudget = std::max(0, (renderer.getScreenWidth() - pageWidth) / 2);
  const int leadingHang =
      (effectiveAlignment != CssTextAlign::Right && effectiveAlignment != CssTextAlign::Center && !blockStyle.isRtl &&
       !hasRtlWord && !lineWords.empty())
          ? std::min(leftHangBudget, leadingHangWidth(renderer, fontId, lineWords.front(), lineWordStyles.front()))
          : 0;

  // For justified text, compute per-gap extra to distribute remaining space evenly.
  // The left shift is handed back to the gaps here so the justified right edge stays
  // flush: it is applied once at the paint x and paid for once here, never twice.
  // extraStartOffset/extraEndOffset reserve space for a ruby group at either edge of the line.
  const int spareSpace = effectivePageWidth - extraStartOffset - extraEndOffset - lineWordWidthSum - totalNaturalGaps +
                         hangWidth + leadingHang;
  const int justifyExtra = (effectiveAlignment == CssTextAlign::Justify && !isLastLine)
                               ? computeJustifyExtra(spareSpace, actualGapCount, shrinkJustify_ ? lineShrinkCap : 0)
                               : 0;

  // BiDi processing: reorder words with UAX#9 in full-line context.
  visualOrderScratch.clear();
  visualOrderScratch.reserve(lineWordCount);
  // Skip expensive visual-order resolution for pure LTR paragraphs that have no RTL words.
  const bool shouldResolveVisualOrder = blockStyle.isRtl || hasRtlWord;
  const bool willReorder =
      shouldResolveVisualOrder && BidiUtils::computeVisualWordOrder(lineWords, blockStyle.isRtl, visualOrderScratch);

  std::vector<int16_t> lineXPos;
  lineXPos.reserve(lineWordCount);

  if (willReorder) {
    reorderedWordsScratch.clear();
    reorderedStylesScratch.clear();
    reorderedWidthsScratch.clear();
    reorderedContinuesScratch.clear();
    reorderedNoSpaceBeforeScratch.clear();
    reorderedFocusBoundaryScratch.clear();
    reorderedWordsScratch.reserve(visualOrderScratch.size());
    reorderedStylesScratch.reserve(visualOrderScratch.size());
    reorderedWidthsScratch.reserve(visualOrderScratch.size());
    reorderedContinuesScratch.reserve(visualOrderScratch.size());
    reorderedNoSpaceBeforeScratch.reserve(visualOrderScratch.size());
    reorderedFocusBoundaryScratch.reserve(visualOrderScratch.size());

    for (size_t i = 0; i < visualOrderScratch.size(); ++i) {
      const uint16_t src = visualOrderScratch[i];
      reorderedWordsScratch.push_back(std::move(lineWords[src]));
      reorderedStylesScratch.push_back(lineWordStyles[src]);
      reorderedWidthsScratch.push_back(wordWidths[lastBreakAt + src]);
      reorderedFocusBoundaryScratch.push_back(wordFocusBoundary[lastBreakAt + src]);

      // Continuation means "no break/gap between two adjacent logical tokens".
      // After visual reordering (common in RTL), an adjacent logical pair can appear
      // as either (prev -> curr) or (curr -> prev) in visual order; preserve both.
      bool continues = false;
      if (i > 0) {
        const size_t prevSrc = visualOrderScratch[i - 1];
        const size_t currSrc = src;
        const bool forwardAdjacent = currSrc == prevSrc + 1;
        const bool reverseAdjacent = prevSrc == currSrc + 1;

        if (forwardAdjacent && continuesVec[lastBreakAt + currSrc]) {
          continues = true;
        } else if (reverseAdjacent && continuesVec[lastBreakAt + prevSrc]) {
          continues = true;
        }
      }
      reorderedContinuesScratch.push_back(continues);
      reorderedNoSpaceBeforeScratch.push_back(!continues && noSpaceBeforeVec[lastBreakAt + src]);
    }

    int reorderedWordWidthSum = 0;
    size_t reorderedGapCount = 0;
    int reorderedNaturalGaps = 0;
    for (size_t wordIdx = 0; wordIdx < reorderedWidthsScratch.size(); wordIdx++) {
      reorderedWordWidthSum += reorderedWidthsScratch[wordIdx];
      if (wordIdx > 0 && reorderedNoSpaceBeforeScratch[wordIdx]) {
        // Unicode break opportunity with no inserted Latin-style space. It is still
        // a stretchable gap for justified CJK/Korean text.
        reorderedGapCount++;
      } else if (wordIdx > 0 && !reorderedContinuesScratch[wordIdx]) {
        reorderedGapCount++;
        reorderedNaturalGaps +=
            wordSpace(renderer, fontId, reorderedWordsScratch[wordIdx - 1], reorderedWordsScratch[wordIdx],
                      static_cast<long>(wordIdx), reorderedStylesScratch, reorderedContinuesScratch,
                      reorderedNoSpaceBeforeScratch);
      } else if (wordIdx > 0 && reorderedContinuesScratch[wordIdx]) {
        if (reorderedWordsScratch[wordIdx] == " " && wordIdx + 1 < reorderedWidthsScratch.size() &&
            reorderedContinuesScratch[wordIdx + 1]) {
          reorderedGapCount++;
        }
        reorderedNaturalGaps +=
            renderer.getKerning(fontId, lastCodepoint(reorderedWordsScratch[wordIdx - 1]),
                                firstCodepoint(reorderedWordsScratch[wordIdx]), reorderedStylesScratch[wordIdx - 1]);
      }
    }

    const int reorderedSpare =
        effectivePageWidth - extraStartOffset - extraEndOffset - reorderedWordWidthSum - reorderedNaturalGaps;
    const int reorderedJustifyExtra =
        (effectiveAlignment == CssTextAlign::Justify && !isLastLine)
            ? computeJustifyExtra(reorderedSpare, reorderedGapCount, shrinkJustify_ ? lineShrinkCap : 0)
            : 0;

    const int justifyContribution = (effectiveAlignment == CssTextAlign::Justify && !isLastLine)
                                        ? reorderedJustifyExtra * static_cast<int>(reorderedGapCount)
                                        : 0;
    const int contentWidth = reorderedWordWidthSum + reorderedNaturalGaps + justifyContribution;

    int xpos = 0;
    if (blockStyle.isRtl) {
      if (effectiveAlignment == CssTextAlign::Right || effectiveAlignment == CssTextAlign::Justify) {
        xpos = effectivePageWidth - contentWidth;
      } else if (effectiveAlignment == CssTextAlign::Center) {
        xpos = (effectivePageWidth - contentWidth) / 2;
      }
    } else {
      xpos = firstLineIndent;
      if (effectiveAlignment == CssTextAlign::Right) {
        xpos = effectivePageWidth - contentWidth;
      } else if (effectiveAlignment == CssTextAlign::Center) {
        xpos = (effectivePageWidth - contentWidth) / 2;
      }
    }

    for (size_t wordIdx = 0; wordIdx < reorderedWidthsScratch.size(); wordIdx++) {
      lineXPos.push_back(static_cast<int16_t>(xpos));
      xpos += reorderedWidthsScratch[wordIdx];

      const bool nextIsContinuation =
          wordIdx + 1 < reorderedWidthsScratch.size() && reorderedContinuesScratch[wordIdx + 1];
      if (nextIsContinuation) {
        int advance =
            renderer.getKerning(fontId, lastCodepoint(reorderedWordsScratch[wordIdx]),
                                firstCodepoint(reorderedWordsScratch[wordIdx + 1]), reorderedStylesScratch[wordIdx]);
        // wordIdx > 0 mirrors the gap accounting above (which skips index 0): a leading
        // no-break space must not receive justifyExtra, or the line over-stretches by one
        // gap and the last word is pushed past the right margin (issue #2185).
        if (wordIdx > 0 && reorderedWordsScratch[wordIdx] == " " && reorderedContinuesScratch[wordIdx] &&
            effectiveAlignment == CssTextAlign::Justify && !isLastLine) {
          advance += reorderedJustifyExtra;
        }
        xpos += advance;
      } else if (wordIdx + 1 < reorderedWidthsScratch.size()) {
        const bool nextNoSpace = reorderedNoSpaceBeforeScratch[wordIdx + 1];
        int gap = nextNoSpace
                      ? 0
                      : wordSpace(renderer, fontId, reorderedWordsScratch[wordIdx], reorderedWordsScratch[wordIdx + 1],
                                  static_cast<long>(wordIdx + 1), reorderedStylesScratch, reorderedContinuesScratch,
                                  reorderedNoSpaceBeforeScratch);
        if (effectiveAlignment == CssTextAlign::Justify && !isLastLine) {
          gap += reorderedJustifyExtra;
        }
        xpos += gap;
      }
    }

    lineWords.swap(reorderedWordsScratch);
    lineWordStyles.swap(reorderedStylesScratch);
  } else {
    // Standard LTR/RTL positioning loop when no visual reordering is needed
    if (blockStyle.isRtl) {
      // RTL: position words from right to left
      int xpos = effectivePageWidth;
      if (effectiveAlignment == CssTextAlign::Left) {
        // Explicit left alignment in RTL context
        xpos = lineWordWidthSum + totalNaturalGaps;
      } else if (effectiveAlignment == CssTextAlign::Center) {
        xpos = (effectivePageWidth + lineWordWidthSum + totalNaturalGaps) / 2;
      }
      // For Right and Justify, start from right edge (xpos = effectivePageWidth)

      for (size_t wordIdx = 0; wordIdx < lineWordCount; wordIdx++) {
        xpos -= wordWidths[lastBreakAt + wordIdx];
        lineXPos.push_back(static_cast<int16_t>(xpos));

        const bool nextIsContinuation = wordIdx + 1 < lineWordCount && continuesVec[lastBreakAt + wordIdx + 1];
        if (nextIsContinuation) {
          // Cross-boundary kerning for continuation words
          int advance = renderer.getKerning(fontId, lastCodepoint(lineWords[wordIdx]),
                                            firstCodepoint(lineWords[wordIdx + 1]), lineWordStyles[wordIdx]);
          // wordIdx > 0: see the LTR branch — a leading no-break space is not a justifiable gap.
          if (wordIdx > 0 && lineWords[wordIdx] == " " && continuesVec[lastBreakAt + wordIdx] &&
              effectiveAlignment == CssTextAlign::Justify && !isLastLine) {
            advance += justifyExtra;
          }
          xpos -= advance;
        } else {
          int gap = 0;
          bool nextNoSpace = false;
          if (wordIdx + 1 < lineWordCount) {
            nextNoSpace = noSpaceBeforeVec[lastBreakAt + wordIdx + 1];
            gap = nextNoSpace ? 0
                              : wordSpace(renderer, fontId, lineWords[wordIdx], lineWords[wordIdx + 1],
                                          static_cast<long>(lastBreakAt + wordIdx + 1), wordStyles, continuesVec,
                                          noSpaceBeforeVec);
          }
          if (wordIdx + 1 < lineWordCount && effectiveAlignment == CssTextAlign::Justify && !isLastLine) {
            gap += justifyExtra;
          }
          xpos -= gap;
        }
      }
    } else {
      // LTR: position words from left to right. The leading hang (0 unless this
      // line opens with hanging punctuation) is the only negative x the paint
      // path produces, and it lands inside the reader's own screen margin.
      // extraStartOffset keeps a leading ruby group's overhang inside the left margin.
      int xpos = firstLineIndent - leadingHang + extraStartOffset;
      if (effectiveAlignment == CssTextAlign::Right) {
        xpos = effectivePageWidth - lineWordWidthSum - totalNaturalGaps;
      } else if (effectiveAlignment == CssTextAlign::Center) {
        xpos = (effectivePageWidth - lineWordWidthSum - totalNaturalGaps) / 2;
      }

      for (size_t wordIdx = 0; wordIdx < lineWordCount; wordIdx++) {
        lineXPos.push_back(static_cast<int16_t>(xpos));

        const bool nextIsContinuation = wordIdx + 1 < lineWordCount && continuesVec[lastBreakAt + wordIdx + 1];
        if (nextIsContinuation) {
          int advance = wordWidths[lastBreakAt + wordIdx];
          advance += renderer.getKerning(fontId, lastCodepoint(lineWords[wordIdx]),
                                         firstCodepoint(lineWords[wordIdx + 1]), lineWordStyles[wordIdx]);
          // wordIdx > 0 mirrors the gap accounting above (which skips index 0): a leading
          // no-break space must not receive justifyExtra, or the line over-stretches by one
          // gap and the last word is pushed past the right margin (issue #2185).
          if (wordIdx > 0 && lineWords[wordIdx] == " " && continuesVec[lastBreakAt + wordIdx] &&
              effectiveAlignment == CssTextAlign::Justify && !isLastLine) {
            advance += justifyExtra;
          }
          xpos += advance;
        } else {
          int gap = 0;
          bool nextNoSpace = false;
          if (wordIdx + 1 < lineWordCount) {
            nextNoSpace = noSpaceBeforeVec[lastBreakAt + wordIdx + 1];
            gap = nextNoSpace ? 0
                              : wordSpace(renderer, fontId, lineWords[wordIdx], lineWords[wordIdx + 1],
                                          static_cast<long>(lastBreakAt + wordIdx + 1), wordStyles, continuesVec,
                                          noSpaceBeforeVec);
          }
          if (wordIdx + 1 < lineWordCount && effectiveAlignment == CssTextAlign::Justify && !isLastLine) {
            gap += justifyExtra;
          }
          xpos += wordWidths[lastBreakAt + wordIdx] + gap;
        }
      }
    }
  }

  const auto focusBoundaryAt = [&](const size_t idx) {
    return willReorder ? reorderedFocusBoundaryScratch[idx] : wordFocusBoundary[lastBreakAt + idx];
  };

  // Fast path: no word on this line carries focus emphasis, so pass empty boundary/suffixX
  // vectors. TextBlock pays zero per-word RAM cost for these annotations when they are empty.
  bool lineHasFocusSplit = false;
  for (size_t i = 0; i < lineWordCount; i++) {
    if (focusBoundaryAt(i) != 0) {
      lineHasFocusSplit = true;
      break;
    }
  }

  if (!lineHasFocusSplit) {
    // TextBlock flattens the vectors into its arena; they stay owned here and die at return.
    auto block = makeUniqueNoThrow<TextBlock>(lineWords, lineXPos, lineWordStyles, std::vector<uint8_t>{},
                                              std::vector<uint16_t>{}, blockStyle, std::move(lineRubyTexts));
    if (!block || !block->valid()) {
      LOG_ERR("PTX", "Dropping line: TextBlock or arena allocation failed");
      return;
    }
    block->setLineEndJoin(endJoin);
    processLine(std::move(block));
    return;
  }

  // Each word is one TextBlock entry carrying its own boundary and the x offset of its second
  // visual run: the regular suffix in LTR, the bold prefix in RTL (upstream 31dc683f9).
  std::vector<uint8_t> outBoundaries;
  std::vector<uint16_t> outSuffixX;
  outBoundaries.reserve(lineWordCount);
  outSuffixX.reserve(lineWordCount);
  for (size_t i = 0; i < lineWordCount; i++) {
    const uint8_t boundary = focusBoundaryAt(i);
    outBoundaries.push_back(boundary);
    const bool rtl = boundary != 0 && BidiUtils::startsWithRtl(lineWords[i].c_str());
    outSuffixX.push_back(boundary == 0 ? 0
                         : rtl ? measureFocusRtlSplitAdvance(renderer, fontId, lineWords[i], lineWordStyles[i], boundary)
                               : measureFocusPrefixAdvance(renderer, fontId, lineWords[i], lineWordStyles[i], boundary));
  }

  auto block = makeUniqueNoThrow<TextBlock>(lineWords, lineXPos, lineWordStyles, outBoundaries, outSuffixX, blockStyle,
                                            std::move(lineRubyTexts));
  if (!block || !block->valid()) {
    LOG_ERR("PTX", "Dropping line: TextBlock or arena allocation failed");
    return;
  }
  block->setLineEndJoin(endJoin);
  processLine(std::move(block));
}
