#pragma once

#include <algorithm>

// The visible window of a theme-drawn OptionPopup whose options do not all fit
// on the screen (ported from upstream 20c086117, which windows the SDK's
// optionDialog; the fork keeps its own BaseTheme::drawOptionPopup). Pure
// arithmetic so the host tests can pin it, and so the theme's drawing and the
// popup's touch hit rects cannot disagree about which rows are shown.
namespace optionpopup {

// Rows that fit in listSpace pixels, rows rowHeight tall with itemSpacing
// between them. Never fewer than one, never more than count.
inline int visibleRows(const int listSpace, const int rowHeight, const int itemSpacing, const int count) {
  if (count <= 0) return 0;
  const int pitch = rowHeight + itemSpacing;
  if (pitch <= 0) return count;
  return std::clamp((listSpace + itemSpacing) / pitch, 1, count);
}

// First shown row: the smallest move from `first` that keeps `selected` in
// view, clamped so the window is always full (no blank rows past the last
// option). Wrapping from the last row to the first lands on 0, and back.
inline int firstRowFor(const int selected, int first, const int visible, const int count) {
  if (visible <= 0 || count <= visible) return 0;
  if (selected < first) {
    first = selected;
  } else if (selected >= first + visible) {
    first = selected - visible + 1;
  }
  return std::clamp(first, 0, count - visible);
}

// The tallest list area the popup may use: the screen less, at both top and
// bottom, the band the front button hints take and the theme's side margin, so
// a centered dialog clears the hints. reservedBand is the height the hints take
// from the top or bottom edge (0 when they sit at a side).
inline int maxListSpace(const int pageHeight, const int reservedBand, const int sideMargin, const int chromeHeight) {
  return pageHeight - 2 * (reservedBand + sideMargin) - chromeHeight;
}

}  // namespace optionpopup
