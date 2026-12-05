#pragma once
#include <I18n.h>

#include <algorithm>
#include <functional>
#include <string>
#include <vector>

#include "GfxRenderer.h"
#include "MappedInputManager.h"
#include "components/OptionPopupWindow.h"
#include "components/UITheme.h"
#include "fontIds.h"
#include "util/ButtonNavigator.h"

class OptionPopup {
 public:
  void show(StrId titleId, const StrId* optionIds, int optionCount, int currentIndex,
            std::function<void(int)> onSelect) {
    title = I18N.get(titleId);
    ownedStrings.resize(optionCount);
    for (int i = 0; i < optionCount; i++) {
      ownedStrings[i] = I18N.get(optionIds[i]);
    }
    selectedIndex = currentIndex;
    onSelectCallback = std::move(onSelect);
    infoLines.clear();
    layoutValid = false;
    drainingClosePress = false;
    firstVisible = 0;
    active = true;
  }

  void show(const char* titleStr, const char* const* options, int optionCount, int currentIndex,
            std::function<void(int)> onSelect) {
    title = titleStr;
    ownedStrings.resize(optionCount);
    for (int i = 0; i < optionCount; i++) {
      ownedStrings[i] = options[i];
    }
    selectedIndex = currentIndex;
    onSelectCallback = std::move(onSelect);
    infoLines.clear();
    layoutValid = false;
    drainingClosePress = false;
    firstVisible = 0;
    active = true;
  }

  // Optional non-selectable small-font lines under the title (file info in
  // Manage Files). Call right after show(); cleared on the next show().
  void setInfoLines(std::vector<std::string> lines) {
    infoLines = std::move(lines);
    layoutValid = false;
  }

  void show(StrId titleId, const std::vector<std::string>& options, int currentIndex,
            std::function<void(int)> onSelect) {
    title = I18N.get(titleId);
    ownedStrings = options;
    selectedIndex = currentIndex;
    onSelectCallback = std::move(onSelect);
    infoLines.clear();
    layoutValid = false;
    drainingClosePress = false;
    firstVisible = 0;
    active = true;
  }

  bool handleInput(MappedInputManager& input, const std::function<void()>& requestUpdate) {
    if (!active) {
      // A button press closed the popup, but its release is still in flight —
      // and popup dismissal is not an activity swap, so the central
      // swallowUntilIdle() never applies. Keep owning input until the closing
      // press has fully ended: level low AND no edge latched this frame. The
      // level alone is not enough, because the release edge lands on a frame
      // whose level is already low, and the host's release handler would read
      // it — dismissing "Remove from recents?" with Back fired
      // RecentBooksActivity's wasReleased(Back) and went Home (input-edge
      // audit 2026-08-21, finding 2).
      if (drainingClosePress) {
        if (!input.isPressed(closeButton) && !input.wasAnyPressed() && !input.wasAnyReleased()) {
          drainingClosePress = false;
          return false;
        }
        return true;
      }
      return false;
    }

    const int count = static_cast<int>(ownedStrings.size());
    syncWindow(input.getRenderer());
    // Modal: on the Picco every tap is this popup's (an option picks it, a tap
    // outside the dialog dismisses it), never Right (owner 2026-11-25:
    // "modal dialogs need to be touch screen too").
    input.claimScreenTaps();
    int tx = 0;
    int ty = 0;
    if (input.wasScreenTouchDown(tx, ty)) {
      const auto& hitLayout = getLayout(input.getRenderer());
      for (int i = 0; i < static_cast<int>(hitLayout.options.size()); i++) {
        if (contains(hitLayout.options[i], tx, ty)) {
          // Slot i of the shown window is option firstVisible + i.
          if (selectedIndex != firstVisible + i) {
            selectedIndex = firstVisible + i;
            requestUpdate();
          }
          break;
        }
      }
      return true;
    }
    if (input.wasScreenTapped(tx, ty)) {
      const auto& hitLayout = getLayout(input.getRenderer());
      for (int i = 0; i < static_cast<int>(hitLayout.options.size()); i++) {
        if (contains(hitLayout.options[i], tx, ty)) {
          selectedIndex = firstVisible + i;
          active = false;
          if (onSelectCallback) onSelectCallback(selectedIndex);
          requestUpdate();
          return true;
        }
      }
      // Taps on the dialog chrome (title, padding) keep the popup open; taps outside dismiss it
      if (contains(hitLayout.dialog, tx, ty)) return true;
      active = false;
      requestUpdate();
      return true;
    }

    // A popup too long for the screen pages on a vertical swipe, as the lists
    // do (UiListActivity): the selection moves a window's worth and the window
    // follows it. The Picco reports no swipes; its swipes left and right step
    // the selection as Right and Left do. A popup that fits ignores swipes, as
    // before.
    const int shown = getLayout(input.getRenderer()).visibleCount;
    if (shown < count) {
      const auto swipe = input.wasSwipe();
      if (swipe == MappedInputManager::SwipeDir::Up || swipe == MappedInputManager::SwipeDir::Down) {
        selectedIndex = swipe == MappedInputManager::SwipeDir::Up
                            ? ButtonNavigator::nextPageIndex(selectedIndex, count, shown)
                            : ButtonNavigator::previousPageIndex(selectedIndex, count, shown);
        syncWindow(input.getRenderer());
        requestUpdate();
        return true;
      }
    }

    if (input.wasPressed(MappedInputManager::Button::NavPrevious)) {
      selectedIndex = (selectedIndex - 1 + count) % count;
      syncWindow(input.getRenderer());
      requestUpdate();
      return true;
    } else if (input.wasPressed(MappedInputManager::Button::NavNext)) {
      selectedIndex = (selectedIndex + 1) % count;
      syncWindow(input.getRenderer());
      requestUpdate();
      return true;
    } else if (input.wasPressed(MappedInputManager::Button::Confirm)) {
      closeOnPress(MappedInputManager::Button::Confirm);
      if (onSelectCallback) onSelectCallback(selectedIndex);
      requestUpdate();
      return true;
    } else if (input.wasPressed(MappedInputManager::Button::Back)) {
      closeOnPress(MappedInputManager::Button::Back);
      requestUpdate();
      return true;
    }
    return true;
  }

