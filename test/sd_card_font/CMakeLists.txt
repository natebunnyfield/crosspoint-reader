add_executable(SdCardFontTest
  SdCardFontTest.cpp
  ${REPO_ROOT}/lib/EpdFont/EpdFont.cpp
  ${REPO_ROOT}/lib/EpdFont/LigatureControl.cpp
  ${REPO_ROOT}/lib/EpdFont/SdCardFont.cpp
  ${REPO_ROOT}/lib/Utf8/Utf8.cpp
)
target_include_directories(SdCardFontTest PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/stubs
  ${REPO_ROOT}/lib/EpdFont
  ${REPO_ROOT}/lib/Utf8
  ${REPO_ROOT}/lib/Memory
)
target_link_libraries(SdCardFontTest PRIVATE crosspoint_test_common GTest::gtest_main)
target_compile_options(SdCardFontTest PRIVATE -fno-exceptions)
gtest_discover_tests(SdCardFontTest)

# The same fixtures with the PSRAM read staging compiled in (upstream d22703897;
# the Picco's BOARD_HAS_PSRAM). stubs/HalMemory.h can fail every allocation, which
# drives the per-glyph fallback the C3 and a failed PSRAM allocation take.
add_executable(SdCardFontPsramTest
  SdCardFontTest.cpp
  ${REPO_ROOT}/lib/EpdFont/EpdFont.cpp
  ${REPO_ROOT}/lib/EpdFont/LigatureControl.cpp
  ${REPO_ROOT}/lib/EpdFont/SdCardFont.cpp
  ${REPO_ROOT}/lib/Utf8/Utf8.cpp
)
target_include_directories(SdCardFontPsramTest PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/stubs
  ${REPO_ROOT}/lib/EpdFont
  ${REPO_ROOT}/lib/Utf8
  ${REPO_ROOT}/lib/Memory
)
target_compile_definitions(SdCardFontPsramTest PRIVATE BOARD_HAS_PSRAM)
target_link_libraries(SdCardFontPsramTest PRIVATE crosspoint_test_common GTest::gtest_main)
target_compile_options(SdCardFontPsramTest PRIVATE -fno-exceptions)
gtest_discover_tests(SdCardFontPsramTest TEST_PREFIX "Psram.")
