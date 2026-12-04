// Two reader-facing controls whose rules are easy to break silently.
//
// 1. TWO CHOICES IS A TOGGLE (owner ruling 2026-09-11: "whenever an option is
//    only two values, just toggle between them instead of a dialog"). The gate
//    lives in exactly one place, settingrow::PICKER_MIN_CHOICES, and two
//    callers read it -- settingrow::activate() to decide whether to open the
//    popup, and settingrow::opensPicker() to label the button hint. If those
//    two ever disagree the hint says "Toggle" and a dialog opens anyway, which
//    is worse than either behaviour on its own, so they are pinned together.
//
// 2. THE LINE SPACING RAMP (upstream 072b6fc74, owner ruling 2026-12-04). Every
//    slot is a persisted index, written into settings.json and into every
//    cached section file's render spec, and the reader's chord steps it by
//    value, so the ramp must widen in enum order. The slots are the percents
//    their labels say, and the default is +30%, the step that matches the
//    fork's old Normal page.
//
// steppedLineSpacing itself needs no case here -- ReaderUtils.h carries
// static_asserts over every end and interior step of the ramp, so a slot
// inserted rather than appended fails the BUILD, in CI, before any test runs.

#include <gtest/gtest.h>

#include <fstream>
#include <iterator>
#include <regex>
#include <sstream>
#include <string>
#include <vector>

#include "ReaderLineSpacing.h"
#include "activities/settings/SettingRowUi.h"

namespace {

SettingInfo enumWithChoices(const size_t n) {
  SettingInfo s;
  s.type = SettingType::ENUM;
  s.enumValues.assign(n, StrId::STR_NONE_OPT);
  return s;
}

std::string readSource(const char* relative) {
  std::ifstream in(std::string(CROSSPOINT_REPO_ROOT) + "/" + relative);
  EXPECT_TRUE(in.good()) << "could not open " << relative;
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

}  // namespace

TEST(TwoChoicesIsAToggle, OneAndTwoChoiceRowsChangeWhereTheyStand) {
  EXPECT_FALSE(settingrow::opensPicker(enumWithChoices(1))) << "a single-choice row has nothing to pick between";
  EXPECT_FALSE(settingrow::opensPicker(enumWithChoices(2)))
      << "two choices flip in place; a dialog to answer a yes/no question is two e-ink "
         "repaints to show what the row's value column already says";
}

TEST(TwoChoicesIsAToggle, ThreeOrMoreStillOpensThePicker) {
  EXPECT_TRUE(settingrow::opensPicker(enumWithChoices(3)));
  EXPECT_TRUE(settingrow::opensPicker(enumWithChoices(7)))
      << "cycling blind through many choices is the worse interaction";
}

TEST(TwoChoicesIsAToggle, TheGateIsOneConstantReadByBothCallers) {
  // opensPicker only labels the hint; activate() decides what actually happens.
  // A literal in either place is how they drift apart.
  const std::string ui = readSource("src/activities/settings/SettingRowUi.h");
  EXPECT_NE(ui.find("choiceCount >= PICKER_MIN_CHOICES"), std::string::npos)
      << "activate() must gate the popup on the shared constant, not a literal";
  EXPECT_NE(ui.find("enumCount() >= PICKER_MIN_CHOICES"), std::string::npos)
      << "opensPicker() must gate the hint on the same constant";
}

TEST(TwoChoicesIsAToggle, ToggleRowsWereAlreadyInPlaceAndStayThatWay) {
  SettingInfo t;
  t.type = SettingType::TOGGLE;
  EXPECT_FALSE(settingrow::opensPicker(t));
}

// --- The line spacing ramp -------------------------------------------------

TEST(LineSpacingRamp, EverySlotIsWiredAndTheRampOnlyWidens) {
  ASSERT_EQ(std::size(LINE_SPACING_MULTIPLIERS), static_cast<size_t>(CrossPointSettings::LINE_COMPRESSION_COUNT));
  for (size_t i = 1; i < std::size(LINE_SPACING_MULTIPLIERS); i++) {
    EXPECT_GT(LINE_SPACING_MULTIPLIERS[i], LINE_SPACING_MULTIPLIERS[i - 1])
        << "slot " << i << " is not wider than the one before it; the chord steps this ramp by value";
  }
}

TEST(LineSpacingRamp, EachSlotIsThePercentItsLabelSays) {
  // 0%, +10%, +20%, +30%, +45%, +60%, +75% of the point size, upstream's seven steps.
  const float expected[] = {1.0f, 1.1f, 1.2f, 1.3f, 1.45f, 1.6f, 1.75f};
  ASSERT_EQ(std::size(expected), std::size(LINE_SPACING_MULTIPLIERS));
  for (size_t i = 0; i < std::size(expected); i++) EXPECT_FLOAT_EQ(LINE_SPACING_MULTIPLIERS[i], expected[i]) << i;
  EXPECT_EQ(LINE_SPACING_IDS[CrossPointSettings::LINE_SPACING_100], StrId::STR_SPACING_0_PERCENT);
  EXPECT_EQ(LINE_SPACING_IDS[CrossPointSettings::LINE_SPACING_175], StrId::STR_SPACING_PLUS_75_PERCENT);
}

TEST(LineSpacingRamp, TheDefaultIsThirtyPercent) {
  // Measured 2026-12-03 (docs/upstream-rendering-parts-2026-12-03.md): +30% gives Edgar 14 the 38 px
  // pitch the fork's old Normal had, so a fresh install's page does not move. Upstream's is +20%.
  EXPECT_EQ(CrossPointSettings::DEFAULT_LINE_SPACING, CrossPointSettings::LINE_SPACING_130);
  EXPECT_FLOAT_EQ(LINE_SPACING_MULTIPLIERS[CrossPointSettings::DEFAULT_LINE_SPACING], 1.3f);
}

TEST(LineSpacingRamp, TheSettingIsSavedUnderItsNewKey) {
  // The old "lineSpacing" byte indexed Tight..Widest; read as a percent slot it would re-lead every
  // book. Under the new key an old card reads at the default instead.
  const std::string list = readSource("src/SettingsList.h");
  EXPECT_NE(list.find("\"lineHeight\", StrId::STR_CAT_READER"), std::string::npos);
  EXPECT_EQ(list.find("\"lineSpacing\", StrId::STR_CAT_READER"), std::string::npos);
}

TEST(LineSpacingRamp, TheWideEndIsWorthHaving) {
  EXPECT_GE(LINE_SPACING_MULTIPLIERS[std::size(LINE_SPACING_MULTIPLIERS) - 1], 1.4f)
      << "the widest slot should be a genuinely roomy page, not a nudge";
}