  bool processRender(GfxRenderer& renderer, const MappedInputManager& input) const {
    if (!active) return false;
    const auto popupLabels = input.mapLabels(tr(STR_BACK), tr(STR_SELECT), tr(STR_DIR_UP), tr(STR_DIR_DOWN));
    GUI.drawButtonHints(renderer, popupLabels.btn1, popupLabels.btn2, popupLabels.btn3, popupLabels.btn4);
    render(renderer);
    renderer.displayBuffer();
    return true;
  }

  void render(const GfxRenderer& renderer) const {
    if (!active) return;
    GUI.drawOptionPopup(renderer, title.c_str(), ownedStrings, selectedIndex, infoLines.empty() ? nullptr : &infoLines,
                        firstVisible);
  }

  bool isActive() const { return active; }

 private:
  struct Layout {
    Rect dialog{0, 0, 0, 0};
    // One rect per SHOWN row, top to bottom; slot i is option firstVisible + i.
    std::vector<Rect> options;
    int visibleCount = 0;
  };

  // Moves the window the least that keeps the selection in view. Runs on the
  // input side only; drawOptionPopup applies the same rule to what it is given,
  // so a frame drawn before this runs still shows the selection.
  void syncWindow(const GfxRenderer& renderer) {
    const int count = static_cast<int>(ownedStrings.size());
    firstVisible = optionpopup::firstRowFor(selectedIndex, firstVisible, getLayout(renderer).visibleCount, count);
  }

