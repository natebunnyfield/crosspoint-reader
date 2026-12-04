#include "BmpViewerActivity.h"

#include <Bitmap.h>
#include <Epub/blocks/ImageBlock.h>
#include <Epub/converters/JpegToFramebufferConverter.h>
#include <Epub/converters/PngToFramebufferConverter.h>
#include <FsHelpers.h>
#include <GfxRenderer.h>
#include <HalStorage.h>
#include <I18n.h>
#include <Memory.h>

#include <algorithm>

#include "CrossPointSettings.h"
#include "TextAntiAliasing.h"
#include "activities/reader/ReaderUtils.h"
#include "components/UITheme.h"
#include "fontIds.h"
#include "util/BookCacheUtils.h"

namespace {
// A JPEG is decoded ONCE per view into the converter's streaming 2-bit pixel cache (one band of rows in RAM
// while it writes) at JPEG_SLEEP_TMP_PXC. The 1-bit frame, every grayscale pass and a redraw after the
// confirmation popup all draw from that file, and Set Cover copies it into a 2-bit BMP row by row, never a
// whole frame. It is removed when the viewer leaves the file.
constexpr char CUSTOM_SLEEP_TMP_BMP[] = "/sleep.bmp.tmp";
constexpr char CUSTOM_SLEEP_BAK_BMP[] = "/sleep.bmp.bak";
constexpr char JPEG_SLEEP_TMP_PXC[] = "/sleep.bmp.pxc.tmp";
constexpr uint8_t GRAYSCALE_PALETTE[] = {0, 0, 0, 0, 85, 85, 85, 0, 170, 170, 170, 0, 255, 255, 255, 0};

// Fit inside the screen, never enlarged, centered; exact dimensions so the decoder does not re-derive them.
RenderConfig fitImage(const ImageDimensions& dimensions, const GfxRenderer& renderer) {
  const float scale = std::min({static_cast<float>(renderer.getScreenWidth()) / dimensions.width,
                                static_cast<float>(renderer.getScreenHeight()) / dimensions.height, 1.0f});
  const int width = std::max(1, std::min(renderer.getScreenWidth(), static_cast<int>(dimensions.width * scale)));
  const int height = std::max(1, std::min(renderer.getScreenHeight(), static_cast<int>(dimensions.height * scale)));
  RenderConfig config{(renderer.getScreenWidth() - width) / 2, (renderer.getScreenHeight() - height) / 2, width,
                      height};
  config.useExactDimensions = true;
  return config;
}

// The sleep screens that draw an overlay file (upstream 51089beb2).
bool overlaySleepMode() {
  const uint8_t mode = SETTINGS.sleepScreen;
  return mode == CrossPointSettings::SLEEP_SCREEN_MODE::TRANSPARENT_CUSTOM ||
         mode == CrossPointSettings::SLEEP_SCREEN_MODE::COVER_TRANSPARENT;
}
}  // namespace

BmpViewerActivity::BmpViewerActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, std::string path)
    : Activity("BmpViewer", renderer, mappedInput), filePath(std::move(path)) {}

void BmpViewerActivity::loadSiblingImages() {
  siblingImages.clear();
  currentImageIndex = -1;

  if (filePath.empty()) return;

  std::string dirPath = FsHelpers::extractFolderPath(filePath);
  size_t lastSlash = filePath.find_last_of('/');
  std::string fileName = (lastSlash != std::string::npos) ? filePath.substr(lastSlash + 1) : filePath;

  auto dir = Storage.open(dirPath.c_str());
  if (!dir || !dir.isDirectory()) {
    if (dir) dir.close();
    return;
  }

  // On the heap, not the stack: a 500-byte array here sat under the whole directory walk.
  const auto name = makeUniqueNoThrow<char[]>(500);
  if (!name) {
    LOG_ERR("BMP", "OOM: sibling filename buffer");
    dir.close();
    return;
  }
  // Count first so the list is reserved once instead of growing (and fragmenting) per push.
  size_t imageCount = 0;
  for (auto file = dir.openNextFile(); file; file = dir.openNextFile()) {
    if (!file.isDirectory()) {
      file.getName(name.get(), 500);
      if (name[0] != '.' && FsHelpers::hasImageExtension(std::string_view{name.get()})) ++imageCount;
    }
    file.close();
  }
  dir.rewindDirectory();
  siblingImages.reserve(imageCount);

  for (auto file = dir.openNextFile(); file; file = dir.openNextFile()) {
    if (!file.isDirectory()) {
      file.getName(name.get(), 500);
      if (name[0] != '.') {
        std::string fname(name.get());
        if (FsHelpers::hasImageExtension(fname)) {
          siblingImages.push_back(fname);
        }
      }
    }
    file.close();
  }
  dir.close();

  FsHelpers::sortFileList(siblingImages);

  for (size_t i = 0; i < siblingImages.size(); ++i) {
    if (siblingImages[i] == fileName) {
      currentImageIndex = static_cast<int>(i);
      break;
    }
  }
}

