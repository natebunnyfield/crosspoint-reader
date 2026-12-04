# BmpToBmpConverter (upstream 60d3c8bbd): custom sleep images scaled to the
# screen. Links the real converter, Bitmap and BitmapHelpers against the host
# HAL in tools/calendar_preview (its display is the X3 panel, 792x528, so the
# portrait output is 528x792 at render scale 1). Print is a local stub.

set(CP_PREVIEW "${REPO_ROOT}/tools/calendar_preview")

add_executable(BmpToBmpTest
  BmpToBmpTest.cpp
  ${REPO_ROOT}/lib/BmpToBmpConverter/BmpToBmpConverter.cpp
  ${REPO_ROOT}/lib/GfxRenderer/Bitmap.cpp
  ${REPO_ROOT}/lib/GfxRenderer/BitmapHelpers.cpp
)

target_compile_options(BmpToBmpTest PRIVATE
  $<$<COMPILE_LANGUAGE:CXX>:-include$<SEMICOLON>Arduino.h>
)

target_include_directories(BmpToBmpTest PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/stubs
  ${CP_PREVIEW}
  ${REPO_ROOT}/lib/BmpToBmpConverter
  ${REPO_ROOT}/lib/GfxRenderer
  ${REPO_ROOT}/lib/Memory
)

target_link_libraries(BmpToBmpTest PRIVATE crosspoint_test_common GTest::gtest_main)
gtest_discover_tests(BmpToBmpTest)
