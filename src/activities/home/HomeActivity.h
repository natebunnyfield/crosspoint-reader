#pragma once
#include <functional>
#include <string>
#include <vector>

#include "./FileBrowserActivity.h"
#include "activities/Activity.h"
#include "util/ButtonNavigator.h"

struct RecentBook;
struct Rect;

class HomeActivity final : public Activity {
  ButtonNavigator buttonNavigator;
  int selectorIndex = 0;
  bool recentsLoading = false;
  bool recentsLoaded = false;
  bool firstRenderDone = false;
  bool coverRendered = false;      // Track if cover has been rendered once
  bool coverBufferStored = false;  // Track if cover buffer is stored
  uint8_t* coverBuffer = nullptr;  // HomeActivity's own buffer for cover image
  size_t coverBufferSize = 0;      // Bytes allocated to coverBuffer
  // Output polarity the snapshot was taken in (dark mode stores images pre-inverted).
  bool coverBufferInverted = false;
  // Logical rect last passed to drawRecentBookCover. The cover snapshot only
  // needs to cover this region, not the entire framebuffer, so we cache the
  // tile instead of all 48 KB. Set in render() before the call.
  int coverRectX = 0;
  int coverRectY = 0;
  int coverRectW = 0;
  int coverRectH = 0;
  std::vector<RecentBook> recentBooks;
  const HomeMenuItem initialMenuItem;
  // The cover to land on when initialMenuItem is NONE; empty = the top one.
  const std::string initialBookPath;
  // First paint as HALF: the panel still shows the sleep image (see
  // ActivityManager::goHome).
  const bool cleanInitialRefresh;

  // Menu order, owner ruling 2026-08-06. FIVE things encode this list: these two
  // maps, the menuItems/menuIcons vectors in HomeActivity.cpp, and
  // getMenuItemCount()'s literal. They must agree; a mismatch shows up as the
  // wrong screen opening, not as an error -- and a stale count shows up as a row
  // that renders but that the selector can never reach.
  //
  // (The comment said FOUR until 2026-08-16. The count was always the fifth; it
  // is written down now because adding a row is exactly when that bites.)
  static int menuItemToIndex(HomeMenuItem item) {
    int i = 0;
    if (item == HomeMenuItem::RECENTS) return i;
    ++i;
    if (item == HomeMenuItem::FILE_BROWSER) return i;
    ++i;
    if (item == HomeMenuItem::MANAGE_FILES) return i;
    ++i;
    if (item == HomeMenuItem::FILE_TRANSFER) return i;
    ++i;
    if (item == HomeMenuItem::CREATE_NOTE) return i;
    ++i;
    if (item == HomeMenuItem::CLAUDE) return i;
    ++i;
#ifndef CROSSPOINT_NO_DEVICE_FLASH
    if (item == HomeMenuItem::UPDATE_FIRMWARE) return i;
    ++i;
#endif
    if (item == HomeMenuItem::UPDATE_LIBRARY) return i;
    ++i;
    if (item == HomeMenuItem::SETTINGS_MENU) return i;
    return 0;
  }

  static HomeMenuItem indexToMenuItem(int idx) {
    int i = 0;
    if (idx == i++) return HomeMenuItem::RECENTS;
    if (idx == i++) return HomeMenuItem::FILE_BROWSER;
    if (idx == i++) return HomeMenuItem::MANAGE_FILES;
    if (idx == i++) return HomeMenuItem::FILE_TRANSFER;
    if (idx == i++) return HomeMenuItem::CREATE_NOTE;
    if (idx == i++) return HomeMenuItem::CLAUDE;
#ifndef CROSSPOINT_NO_DEVICE_FLASH
    if (idx == i++) return HomeMenuItem::UPDATE_FIRMWARE;
#endif
    if (idx == i++) return HomeMenuItem::UPDATE_LIBRARY;
    if (idx == i) return HomeMenuItem::SETTINGS_MENU;
    return HomeMenuItem::NONE;
  }
  void recordFocus();  // remember selectorIndex for goHome(), see HomeLanding.h
  void onRecentBookSelected(const std::string& path);
  void onFileBrowserOpen();
  void onRecentsOpen();
  void onSettingsOpen();
  void onFileTransferOpen();
  void onManageFilesOpen();
  void onCreateNoteOpen();
  void onClaudeOpen();
#ifndef CROSSPOINT_NO_DEVICE_FLASH
  void onFirmwareUpdateOpen();
#endif
  void onLibraryUpdateOpen();

  int getMenuItemCount() const;
  int coverAreaHeight() const;
  Rect menuRect() const;
  bool storeCoverBuffer();    // Store frame buffer for cover image
  bool restoreCoverBuffer();  // Restore frame buffer from stored cover
  void freeCoverBuffer();     // Free the stored cover buffer
  void loadRecentBooks(int maxBooks);
  void loadRecentCovers(int coverHeight);
  bool anyCoverNeedsThumb(int coverHeight) const;

 public:
  explicit HomeActivity(GfxRenderer& renderer, MappedInputManager& mappedInput,
                        HomeMenuItem initialMenuItemValue = HomeMenuItem::NONE, std::string initialBookPathValue = {},
                        bool cleanInitialRefreshValue = false)
      : Activity("Home", renderer, mappedInput),
        initialMenuItem(initialMenuItemValue),
        initialBookPath(std::move(initialBookPathValue)),
        cleanInitialRefresh(cleanInitialRefreshValue) {}
  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&&) override;
  bool isHomeActivity() const override { return true; }
};