bool BmpViewerActivity::canSetSleepCover() const {
  return FsHelpers::hasBmpExtension(filePath) || FsHelpers::hasJpgExtension(filePath) ||
         (overlaySleepMode() && FsHelpers::hasPngExtension(filePath));
}

bool BmpViewerActivity::renderJpeg() {
  JpegToFramebufferConverter decoder;
  ImageDimensions dimensions;
  if (!decoder.getDimensions(filePath, dimensions)) return false;
  if (dimensions.width <= 0 || dimensions.height <= 0) return false;

  auto config = fitImage(dimensions, renderer);
  const bool hasPrevious = siblingImages.size() > 1 && currentImageIndex > 0;
  const bool hasNext = siblingImages.size() > 1 && currentImageIndex != -1 &&
                       currentImageIndex < static_cast<int>(siblingImages.size()) - 1;
  const auto labels = mappedInput.mapLabels(tr(STR_BACK), canSetSleepCover() ? tr(STR_SET_SLEEP_COVER) : "",
                                            hasPrevious ? "<" : "", hasNext ? ">" : "");
  const auto drawHints = [&]() { GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4); };
  const auto drawFromCache = [&]() {
    return ImageBlock::renderPixelCache(renderer, JPEG_SLEEP_TMP_PXC, config.x, config.y, config.maxWidth,
                                        config.maxHeight);
  };

  // ONE decode per view. A cache left by an earlier draw of this same file (the popup closing, Set Cover)
  // is drawn as it is; otherwise the file is decoded once, drawing the 1-bit frame while it streams the
  // cache. Re-decoding for every grayscale band and plane (13 decodes) is the freeze PixelCache.h warns of.
  bool drawn = false;
  if (pxcFor == filePath) {
    drawn = drawFromCache();
    if (!drawn) dropPixelCache();  // unreadable or stale: decode afresh below
  }
  if (!drawn) {
    config.cachePath = JPEG_SLEEP_TMP_PXC;
    bool cacheWritten = false;
    if (!decoder.decodeToFramebuffer(filePath, renderer, config, cacheWritten)) {
      Storage.remove(JPEG_SLEEP_TMP_PXC);
      return false;
    }
    if (cacheWritten) pxcFor = filePath;
  }
  drawHints();
  renderer.displayBuffer(HalDisplay::FAST_REFRESH);

  // Then the same grayscale overlay the reader's image pages and the colophon take (TextAa), each pass
  // drawn from the cache. No cache (the card would not take it) means the 1-bit frame stays: the
  // alternative is a decode per pass. Honors Text Anti-Aliasing Off, the owner's "pure 1-bit" switch.
  if (pxcFor == filePath) {
    TextAa::overlayChromeIfEnabled(renderer, [&] {
      drawFromCache();
      drawHints();
    });
  }
  ImageBlock::releaseRenderCache();  // the cache's RAM slot (BW draw and overlay) must not outlive the view
  return true;
}

void BmpViewerActivity::dropPixelCache() {
  if (pxcFor.empty()) return;
  Storage.remove(JPEG_SLEEP_TMP_PXC);
  pxcFor.clear();
}

bool BmpViewerActivity::renderPng() {
  ImageDimensions dimensions;
  if (!PngToFramebufferConverter::getDimensionsStatic(filePath, dimensions)) return false;
  if (dimensions.width <= 0 || dimensions.height <= 0) return false;

  const float scale = std::min(static_cast<float>(renderer.getScreenWidth()) / dimensions.width,
                               static_cast<float>(renderer.getScreenHeight()) / dimensions.height);
  const int width = std::min(renderer.getScreenWidth(), static_cast<int>(dimensions.width * std::min(scale, 1.0f)));
  const int height = std::min(renderer.getScreenHeight(), static_cast<int>(dimensions.height * std::min(scale, 1.0f)));
  RenderConfig config{(renderer.getScreenWidth() - width) / 2, (renderer.getScreenHeight() - height) / 2, width,
                      height};

  PngToFramebufferConverter converter;
  return converter.decodeToFramebuffer(filePath, renderer, config);
}