  // Text measurement is expensive and wasScreenTouchDown() is level-triggered, so the
  // layout is computed once per show() and cached rather than rebuilt every loop().
  const Layout& getLayout(const GfxRenderer& renderer) const {
    if (layoutValid) return layout;

    const auto& metrics = UITheme::getInstance().getMetrics();
    const auto pageWidth = renderer.getScreenWidth();
    const auto pageHeight = renderer.getScreenHeight();
    const int optionFontId = metrics.optionPopupUseSmallFont ? UI_10_FONT_ID : UI_12_FONT_ID;
    const EpdFontFamily::Style optionStyle =
        metrics.optionPopupOptionFontBold ? EpdFontFamily::BOLD : EpdFontFamily::REGULAR;

    const int itemSpacing = metrics.optionPopupItemSpacing;
    const int innerPadding = metrics.optionPopupInnerPadding;
    const int selectionHPadding = metrics.optionPopupSelectionHPadding;
    const int selectionVPadding = metrics.optionPopupSelectionVPadding;

    const int optionLineHeight = renderer.getLineHeight(optionFontId);
    const int titleLineHeight = renderer.getLineHeight(UI_12_FONT_ID);
    const int rowHeight = optionLineHeight + selectionVPadding * 2;

    int maxTextWidth = renderer.getTextWidth(UI_12_FONT_ID, title.c_str(), EpdFontFamily::BOLD);
    for (const auto& opt : ownedStrings) {
      const int width = renderer.getTextWidth(optionFontId, opt.c_str(), optionStyle);
      if (width > maxTextWidth) maxTextWidth = width;
    }

    // Mirror drawOptionPopup's info-block sizing so touch hit rects line up.
    const int infoCount = static_cast<int>(infoLines.size());
    const int infoHeight =
        infoCount > 0 ? infoCount * renderer.getLineHeight(SMALL_FONT_ID) + metrics.optionPopupTitleGap : 0;
    for (const auto& line : infoLines) {
      const int width = renderer.getTextWidth(SMALL_FONT_ID, line.c_str());
      if (width > maxTextWidth) maxTextWidth = width;
    }

    const int optionCount = static_cast<int>(ownedStrings.size());
    // The window drawOptionPopup draws: same inputs, same header.
    const int chromeHeight = titleLineHeight + infoHeight + metrics.optionPopupTitleGap + innerPadding * 2;
    const int hintBand = pageHeight - UITheme::getInstance().getScreenSafeArea(renderer, true).height;
    const int visibleCount = optionpopup::visibleRows(
        optionpopup::maxListSpace(pageHeight, hintBand, metrics.optionPopupDialogSideMargin, chromeHeight), rowHeight,
        itemSpacing, optionCount);
    const int scrollBarSpace = visibleCount < optionCount ? metrics.scrollBarWidth + metrics.scrollBarRightOffset : 0;
    const int listHeight = rowHeight * visibleCount + itemSpacing * (visibleCount - 1);
    const int dialogW = std::min((maxTextWidth + innerPadding * 2 + selectionHPadding * 2) * 12 / 10,
                                 pageWidth - metrics.optionPopupDialogSideMargin * 2);
    const int contentHeight = titleLineHeight + infoHeight + metrics.optionPopupTitleGap + listHeight;
    const int dialogH = contentHeight + innerPadding * 2;
    const int dialogX = (pageWidth - dialogW) / 2;
    const int dialogY = (pageHeight - dialogH) / 2;
    const int itemRectX = dialogX + innerPadding;
    const int itemRectW = dialogW - innerPadding * 2 - scrollBarSpace;
    const int firstItemY = dialogY + innerPadding + titleLineHeight + infoHeight + metrics.optionPopupTitleGap;

    layout.dialog = Rect{dialogX, dialogY, dialogW, dialogH};
    layout.visibleCount = visibleCount;
    layout.options.clear();
    layout.options.reserve(visibleCount);
    for (int i = 0; i < visibleCount; i++) {
      layout.options.push_back(Rect{itemRectX, firstItemY + i * (rowHeight + itemSpacing), itemRectW, rowHeight});
    }
    layoutValid = true;
    return layout;
  }

  static bool contains(const Rect& rect, const int x, const int y) {
    return x >= rect.x && x < rect.x + rect.width && y >= rect.y && y < rect.y + rect.height;
  }

  // Close caused by a BUTTON press (Confirm select / Back dismiss): the popup
  // must consume the whole press, so remember which button so handleInput()
  // can drain its release. Touch closes need no drain — a tap leaves no
  // button release behind.
  void closeOnPress(MappedInputManager::Button button) {
    active = false;
    drainingClosePress = true;
    closeButton = button;
  }

  bool active = false;
  bool drainingClosePress = false;
  MappedInputManager::Button closeButton = MappedInputManager::Button::Back;
  std::string title;
  std::vector<std::string> ownedStrings;
  std::vector<std::string> infoLines;
  int selectedIndex = 0;
  // First shown option of a popup too long for the screen (0 when all fit).
  int firstVisible = 0;
  std::function<void(int)> onSelectCallback;
  mutable Layout layout;
  mutable bool layoutValid = false;
};
