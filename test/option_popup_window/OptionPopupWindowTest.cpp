// OptionPopup's visible window. Upstream 20c086117 made long option lists
// scroll; before it (and before this port) a popup with more options than fit
// drew its rows past the screen's bottom edge, and those options could be
// neither seen nor tapped. Owner ruling 2026-12-04: keep the fork's
// theme-drawn popup and add the scrolling.
#include <gtest/gtest.h>

#include <fstream>
#include <sstream>
#include <string>

#include "components/OptionPopupWindow.h"

using optionpopup::firstRowFor;
using optionpopup::maxListSpace;
using optionpopup::visibleRows;

TEST(OptionPopupWindow, AllRowsWhenTheyFit) {
  // 2 rows of 40 with 8 between = 88 px; plenty of room.
  EXPECT_EQ(visibleRows(500, 40, 8, 2), 2);
  // Exactly fits: 3 rows = 3*40 + 2*8 = 136.
  EXPECT_EQ(visibleRows(136, 40, 8, 3), 3);
}

TEST(OptionPopupWindow, WindowWhenTheyDoNot) {
  // One pixel short of three rows: two.
  EXPECT_EQ(visibleRows(135, 40, 8, 3), 2);
  // 16 options (Sleep Screen) in 400 px of 40 + 8: (400 + 8) / 48 = 8.
  EXPECT_EQ(visibleRows(400, 40, 8, 16), 8);
}

TEST(OptionPopupWindow, NeverFewerThanOneRow) {
  EXPECT_EQ(visibleRows(0, 40, 8, 5), 1);
  EXPECT_EQ(visibleRows(-50, 40, 8, 5), 1);
  EXPECT_EQ(visibleRows(100, 40, 8, 0), 0);
}

TEST(OptionPopupWindow, SelectionStaysInView) {
  // 16 options, 8 shown. Stepping down past the window scrolls by one row.
  EXPECT_EQ(firstRowFor(7, 0, 8, 16), 0);
  EXPECT_EQ(firstRowFor(8, 0, 8, 16), 1);
  EXPECT_EQ(firstRowFor(15, 1, 8, 16), 8);
  // Stepping up above it scrolls back by one.
  EXPECT_EQ(firstRowFor(7, 8, 8, 16), 7);
  // Inside the window nothing moves.
  EXPECT_EQ(firstRowFor(10, 5, 8, 16), 5);
}

TEST(OptionPopupWindow, WrapJumpsTheWindow) {
  // Next from the last option wraps the selection to 0 (OptionPopup's buttons
  // wrap, as before); the window follows to the top, and back.
  EXPECT_EQ(firstRowFor(0, 8, 8, 16), 0);
  EXPECT_EQ(firstRowFor(15, 0, 8, 16), 8);
}

TEST(OptionPopupWindow, WindowIsAlwaysFull) {
  // A stale or out-of-range first row is clamped so no blank row shows.
  EXPECT_EQ(firstRowFor(15, 12, 8, 16), 8);
  EXPECT_EQ(firstRowFor(0, -3, 8, 16), 0);
  // Everything fits: always 0.
  EXPECT_EQ(firstRowFor(1, 4, 3, 3), 0);
}

TEST(OptionPopupWindow, ListSpaceClearsTheHintsTopAndBottom) {
  // 800 tall, hints 40, margin 20, chrome 100: 800 - 2*60 - 100.
  EXPECT_EQ(maxListSpace(800, 40, 20, 100), 580);
  EXPECT_EQ(maxListSpace(480, 0, 20, 100), 340);
}

namespace {
std::string slurp(const char* path) {
  std::ifstream in(path);
  std::stringstream ss;
  ss << in.rdbuf();
  return ss.str();
}
}  // namespace

// The theme draws the rows and the popup hit-tests them; both must take the
// window from the one header, or a tap lands on a row that is not drawn there.
// Fails on the pre-port tree, where neither windows at all.
TEST(OptionPopupWindow, ThemeAndPopupShareTheWindow) {
  const std::string theme = slurp(CROSSPOINT_BASE_THEME_CPP);
  const std::string popup = slurp(CROSSPOINT_OPTION_POPUP_H);
  ASSERT_FALSE(theme.empty());
  ASSERT_FALSE(popup.empty());
  for (const char* use : {"optionpopup::visibleRows", "optionpopup::firstRowFor", "optionpopup::maxListSpace"}) {
    EXPECT_NE(theme.find(use), std::string::npos) << "BaseTheme.cpp lacks " << use;
    EXPECT_NE(popup.find(use), std::string::npos) << "OptionPopup.h lacks " << use;
  }
}