void BmpViewerActivity::onEnter() {
  Activity::onEnter();
  // Per file: openSibling() re-enters with a new path, and a bad sibling
  // after a good one must not inherit the good one's gate (review 2026-09-04).
  imageValid = false;
  if (pxcFor != filePath) dropPixelCache();  // moved to another file: the old file's decode is of no use

  if (siblingImages.empty() && !filePath.empty()) {
    loadSiblingImages();
  }

  const auto pageWidth = renderer.getScreenWidth();
  const auto pageHeight = renderer.getScreenHeight();
  Rect popupRect = GUI.drawPopup(renderer, tr(STR_LOADING_POPUP));
  GUI.fillPopupProgress(renderer, popupRect, 20);  // Initial 20% progress
  if (FsHelpers::hasPngExtension(filePath) || FsHelpers::hasJpgExtension(filePath)) {
    const bool jpeg = FsHelpers::hasJpgExtension(filePath);
    renderer.clearScreen();
    const bool hasPrevious = siblingImages.size() > 1 && currentImageIndex > 0;
    const bool hasNext = siblingImages.size() > 1 && currentImageIndex != -1 &&
                         currentImageIndex < static_cast<int>(siblingImages.size()) - 1;
    const auto labels = mappedInput.mapLabels(tr(STR_BACK), canSetSleepCover() ? tr(STR_SET_SLEEP_COVER) : "",
                                              hasPrevious ? "<" : "", hasNext ? ">" : "");
    // A JPEG draws its own hints and display (renderJpeg); a PNG is one 1-bit frame.
    const bool decoded = jpeg ? renderJpeg() : renderPng();
    if (decoded) {
      if (!jpeg) {
        GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
        renderer.displayBuffer(HalDisplay::FAST_REFRESH);
      }
      imageValid = true;
    } else {
      renderer.clearScreen();
      renderer.drawCenteredText(UI_10_FONT_ID, pageHeight / 2, tr(STR_FILE_OPEN_FAILED));
      GUI.drawButtonHints(renderer, labels.btn1, "", "", "");
      renderer.displayBuffer(HalDisplay::HALF_REFRESH);
    }
    return;
  }

  HalFile file;
  // 1. Open the BMP file
  if (Storage.openFileForRead("BMP", filePath, file)) {
    Bitmap bitmap(file, true);

    // 2. Parse headers to get dimensions
    if (bitmap.parseHeaders() == BmpReaderError::Ok) {
      int x, y;

      if (bitmap.getWidth() > pageWidth || bitmap.getHeight() > pageHeight) {
        float ratio = static_cast<float>(bitmap.getWidth()) / static_cast<float>(bitmap.getHeight());
        const float screenRatio = static_cast<float>(pageWidth) / static_cast<float>(pageHeight);

        if (ratio > screenRatio) {
          // Wider than screen
          x = 0;
          y = std::round((static_cast<float>(pageHeight) - static_cast<float>(pageWidth) / ratio) / 2);
        } else {
          // Taller than screen
          x = std::round((static_cast<float>(pageWidth) - static_cast<float>(pageHeight) * ratio) / 2);
          y = 0;
        }
      } else {
        // Center small images
        x = (pageWidth - bitmap.getWidth()) / 2;
        y = (pageHeight - bitmap.getHeight()) / 2;
      }

      // 4. Prepare Rendering
      bool hasPrevious = (siblingImages.size() > 1 && currentImageIndex > 0);
      bool hasNext = (siblingImages.size() > 1 && currentImageIndex != -1 &&
                      currentImageIndex < static_cast<int>(siblingImages.size()) - 1);

      const auto labels = mappedInput.mapLabels(tr(STR_BACK), canSetSleepCover() ? tr(STR_SET_SLEEP_COVER) : "",
                                                (hasPrevious ? "<" : ""), (hasNext ? ">" : ""));

      GUI.fillPopupProgress(renderer, popupRect, 50);

      renderer.clearScreen();
      // Assuming drawBitmap defaults to 0,0 crop if omitted, or pass explicitly: drawBitmap(bitmap, x, y, pageWidth,
      // pageHeight, 0, 0)
      renderer.drawBitmap(bitmap, x, y, pageWidth, pageHeight, 0, 0);

      // Draw UI hints on the base layer
      GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
      // Single pass for non-grayscale images

      renderer.displayBuffer(HalDisplay::FAST_REFRESH);
      imageValid = true;

    } else {
      // Handle file parsing error
      renderer.clearScreen();
      renderer.drawCenteredText(UI_10_FONT_ID, pageHeight / 2, tr(STR_INVALID_BMP_FILE));
      const auto labels = mappedInput.mapLabels(tr(STR_BACK), "", "", "");
      GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
      renderer.displayBuffer(HalDisplay::HALF_REFRESH);
    }

    file.close();
  } else {
    // Handle file open error
    renderer.clearScreen();
    renderer.drawCenteredText(UI_10_FONT_ID, pageHeight / 2, tr(STR_FILE_OPEN_FAILED));
    const auto labels = mappedInput.mapLabels(tr(STR_BACK), "", "", "");
    GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
    renderer.displayBuffer(HalDisplay::HALF_REFRESH);
  }
}

