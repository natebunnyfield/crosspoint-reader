#pragma once

#include <EpdFontFamily.h>

#include <deque>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "AutoJustify.h"
#include "LineBreakMode.h"
#include "blocks/BlockStyle.h"
#include "blocks/TextBlock.h"

class GfxRenderer;

class ParsedText {
  // words/rubyTexts are std::deque, not std::vector: a paragraph can hold thousands
  // of tokens (CJK splits every character), and a vector grows by reallocating its
  // whole element array into one contiguous block (32 B/std::string -> 64-128 KB at
  // a few thousand tokens). On the ESP32-C3 that single large contiguous request
  // fails under a fragmented, BLE-resident heap and the throwing operator new
  // abort()s the firmware (fresh-open CJK crash). A deque grows in fixed ~512 B nodes
  // (largest contiguous alloc stays ~2 KB regardless of token count), so it never
  // triggers that. The per-token parallel arrays below stay vectors: 1 byte / 1 bit
  // each, they never approach the contiguous-block ceiling.
  std::deque<std::string> words;
  std::vector<EpdFontFamily::Style> wordStyles;
  // Boundary flags use all four combinations (TokenBoundary.h):
  //   continues=false, noSpace=false: ordinary breakable word gap
  //   continues=false, noSpace=true:  breakable zero-width, stretchable CJK/Korean gap
  //   continues=true,  noSpace=false: unbreakable attachment
  //   continues=true,  noSpace=true:  breakable zero-width, non-stretching attachment
  std::vector<bool> wordContinues;
  std::vector<bool> wordNoSpaceBefore;
  // Focus Reading emphasis: bytes [0, wordFocusBoundary) render bold, the rest at wordStyles.
  // 0 = none. An annotation rather than a token split, so the hyphenator and line breaker still
  // see whole words; TextBlock stores emphasis the same way, so extractLine passes it through.
  std::vector<uint8_t> wordFocusBoundary;
  // Block-relative source byte offset of each fragment's SOURCE WORD (all
  // fragments of one addWord() call share one value; hyphenation remainders
  // inherit the prefix's). Layout-invariant: depends only on the addWord()
  // sequence, never on font metrics — which is what lets a page's start
  // position survive a font or size reflow. uint16_t: a single block beyond
  // 64 KB of text clamps and the anchor degrades to block-tail granularity.
  std::vector<uint16_t> wordSourceStart;
  // 1 when the token ends in a hyphen the HYPHENATOR inserted at a split (splitWordAt), 0 for a hyphen
  // that is part of the source word. Kept parallel to `words` like wordSourceStart; read by extractLine
  // to tell the read-aloud capture which line-final '-' to drop when it rejoins the word.
  std::vector<uint8_t> wordHyphenInserted;
  uint32_t sourceBytesTotal_ = 0;     // bytes added over this block's lifetime (unclamped)
  uint32_t lastLineSourceStart_ = 0;  // anchor of the line most recently handed to processLine
  std::deque<std::string> rubyTexts;
  BlockStyle blockStyle;
  bool extraParagraphSpacing;
  // A linebreak:: STORED_* byte, not a flag, since 2026-09-11: Automatic is a
  // third value and resolves per block. The name is the persisted settings key.
  uint8_t hyphenationEnabled;
  bool focusReadingEnabled;
  bool isNaturalAlign;
  bool hasRtlWord;
  // A line of this block has been extracted already (a soft flush mid-paragraph): the rest is a
  // continuation, so it takes no first-line indent. Upstream d5693c321.
  bool firstLineConsumed = false;
  // The paginator has spent this block's top margin and padding. Set once, by the first
  // makePages() call that reaches the block, so the continuation after a soft flush does not
  // spend it again in the middle of the paragraph.
  bool topSpacingSpent = false;
  // Knuth-Plass set this call's lines with shrink, so extractLine may narrow a
  // line's gaps by up to its smallest gap cap (floor(space / 3) of each gap's
  // style; 0 for a CJK break or a no-break space). Reset on every layout call.
  bool shrinkJustify_ = false;
  std::vector<std::string> reorderedWordsScratch;
  std::vector<EpdFontFamily::Style> reorderedStylesScratch;
  std::vector<uint16_t> reorderedWidthsScratch;
  std::vector<bool> reorderedContinuesScratch;
  std::vector<bool> reorderedNoSpaceBeforeScratch;
  std::vector<uint8_t> reorderedFocusBoundaryScratch;
  std::vector<uint16_t> visualOrderScratch;

