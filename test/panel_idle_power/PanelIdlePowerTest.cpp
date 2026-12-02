// The Picco's panel stays powered between refreshes and must go down once they
// stop (docs/menu-nav-lag-2026-11-27.md O5). Review R-19: nothing ran any link
// of the chain that does it. This compiles the real lib/hal/HalDisplay.cpp for
// the Picco and drives its clock and BUSY line; the last test reads the main
// loop's text, which no host test can run.

#include <Arduino.h>
#include <HalDisplay.h>
#include <gtest/gtest.h>

#include <fstream>
#include <functional>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace {
constexpr uint32_t IDLE = 2000;

class PanelIdlePower : public ::testing::Test {
 protected:
  void SetUp() override {
    hosthw::nowMs = 10000;
    hosthw::busyLevel = HIGH;
    EInkDisplay::powerOffs = 0;
  }
  HalDisplay display;
};
}  // namespace

TEST_F(PanelIdlePower, NothingIsDueBeforeTheFirstRefresh) { EXPECT_FALSE(display.panelIdlePowerOffDue(IDLE)); }

TEST_F(PanelIdlePower, EveryRefreshEntryPointArmsIt) {
  const std::vector<std::pair<const char*, std::function<void(HalDisplay&)>>> entries = {
      {"displayBuffer", [](HalDisplay& d) { d.displayBuffer(); }},
      {"displayBufferAsync", [](HalDisplay& d) { d.displayBufferAsync(); }},
      {"refreshDisplay", [](HalDisplay& d) { d.refreshDisplay(); }},
      {"displayGrayscaleBase", [](HalDisplay& d) { d.displayGrayscaleBase(); }},
      {"displayWindow", [](HalDisplay& d) { d.displayWindow(0, 0, 8, 1); }},
      {"displayGrayBuffer", [](HalDisplay& d) { d.displayGrayBuffer(); }},
  };
  for (const auto& [name, refresh] : entries) {
    HalDisplay d;
    refresh(d);
    EXPECT_FALSE(d.panelIdlePowerOffDue(IDLE)) << name;
    hosthw::nowMs += IDLE - 1;
    EXPECT_FALSE(d.panelIdlePowerOffDue(IDLE)) << name;
    hosthw::nowMs += 1;
    EXPECT_TRUE(d.panelIdlePowerOffDue(IDLE)) << name;
  }
}

TEST_F(PanelIdlePower, PowerOffClearsItAndTheNextRefreshArmsItAgain) {
  display.displayBuffer();
  hosthw::nowMs += IDLE;
  ASSERT_TRUE(display.panelIdlePowerOffDue(IDLE));
  display.powerOffIdlePanel();
  EXPECT_EQ(EInkDisplay::powerOffs, 1);
  EXPECT_FALSE(display.panelIdlePowerOffDue(IDLE));
  hosthw::nowMs += 10 * IDLE;
  EXPECT_FALSE(display.panelIdlePowerOffDue(IDLE));
  display.displayBuffer();
  hosthw::nowMs += IDLE;
  EXPECT_TRUE(display.panelIdlePowerOffDue(IDLE));
}

TEST_F(PanelIdlePower, ARefreshRestartsTheWait) {
  display.displayBuffer();
  hosthw::nowMs += IDLE - 1;
  display.displayWindow(0, 0, 8, 1);
  hosthw::nowMs += IDLE - 1;
  EXPECT_FALSE(display.panelIdlePowerOffDue(IDLE));
  hosthw::nowMs += 1;
  EXPECT_TRUE(display.panelIdlePowerOffDue(IDLE));
}

TEST_F(PanelIdlePower, NotWhileThePanelReadsBusy) {
  display.displayBuffer();
  hosthw::nowMs += IDLE;
  hosthw::busyLevel = LOW;
  EXPECT_FALSE(display.panelIdlePowerOffDue(IDLE));
  hosthw::busyLevel = HIGH;
  EXPECT_TRUE(display.panelIdlePowerOffDue(IDLE));
}

TEST_F(PanelIdlePower, TheWaitSurvivesTheClockWrapping) {
  hosthw::nowMs = UINT32_MAX - 500;
  display.displayBuffer();
  hosthw::nowMs += IDLE - 1;
  EXPECT_FALSE(display.panelIdlePowerOffDue(IDLE));
  hosthw::nowMs += 1;
  EXPECT_TRUE(display.panelIdlePowerOffDue(IDLE));
}

// loop() asks on every pass: after the activity has run, and with no early
// return between the two that would skip the question.
TEST(PanelIdlePowerLoop, MainLoopAsksAfterTheActivityAndPowersOffUnderTheLock) {
  std::ifstream in(CROSSPOINT_MAIN_CPP);
  ASSERT_TRUE(in) << CROSSPOINT_MAIN_CPP;
  std::stringstream text;
  text << in.rdbuf();
  const std::string src = text.str();
  const size_t loop = src.find("\nvoid loop() {");
  ASSERT_NE(loop, std::string::npos);
  const size_t activity = src.find("  activityManager.loop();", loop);
  const size_t due = src.find("display.panelIdlePowerOffDue(", loop);
  const size_t lock = src.find("RenderLock lock(RenderLock::Mode::Try);", due);
  const size_t off = src.find("if (lock.ownsLock()) display.powerOffIdlePanel();", due);
  const size_t end = src.find("\n}\n", loop);
  ASSERT_NE(activity, std::string::npos);
  ASSERT_NE(due, std::string::npos);
  ASSERT_NE(lock, std::string::npos);
  ASSERT_NE(off, std::string::npos);
  EXPECT_LT(activity, due);
  EXPECT_LT(due, lock);
  EXPECT_LT(lock, off);
  EXPECT_LT(off, end);
  EXPECT_EQ(src.substr(activity, due - activity).find("return;"), std::string::npos);
}