void BmpViewerActivity::onExit() {
  Activity::onExit();
  dropPixelCache();
  renderer.clearScreen();
  renderer.displayBuffer(HalDisplay::HALF_REFRESH);
}

namespace {
// One name for the destination, so the guard above and the open below
// cannot drift apart.
constexpr const char* SLEEP_COVER_PATH = "/sleep.bmp";
// Transparent mode reads its own root file (SleepActivity.cpp), so "set as
// sleep screen" writes there instead and leaves the mode alone (upstream #2937).
constexpr const char* SLEEP_OVERLAY_PATH = "/sleep-overlay.bmp";
constexpr const char* SLEEP_OVERLAY_PNG_PATH = "/sleep-overlay.png";
}  // namespace

// A JPEG as the sleep cover: decode it once, fitted (or cropped to the screen's ratio in Crop mode), into
// the converter's streaming 2-bit pixel cache, then write a 2-bit BMP from that cache one row at a time.
// Nothing here holds a frame: one cache band inside the decoder, one BMP row here. The BMP is built
// beside the real file and swapped in last, so a failure at any step leaves the previous cover alone.
bool BmpViewerActivity::saveJpegSleepCover() {
  // An interrupted earlier run: a .bak with no /sleep.bmp is the old cover moved aside (put it back); a
  // .bak beside a /sleep.bmp is leftover (drop it); a .tmp is a partial (drop it).
  if (Storage.exists(CUSTOM_SLEEP_BAK_BMP)) {
    if (!Storage.exists(SLEEP_COVER_PATH)) {
      if (!Storage.rename(CUSTOM_SLEEP_BAK_BMP, SLEEP_COVER_PATH)) {
        LOG_ERR("BMP", "Failed to restore the old sleep image");
        return false;
      }
    } else {
      Storage.remove(CUSTOM_SLEEP_BAK_BMP);
    }
  }
  Storage.remove(CUSTOM_SLEEP_TMP_BMP);
  bool keepBmpTemp = false;
  // The pixel cache is the viewer's when it holds this file at the view's own size (Fit), and stays for
  // the repaint and a second Set Cover; a cropped one is this save's alone and goes.
  bool cropped = false;
  const ScopedCleanup cleanup{[&keepBmpTemp, &cropped]() {
    if (cropped) Storage.remove(JPEG_SLEEP_TMP_PXC);
    if (!keepBmpTemp) Storage.remove(CUSTOM_SLEEP_TMP_BMP);
  }};

  JpegToFramebufferConverter decoder;
  ImageDimensions dimensions;
  if (!decoder.getDimensions(filePath, dimensions)) return false;
  auto config = fitImage(dimensions, renderer);
  if (SETTINGS.sleepScreenCoverMode == CrossPointSettings::SLEEP_SCREEN_COVER_MODE::CROP &&
      (dimensions.width > renderer.getScreenWidth() || dimensions.height > renderer.getScreenHeight())) {
    const float ratio = static_cast<float>(dimensions.width) / dimensions.height;
    const float screenRatio = static_cast<float>(renderer.getScreenWidth()) / renderer.getScreenHeight();
    cropped = true;
    config.x = config.y = 0;
    config.maxWidth = renderer.getScreenWidth();
    config.maxHeight = renderer.getScreenHeight();
    if (ratio > screenRatio) {
      config.sourceCropX = 1.0f - screenRatio / ratio;
    } else {
      config.sourceCropY = 1.0f - ratio / screenRatio;
    }
  }
  config.cachePath = JPEG_SLEEP_TMP_PXC;
  if (cropped || pxcFor != filePath) {
    // No usable cache of this view: decode (once) into it. The screen is clobbered; the caller repaints.
    dropPixelCache();
    if (Storage.exists(JPEG_SLEEP_TMP_PXC) && !Storage.remove(JPEG_SLEEP_TMP_PXC)) {
      LOG_ERR("BMP", "Failed to remove previous sleep image pixels");
      return false;
    }
    renderer.clearScreen();
    bool cacheWritten;
    if (!decoder.decodeToFramebuffer(filePath, renderer, config, cacheWritten) || !cacheWritten) {
      LOG_ERR("BMP", "Failed to decode sleep image pixels");
      return false;
    }
    if (!cropped) pxcFor = filePath;
  }

  HalFile input, output;
  if (!Storage.openFileForRead("BMP", JPEG_SLEEP_TMP_PXC, input)) return false;
  uint16_t width, height;
  if (input.read(&width, sizeof(width)) != sizeof(width) || input.read(&height, sizeof(height)) != sizeof(height) ||
      width != config.maxWidth || height != config.maxHeight) {
    LOG_ERR("BMP", "Invalid sleep image pixels");
    return false;
  }
  const size_t pixelRowBytes = (width + 3) / 4;
  const size_t bmpRowBytes = (width + 15) / 16 * 4;
  if (input.size() != 4 + pixelRowBytes * height) {
    LOG_ERR("BMP", "Incomplete sleep image pixels");
    return false;
  }
  auto row = makeUniqueNoThrow<uint8_t[]>(bmpRowBytes);
  if (!row) {
    LOG_ERR("BMP", "OOM: sleep image row");
    return false;
  }
  if (!Storage.openFileForWrite("BMP", CUSTOM_SLEEP_TMP_BMP, output)) return false;
  BmpHeader header;
  createBmpHeader(&header, width, height, BmpRowOrder::TopDown);
  header.infoHeader.biBitCount = 2;
  header.infoHeader.biClrUsed = header.infoHeader.biClrImportant = 4;
  header.infoHeader.biSizeImage = bmpRowBytes * height;
  header.fileHeader.bfOffBits = sizeof(header) - sizeof(header.colors) + sizeof(GRAYSCALE_PALETTE);
  header.fileHeader.bfSize = header.fileHeader.bfOffBits + header.infoHeader.biSizeImage;
  if (output.write(&header, sizeof(header) - sizeof(header.colors)) != sizeof(header) - sizeof(header.colors) ||
      output.write(GRAYSCALE_PALETTE, sizeof(GRAYSCALE_PALETTE)) != sizeof(GRAYSCALE_PALETTE)) {
    LOG_ERR("BMP", "Failed to write sleep image header");
    return false;
  }
  for (int y = 0; y < height; ++y) {
    if (input.read(row.get(), pixelRowBytes) != static_cast<int>(pixelRowBytes) ||
        output.write(row.get(), bmpRowBytes) != bmpRowBytes) {
      LOG_ERR("BMP", "Failed to write sleep image row %d", y);
      return false;
    }
  }
  input.close();  // handles closed before any rename or remove (docs/sd-card-corruption-2026-10-04.md)
  if (!output.close()) {
    LOG_ERR("BMP", "Failed to close sleep image");
    return false;
  }
  // The card has no atomic replace, so the old cover is moved aside, never deleted first: temp in, then
  // the .bak dropped. A failed rename puts the old cover back, and a power cut between the two renames
  // leaves a .bak the next save restores (above).
  const bool hadCover = Storage.exists(SLEEP_COVER_PATH);
  if (hadCover && !Storage.rename(SLEEP_COVER_PATH, CUSTOM_SLEEP_BAK_BMP)) {
    LOG_ERR("BMP", "Failed to set the old sleep image aside");
    return false;
  }
  if (!Storage.rename(CUSTOM_SLEEP_TMP_BMP, SLEEP_COVER_PATH)) {
    LOG_ERR("BMP", "Failed to publish sleep image");
    if (hadCover && !Storage.rename(CUSTOM_SLEEP_BAK_BMP, SLEEP_COVER_PATH)) {
      // Neither name holds the cover now: keep the complete temp (the new one) too, the next save restores the .bak.
      LOG_ERR("BMP", "Failed to put the old sleep image back; it is at %s", CUSTOM_SLEEP_BAK_BMP);
      keepBmpTemp = true;
    }
    return false;
  }
  if (hadCover && !Storage.remove(CUSTOM_SLEEP_BAK_BMP)) {
    LOG_ERR("BMP", "Failed to remove the old sleep image backup");  // harmless: the next save drops it
  }
  return true;
}

