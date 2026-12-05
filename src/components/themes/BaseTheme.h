#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

class GfxRenderer;
struct RecentBook;

struct Rect {
  int x;
  int y;
  int width;
  int height;

  explicit Rect(int x = 0, int y = 0, int width = 0, int height = 0) : x(x), y(y), width(width), height(height) {}
};

struct TabInfo {
  const char* label;
  bool selected;
};

struct ThemeMetrics {
  int batteryWidth;
  int batteryHeight;

  int topPadding;
  int batteryBarHeight;
  int headerHeight;
  int verticalSpacing;

  int previewPadding;
  int previewHeightPercent;

  int contentSidePadding;
  int listRowHeight;
  int listWithSubtitleRowHeight;
  // Height a row grows by for each subtitle line past the first, for lists
  // that ask drawList for a multi-line subtitle (the font picker's colophon).
  int listSubtitleLineStep;
  // FreeInkUI list shape, consumed by uiThemeTokens() for screens rendered
  // through FreeInkApp: the theme supplies geometry and selection style, the
  // uiScale fonts supply the sizes. Plain data by design — the eventual
  // SD-card theme files will provide exactly these values.
  int listRowGap;          // vertical gap between rows
  int listRowRadius;       // row corner radius (Lyra pill)
  int listInset;           // horizontal inset of the whole list band
  int listSidePadding;     // text inset within a row
  int listSelectionStyle;  // 0=invert fill, 1=light pill, 2=underline, 3=triangle (fui::SelectionStyle order)
  int listScrollWidth;     // scroll indicator thickness
  int listScrollSide;      // 0 = right edge, 1 = left edge
  bool listTitleBold;      // bold row titles
  // FreeInkUI header shape, same contract as the list fields above.
  int headerSidePadding;    // title text inset
  int headerUnderlineSize;  // bottom rule thickness (Lyra), 0 = none
  int headerTitleAlign;     // 0 = left, 1 = center, 2 = right (fui::TextAlign order)
  int headerBatterySide;    // 0 = right edge, 1 = left edge
  // Battery in its own corner strip (batteryBarHeight tall) with the title on
  // the lower sub-band spanning the full width (Lyra), vs sharing the title
  // line with a width reserve (Classic).
  bool headerBatteryDetached;
  int menuRowHeight;
  int menuSpacing;

  int tabSpacing;
  int tabBarHeight;
  // Selected-tab pill fills its equal-width slot instead of shrinking to hug
  // the label (Lyra tabs hug).
  bool tabPillFullSlot = false;

  int scrollBarWidth;
  int scrollBarRightOffset;

  int homeTopPadding;
  int homeCoverHeight;
  int homeCoverTileHeight;
  int homeRecentBooksCount;
  bool homeContinueReadingInMenu;
  int homeMenuTopOffset;
  // Home cover grid shape. homeCoverTileHeight is the height of ONE row, so
  // homeCoverRows > 1 reserves homeCoverTileHeight * rows. Both default to 1
  // (a single tile) in BaseMetrics; Lyra Six is the 3x2 grid. HomeActivity only
  // reserves the rows the books on hand actually fill.
  int homeCoverRows;
  int homeCoverColumns;
  // When true the home menu rows move off the cover page onto a second page,
  // reached by navigating past the last cover. See HomeActivity::render().
  bool homeMenuOnSecondPage;

  int buttonHintsHeight;
  int sideButtonHintsWidth;

  int progressBarHeight;

  int keyboardKeyHeight;
  int keyboardKeySpacing;
  bool keyboardCenteredText;
  int keyboardVerticalOffset;
  int keyboardTextFieldWidthPercent;
  int keyboardWidthPercent;

