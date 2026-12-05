// The background chapter build's heap gate. Owner ruling 2026-12-04: on the
// Picco it must count on-chip (internal) RAM only, not PSRAM, so builds pause
// when internal RAM is low, as on the X4. The first port of upstream a71161f31
// read MALLOC_CAP_DEFAULT on every board, which on the Picco includes PSRAM.
#include <gtest/gtest.h>

#include <fstream>
#include <sstream>
#include <string>

#include "util/BuildHeapGate.h"

TEST(BuildHeapGate, PiccoCountsInternalRamOnly) {
  constexpr uint32_t caps = buildheapgate::capsFor(true);
  EXPECT_NE(caps & MALLOC_CAP_INTERNAL, 0u);
  EXPECT_EQ(caps & MALLOC_CAP_SPIRAM, 0u);
  // MALLOC_CAP_DEFAULT is "anything plain malloc may return", PSRAM included
  // under CONFIG_SPIRAM_USE_MALLOC: the PSRAM-counting version.
  EXPECT_EQ(caps & MALLOC_CAP_DEFAULT, 0u);
}

TEST(BuildHeapGate, BoardsWithoutPsramUnchanged) {
  EXPECT_EQ(buildheapgate::capsFor(false), static_cast<uint32_t>(MALLOC_CAP_DEFAULT));
}

namespace {
std::string slurp(const char* path) {
  std::ifstream in(path);
  std::stringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

std::string gateBody() {
  const std::string src = slurp(CROSSPOINT_EPUB_READER_CPP);
  const auto start = src.find("bool EpubReaderActivity::buildTickHeapGate()");
  if (start == std::string::npos) return {};
  const auto end = src.find("\n}\n", start);
  return src.substr(start, end == std::string::npos ? std::string::npos : end - start);
}
}  // namespace

// The gate must read the Picco's heap through capsFor(true). Fails on the
// PSRAM-counting version, whose gate read HalMemory::getDefaultHeap() alone.
TEST(BuildHeapGate, PiccoGateReadsTheInternalCaps) {
  const std::string body = gateBody();
  ASSERT_FALSE(body.empty()) << "buildTickHeapGate not found";
  EXPECT_NE(body.find("FREEINK_DEVICE_PICCO"), std::string::npos);
  EXPECT_NE(body.find("buildheapgate::capsFor(true)"), std::string::npos);
  EXPECT_NE(body.find("heap_caps_get_free_size"), std::string::npos);
  EXPECT_NE(body.find("heap_caps_get_largest_free_block"), std::string::npos);
}