void BmpViewerActivity::doSetSleepCover() {
  GUI.drawPopup(renderer, tr(STR_LOADING_POPUP));

  const bool jpeg = FsHelpers::hasJpgExtension(filePath);
  // A JPEG always becomes /sleep.bmp (the overlay files are BMP or PNG): in Transparent or Cover + Transparent
  // that sets Custom, as for upstream. A BMP or PNG in either of those becomes the overlay and keeps the mode.
  const bool transparentMode = !jpeg && overlaySleepMode();
  if (!canSetSleepCover()) return;
  const char* destination = transparentMode
                                ? (FsHelpers::hasPngExtension(filePath) ? SLEEP_OVERLAY_PNG_PATH : SLEEP_OVERLAY_PATH)
                                : SLEEP_COVER_PATH;

  // Setting the sleep cover FROM the sleep cover destroys it. openFileForWrite
  // is O_TRUNC, so opening /sleep.bmp for output truncated the very file inFile
  // was reading: the read then returned 0, the copy loop never ran, and success
  // had already been set to true above it -- so it reported Done and left a
  // zero-byte sleep screen. Nothing to copy here anyway; the file already IS
  // the cover, so just record the mode.
  // Compared as the card compares names: /SLEEP.BMP and /Sleep.bmp are the same file.
  if (FsHelpers::isSameFatPath(filePath, destination)) {
    if (!transparentMode) SETTINGS.sleepScreen = CrossPointSettings::SLEEP_SCREEN_MODE::CUSTOM;
    SETTINGS.saveToFile();
    GUI.drawPopup(renderer, tr(STR_DONE));
    delay(1000);
    onEnter();
    return;
  }

  bool success = false;
  HalFile inFile, outFile;
  if (jpeg) {
    success = saveJpegSleepCover();
  } else if (Storage.openFileForRead("BMP", filePath, inFile)) {
    // The copy buffer was a 2048-byte stack array, which made this frame 2432 bytes
    // (measured with -fstack-usage on the riscv32 target) — 9.5x the 256-byte limit in
    // the Resource Protocol. It lived in the prologue, so it stayed on the stack across
    // SETTINGS.saveToFile() and the full onEnter() re-render below, i.e. at the deepest
    // point of this call chain. On the heap it is also released before that re-render.
    constexpr size_t COPY_BUFFER_SIZE = 2048;
    const auto buffer = makeUniqueNoThrow<char[]>(COPY_BUFFER_SIZE);
    if (!buffer) {
      LOG_ERR("BMP", "OOM: %u byte sleep cover copy buffer", static_cast<unsigned>(COPY_BUFFER_SIZE));
    } else if (Storage.openFileForWrite("BMP", destination, outFile)) {
      // Count bytes rather than assuming. success used to be set before the
      // loop, so a copy that moved NOTHING still reported Done -- which is how
      // a zero-byte sleep screen looked like it had worked.
      int bytesRead;
      size_t copied = 0;
      bool wrote = true;
      while ((bytesRead = inFile.read(buffer.get(), COPY_BUFFER_SIZE)) > 0) {
        if (outFile.write(buffer.get(), bytesRead) != bytesRead) {
          wrote = false;
          break;
        }
        copied += static_cast<size_t>(bytesRead);
      }
      success = wrote && copied > 0;
      if (!success) LOG_ERR("BMP", "sleep cover copy moved %u bytes", (unsigned)copied);
      outFile.close();
    }
    inFile.close();
  }

  if (success) {
    sleepImageChanged(destination);
    if (!transparentMode) SETTINGS.sleepScreen = CrossPointSettings::SLEEP_SCREEN_MODE::CUSTOM;
    SETTINGS.saveToFile();
    GUI.drawPopup(renderer, tr(STR_DONE));
  } else {
    GUI.drawPopup(renderer, tr(STR_FAILED_LOWER));
  }

  delay(1000);
  onEnter();
}

