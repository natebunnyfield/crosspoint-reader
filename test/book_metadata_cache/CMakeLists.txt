# Cumulative spine sizes stay in book.bin (upstream 7365c1acd): RAM keeps one
# total per 32 items and one window. Real filesystem under HalStorage (the
# toc_href_resolution stub), a ZipFile stub that reports entry sizes by path.
add_executable(BookMetadataCacheTest
  BookMetadataCacheTest.cpp
  ${REPO_ROOT}/lib/Epub/Epub/BookMetadataCache.cpp
  ${REPO_ROOT}/lib/FsHelpers/FsHelpers.cpp
  ${REPO_ROOT}/lib/Utf8/Utf8.cpp
)

target_compile_options(BookMetadataCacheTest PRIVATE
  $<$<COMPILE_LANGUAGE:CXX>:-include$<SEMICOLON>Arduino.h>
)

target_include_directories(BookMetadataCacheTest BEFORE PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/stubs
  ${REPO_ROOT}/test/toc_href_resolution
)
target_include_directories(BookMetadataCacheTest PRIVATE
  ${REPO_ROOT}/test/activity_input/stubs
  ${REPO_ROOT}/test/host_stubs
  ${REPO_ROOT}/tools/calendar_preview
  ${REPO_ROOT}/lib/Epub
  ${REPO_ROOT}/lib/Memory
  ${REPO_ROOT}/lib/Serialization
  ${REPO_ROOT}/lib/FsHelpers
  ${REPO_ROOT}/lib/Utf8
)

target_link_libraries(BookMetadataCacheTest PRIVATE crosspoint_test_common GTest::gtest GTest::gtest_main)
gtest_discover_tests(BookMetadataCacheTest)