  int calculateRubyExtraStartOffset(size_t wordIdx, size_t maxWordIdx, const GfxRenderer& renderer, int fontId) const;
  int calculateRubyExtraEndOffset(size_t lineStartIdx, size_t lineBreakIdx, const GfxRenderer& renderer,
                                  int fontId) const;
  int resolveFirstLineIndent(bool isFirstLine, const GfxRenderer& renderer, int fontId) const;
  std::vector<size_t> computeLineBreaks(const GfxRenderer& renderer, int fontId, int pageWidth,
                                        std::vector<uint16_t>& wordWidths, std::vector<bool>& continuesVec,
                                        std::vector<bool>& noSpaceBeforeVec);
  std::vector<size_t> computeHyphenatedLineBreaks(const GfxRenderer& renderer, int fontId, int pageWidth,
                                                  std::vector<uint16_t>& wordWidths, std::vector<bool>& continuesVec,
                                                  std::vector<bool>& noSpaceBeforeVec);
  bool hyphenateWordAtIndex(size_t wordIndex, int availableWidth, const GfxRenderer& renderer, int fontId,
                            std::vector<uint16_t>& wordWidths, bool allowFallbackBreaks);
  // Knuth-Plass total fit for a JUSTIFIED block (KnuthPlassBreaker.h). Returns
  // false -- with nothing mutated -- when it declines or cannot run (ruby, an
  // allocation failure, no path), and the caller then uses the greedy breaker.
  bool computeKnuthPlassLineBreaks(const GfxRenderer& renderer, int fontId, int pageWidth,
                                   std::vector<uint16_t>& wordWidths, std::vector<size_t>& lineBreakIndices);
  // Splits words[wordIndex] at byteOffset into prefix (+ '-' when needsHyphen)
  // and remainder, keeping every parallel array in step. Shared by the greedy
  // breaker's hyphenateWordAtIndex and the Knuth-Plass one.
  void splitWordAt(size_t wordIndex, size_t byteOffset, bool needsHyphen, uint16_t prefixWidth,
                   const GfxRenderer& renderer, int fontId, std::vector<uint16_t>& wordWidths);
  void extractLine(size_t breakIndex, int pageWidth, const std::vector<uint16_t>& wordWidths,
                   const std::vector<bool>& continuesVec, const std::vector<bool>& noSpaceBeforeVec,
                   const std::vector<size_t>& lineBreakIndices,
                   const std::function<void(std::unique_ptr<TextBlock>)>& processLine, const GfxRenderer& renderer,
                   int fontId);
  std::vector<uint16_t> calculateWordWidths(const GfxRenderer& renderer, int fontId);

 public:
  explicit ParsedText(const bool extraParagraphSpacing,
                      const uint8_t hyphenationEnabled = linebreak::STORED_WHOLE_WORDS,
                      const bool focusReadingEnabled = false, const BlockStyle& blockStyle = BlockStyle())
      : blockStyle(blockStyle),
        extraParagraphSpacing(extraParagraphSpacing),
        hyphenationEnabled(hyphenationEnabled),
        focusReadingEnabled(focusReadingEnabled),
        isNaturalAlign(false),
        hasRtlWord(false) {}
  ~ParsedText() = default;

  void addWord(std::string word, EpdFontFamily::Style fontStyle, bool underline = false, bool attachToPrevious = false);
  void setRubyForWordAt(size_t index, const std::string& ruby);
  void setRubyGroupAt(size_t startIndex, size_t count, const std::string& ruby);
  EpdFontFamily::Style getWordStyleAt(size_t index) const {
    return index < wordStyles.size() ? wordStyles[index] : EpdFontFamily::REGULAR;
  }
  std::string getRubyTextAt(size_t index) const { return index < rubyTexts.size() ? rubyTexts[index] : std::string(); }
  void ensureRubyCapacity();
  void setBlockStyle(const BlockStyle& blockStyle) { this->blockStyle = blockStyle; }
  // A linebreak:: STORED_* byte, as passed to the constructor.
  void setHyphenationEnabled(const uint8_t mode) { hyphenationEnabled = mode; }
  uint8_t getHyphenationEnabled() const { return hyphenationEnabled; }
  BlockStyle& getBlockStyle() { return blockStyle; }
  size_t size() const { return words.size(); }
  bool isTopSpacingSpent() const { return topSpacingSpent; }
  void markTopSpacingSpent() { topSpacingSpent = true; }
  bool isEmpty() const { return words.empty(); }
  // Total source bytes ever added to this block (unclamped). The parser sums
  // these across blocks into a chapter-global anchor space.
  uint32_t sourceByteCount() const { return sourceBytesTotal_; }
  // Block-relative anchor of the line most recently emitted via processLine.
  // Valid inside and after a layoutAndExtractLines() call.
  uint32_t lastExtractedLineSourceStart() const { return lastLineSourceStart_; }
  // `justifyThresholdChars` is the automatic-justification threshold in
  // characters per line (ReaderRenderSpec's field, owner ruling 2026-08-24).
  // Defaulted so the test harnesses and any caller that does not care keep
  // Bringhurst's 40 without threading it.
  void layoutAndExtractLines(const GfxRenderer& renderer, int fontId, uint16_t viewportWidth,
                             const std::function<void(std::unique_ptr<TextBlock>)>& processLine,
                             bool includeLastLine = true, int justifyThresholdChars = autojustify::THRESHOLD_CHARS);
};