  float popupTopOffsetRatio;
  int popupMarginX;
  int popupMarginY;
  int popupFrameThickness;
  int popupCornerRadius;
  bool popupTextBold;
  bool popupTextInverted;
  int popupTextBaselineOffsetY;
  int popupProgressBarHeight;
  bool popupProgressDrawOutline;
  bool popupProgressClampPercent;
  bool popupProgressFillInverted;
  bool popupProgressOutlineInverted;

  int optionPopupItemSpacing;
  int optionPopupInnerPadding;
  int optionPopupSelectionHPadding;
  int optionPopupSelectionVPadding;
  int optionPopupTitleGap;
  bool optionPopupUseSmallFont;
  bool optionPopupOptionFontBold;
  int optionPopupSelectionRadius;
  bool optionPopupSelectionLight;
  bool optionPopupDrawAllRows;
  int optionPopupDialogSideMargin;
  bool optionPopupTitleSeparator;

  int textFieldHorizontalPadding;
  int textFieldNormalThickness;
  int textFieldCursorThickness;
  int textFieldLineEndOffset;
};

enum UIIcon {
  None = 0,
  Folder,
  Text,
  Image,
  Book,
  File,
  Recent,
  Settings,
  Transfer,
  Library,
  Wifi,
  Hotspot,
  ManageFiles,
  CreateNote,
  ClaudeMark,
  Update
};

// Base of the single theme, NOT a theme itself. Lyra Six is the only theme
// since 2026-08-04 (BaseTheme <- LyraTheme <- Lyra3CoversTheme <-
// LyraSixTheme); `UITheme::setTheme()` instantiates nothing else.
//
// Every BaseTheme method that reads BaseMetrics::values is overridden somewhere
// up that chain, so these bodies and this metrics struct are unreachable from
// the app — but they are NOT dead: test/activity_input/HostHarness.cpp wires
// BaseMetrics::values in as its UITheme double precisely because it cannot link
// the real one. Deleting either would take the activity-input suite with it.
// The non-overridden helpers below (progress bar, battery, popups, keyboard,
// text field) are live in every build.

namespace BaseMetrics {
constexpr ThemeMetrics values = {.batteryWidth = 15,
                                 .batteryHeight = 12,
                                 .topPadding = 5,
                                 .batteryBarHeight = 20,
                                 .headerHeight = 45,
                                 .verticalSpacing = 10,
                                 .previewPadding = 12,
                                 .previewHeightPercent = 30,
                                 .contentSidePadding = 20,
                                 .listRowHeight = 30,
                                 .listWithSubtitleRowHeight = 50,
                                 .listSubtitleLineStep = 16,
                                 .listRowGap = 0,
                                 .listRowRadius = 0,
                                 .listInset = 0,
                                 .listSidePadding = 20,
                                 .listSelectionStyle = 0,  // invert fill
                                 .listScrollWidth = 4,
                                 .listScrollSide = 0,
                                 .listTitleBold = false,
                                 .headerSidePadding = 18,
                                 .headerUnderlineSize = 0,
                                 .headerTitleAlign = 1,  // centered
                                 .headerBatterySide = 0,
                                 .headerBatteryDetached = false,
                                 .menuRowHeight = 45,
                                 .menuSpacing = 8,
                                 .tabSpacing = 10,
                                 .tabBarHeight = 50,
                                 .scrollBarWidth = 4,
                                 .scrollBarRightOffset = 5,
                                 .homeTopPadding = 40,
                                 .homeCoverHeight = 400,
                                 .homeCoverTileHeight = 400,
                                 .homeRecentBooksCount = 1,
                                 .homeContinueReadingInMenu = false,
                                 .homeMenuTopOffset = 10,
                                 .homeCoverRows = 1,
                                 .homeCoverColumns = 1,
                                 .homeMenuOnSecondPage = false,
                                 .buttonHintsHeight = 40,
                                 .sideButtonHintsWidth = 30,
                                 .progressBarHeight = 16,
                                 .keyboardKeyHeight = 48,
                                 .keyboardKeySpacing = 0,
                                 .keyboardCenteredText = false,
                                 .keyboardVerticalOffset = -13,
                                 .keyboardTextFieldWidthPercent = 85,
                                 .keyboardWidthPercent = 94,
                                 .popupTopOffsetRatio = 0.075f,
                                 .popupMarginX = 15,
                                 .popupMarginY = 15,
                                 .popupFrameThickness = 2,
                                 .popupCornerRadius = 0,
                                 .popupTextBold = true,
                                 .popupTextInverted = true,
                                 .popupTextBaselineOffsetY = -2,
                                 .popupProgressBarHeight = 4,
                                 .popupProgressDrawOutline = false,
                                 .popupProgressClampPercent = false,
                                 .popupProgressFillInverted = true,
                                 .popupProgressOutlineInverted = true,
                                 .optionPopupItemSpacing = 6,
                                 .optionPopupInnerPadding = 16,
                                 .optionPopupSelectionHPadding = 8,
                                 .optionPopupSelectionVPadding = 4,
                                 .optionPopupTitleGap = 10,
                                 .optionPopupUseSmallFont = true,
                                 .optionPopupOptionFontBold = true,
                                 .optionPopupSelectionRadius = 0,
                                 .optionPopupSelectionLight = false,
                                 .optionPopupDrawAllRows = false,
                                 .optionPopupDialogSideMargin = 20,
                                 .optionPopupTitleSeparator = true,
                                 .textFieldHorizontalPadding = 6,
                                 .textFieldNormalThickness = 1,
                                 .textFieldCursorThickness = 3,
                                 .textFieldLineEndOffset = 0};
}