void BmpViewerActivity::askToSetSleepCover() {
  // Default on Cancel: a stray second Confirm leaves the cover as it was. The title is a whole
  // translated question (upstream e78f09fd1), the file name rides as an info line.
  const char* const options[2] = {tr(STR_CANCEL), tr(STR_SET_SLEEP_COVER)};
  setCoverChosen = false;
  confirmPopup.show(tr(STR_SET_SLEEP_COVER_CONFIRM), options, 2, 0, [this](const int idx) { setCoverChosen = idx == 1; });
  const size_t slash = filePath.find_last_of('/');
  confirmPopup.setInfoLines({slash == std::string::npos ? filePath : filePath.substr(slash + 1)});
  requestUpdate();
}

// The popup is drawn over the picture already in the framebuffer: this screen has no render pass of its
// own (onEnter paints it), so a render request means the popup moved.
void BmpViewerActivity::render(RenderLock&&) { confirmPopup.processRender(renderer, mappedInput); }

void BmpViewerActivity::loop() {
  // Keep CPU awake/polling so 1st click works
  Activity::loop();

  // The popup owns input while it is up, and until the press that closed it has fully ended. A close
  // (Set Cover, Cancel, Back, a tap outside) is acted on here: Set Cover writes the file; anything else
  // repaints the picture the popup covered. Back with the popup open closes it and does NOT leave.
  const bool popupWasOpen = confirmPopup.isActive();
  const bool popupHandled = confirmPopup.handleInput(mappedInput, [this] { requestUpdate(); });
  if (popupWasOpen && !confirmPopup.isActive()) {
    if (setCoverChosen) {
      setCoverChosen = false;
      doSetSleepCover();  // repaints through onEnter() when done
    } else {
      onEnter();
    }
    return;
  }
  if (popupHandled) return;

  auto openSibling = [this](const int delta) {
    if (currentImageIndex < 0) {
      return false;
    }
    const int nextIndex = currentImageIndex + delta;
    if (siblingImages.size() <= 1 || nextIndex < 0 || nextIndex >= static_cast<int>(siblingImages.size())) {
      return false;
    }
    currentImageIndex = nextIndex;
    std::string dirPath = FsHelpers::extractFolderPath(filePath);
    if (dirPath.back() != '/') dirPath += "/";
    filePath = dirPath + siblingImages[currentImageIndex];
    onEnter();
    return true;
  };

  if (ReaderUtils::handleBackNavigation(mappedInput, activityManager, filePath.c_str(),
                                        {nullptr, [](void*) { activityManager.goHome(); }})) {
    return;
  }

  const auto swipe = mappedInput.wasSwipe();
  if (swipe == MappedInputManager::SwipeDir::Left) {
    openSibling(1);
    return;
  }
  if (swipe == MappedInputManager::SwipeDir::Right) {
    openSibling(-1);
    return;
  }

  if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
    // Only a file that decoded: the error screens draw a Back hint alone,
    // and copying an unreadable file over /sleep.bmp lost a working cover
    // (second-pass audit, 2026-09-04).
    if (imageValid && canSetSleepCover()) askToSetSleepCover();
    return;
  }

  // The side pair steps siblings as PagePrevious/PageNext, honoring
  // sideButtonLayout like every other paging surface; raw Up/Down stepped
  // the gallery backward under a swapped layout (audit F11's class).
  if (mappedInput.wasReleased(MappedInputManager::Button::Left) ||
      mappedInput.wasReleased(MappedInputManager::Button::PagePrevious)) {
    openSibling(-1);
    return;
  }

  if (mappedInput.wasReleased(MappedInputManager::Button::Right) ||
      mappedInput.wasReleased(MappedInputManager::Button::PageNext)) {
    openSibling(1);
    return;
  }
}
