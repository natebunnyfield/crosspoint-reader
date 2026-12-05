# The background-build heap gate's capability choice (util/BuildHeapGate.h).
# Header-only; one case reads EpubReaderActivity.cpp as SOURCE text, because
# the activity cannot link host-side here and the invariant is that the Picco
# path reads the caps this header picks.
add_executable(BuildHeapGateTest BuildHeapGateTest.cpp)
target_include_directories(BuildHeapGateTest PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/stubs ${REPO_ROOT}/src)
target_compile_definitions(BuildHeapGateTest PRIVATE
  CROSSPOINT_EPUB_READER_CPP="${REPO_ROOT}/src/activities/reader/EpubReaderActivity.cpp")
target_link_libraries(BuildHeapGateTest PRIVATE GTest::gtest_main)
add_test(NAME BuildHeapGateTest COMMAND BuildHeapGateTest)