class BaseTheme {
 public:
  virtual ~BaseTheme() = default;

  // Component drawing methods
  void drawProgressBar(const GfxRenderer& renderer, Rect rect, size_t current, size_t total) const;
  void drawBatteryLeft(const GfxRenderer& renderer, Rect rect,
                       bool showPercentage = true) const;  // Left aligned (reader mode)
  void drawBatteryRight(const GfxRenderer& renderer, Rect rect,
                        bool showPercentage = true) const;  // Right aligned (UI headers)
  virtual void fillBatteryIcon(const GfxRenderer& renderer, Rect rect, uint16_t percentage) const;
  virtual void drawButtonHints(GfxRenderer& renderer, const char* btn1, const char* btn2, const char* btn3,
                               const char* btn4) const;
  virtual void drawSideButtonHints(const GfxRenderer& renderer, const char* topBtn, const char* bottomBtn) const;
  // Natural menu row height. Not what drawButtonMenu draws when its rect is
  // short: a touch grid must come from getButtonMenuRows below (Home does).
  virtual int getMenuRowHeight(const GfxRenderer& renderer) const;
  // Where drawButtonMenu puts its rows in `rect`: the first row's top, the
  // pitch between rows and each row's height, after the fit rule squeezes them
  // into a rect too short for the natural pitch (Home with no open book). A
  // touch grid built from this lands on the rows drawn; one built from the
  // natural pitch drifted a row per row (owner 2026-11-26: a tap on Settings
  // opened Claude, three rows up).
  struct MenuRows {
    int top;
    int pitch;
    int rowHeight;
  };
  virtual MenuRows getButtonMenuRows(Rect rect, int buttonCount) const;
  // `subtitleLines` > 1 grows the row by listSubtitleLineStep per extra line,
  // for lists that wrap their subtitle rather than ellipsizing it. Every
  // caller that computes a page stride or hit-tests a row has to pass the same
  // value drawList gets, or paging skips entries the screen never showed.
  virtual int getListRowStep(bool hasSubtitle, int subtitleLines = 1) const;
  virtual int getListPageItems(int contentHeight, bool hasSubtitle, int subtitleLines = 1) const;
  virtual void drawList(const GfxRenderer& renderer, Rect rect, int itemCount, int selectedIndex,
                        const std::function<std::string(int index)>& rowTitle,
                        const std::function<std::string(int index)>& rowSubtitle = nullptr,
                        const std::function<UIIcon(int index)>& rowIcon = nullptr,
                        const std::function<std::string(int index)>& rowValue = nullptr, bool highlightValue = false,
                        const std::function<bool(int index)>& rowDimmed = nullptr, int subtitleLines = 1) const;
  // On touch boards a tappable back button leads the title (see
  // HeaderBackTapTarget, ported from upstream 720b995a5 for the Picco, owner
  // 2026-11-25); root screens that own their stack bottom pass backButton =
  // false.
  virtual void drawHeader(const GfxRenderer& renderer, Rect rect, const char* title, const char* subtitle = nullptr,
                          bool backButton = true) const;
  // drawHeader's back arrow on its own, for a screen with no header (Create
  // Note; owner 2026-11-26, B1 "Arrow only, + Note's"): the same icon and
  // size, the same x and the same tap rect around it, centered on the text row
  // [rowTop, rowTop + rowHeight) so text can run beside it ("Text beside the
  // arrow", 2026-11-26). Drawn only where drawHeader's is (touch boards);
  // elsewhere it clears the tap target. Returns cornerBackButtonRight().
  virtual int drawCornerBackButton(const GfxRenderer& renderer, int rowTop, int rowHeight) const;
  // The x where text beside the corner arrow may start: the right edge of its
  // tap rect, so a finger aimed at the text never lands on Back. 0 where no
  // arrow is drawn.
  virtual int cornerBackButtonRight() const;
  virtual void drawSubHeader(const GfxRenderer& renderer, Rect rect, const char* label,
                             const char* rightLabel = nullptr) const;
  virtual void drawRecentBookCover(GfxRenderer& renderer, Rect rect, const std::vector<RecentBook>& recentBooks,
                                   const int selectorIndex, bool& coverRendered, bool& coverBufferStored,
                                   bool& bufferRestored, std::function<bool()> storeCoverBuffer) const;
  // Generated cover for books without a cover image: a seeded geometric band
  // over a typographic title/author block. Layout is proportional to rect, so
  // the same call serves a home-grid tile and the full-screen sleep cover.
  // Pass the book-path hash as seed so a book keeps one cover everywhere.
  void drawGeneratedCover(const GfxRenderer& renderer, Rect rect, const char* title, const char* author,
                          uint32_t seed) const;
  virtual void drawButtonMenu(GfxRenderer& renderer, Rect rect, int buttonCount, int selectedIndex,
                              const std::function<std::string(int index)>& buttonLabel,
                              const std::function<UIIcon(int index)>& rowIcon) const;
  virtual Rect drawPopup(const GfxRenderer& renderer, const char* message) const;
  // infoLines: optional non-selectable small-font lines under the title
  // (file size/dates in Manage Files). nullptr/empty = no info block.
  virtual void drawOptionPopup(const GfxRenderer& renderer, const char* title, const std::vector<std::string>& options,
                               int selectedIndex, const std::vector<std::string>* infoLines = nullptr,
                               int firstVisible = 0) const;
  virtual void fillPopupProgress(const GfxRenderer& renderer, const Rect& layout, const int progress) const;
  void drawHelpText(const GfxRenderer& renderer, Rect rect, const char* label) const;
  virtual void drawTextField(const GfxRenderer& renderer, Rect rect, const int textWidth, bool cursorMode = false,
                             int contentStartX = 0, int contentWidth = 0) const;
  virtual bool showsFileIcons() const { return false; }

  // Shared constants and helpers for battery drawing (used by all themes)
  static constexpr int batteryPercentSpacing = 4;
  static void drawBatteryOutline(const GfxRenderer& renderer, int x, int y, int battWidth, int rectHeight);
  static void drawBatteryLightningBolt(const GfxRenderer& renderer, int boltX, int boltY);
};
