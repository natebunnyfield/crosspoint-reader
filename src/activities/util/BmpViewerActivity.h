#pragma once

#include <functional>
#include <string>

#include "MappedInputManager.h"
#include "activities/Activity.h"
#include "components/OptionPopup.h"

class BmpViewerActivity final : public Activity {
 public:
  BmpViewerActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, std::string filePath);

  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&&) override;

 private:
  void loadSiblingImages();
  void doSetSleepCover();
  bool canSetSleepCover() const;
  bool renderPng();
  bool renderJpeg();
  bool saveJpegSleepCover();
  // The JPEG whose decode is cached at JPEG_SLEEP_TMP_PXC for the view, empty when none is.
  std::string pxcFor;
  void dropPixelCache();
  // "Set cover?": Confirm on a valid image opens this over the picture before anything is written.
  void askToSetSleepCover();
  OptionPopup confirmPopup;
  bool setCoverChosen = false;  // the popup's callback ran with "Set Cover"

  std::string filePath;
  std::vector<std::string> siblingImages;
  int currentImageIndex = -1;
  bool imageValid = false;  // the file decoded; Confirm may make it the sleep cover
};