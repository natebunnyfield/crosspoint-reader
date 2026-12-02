# The Picco's idle panel power-off (R-19), against the real HalDisplay.cpp.
add_executable(PanelIdlePowerTest
  PanelIdlePowerTest.cpp
  ${REPO_ROOT}/lib/hal/HalDisplay.cpp
)
target_include_directories(PanelIdlePowerTest PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/stubs
  ${REPO_ROOT}/lib/hal
)
target_compile_definitions(PanelIdlePowerTest PRIVATE
  FREEINK_DEVICE_PICCO=1
  CROSSPOINT_MAIN_CPP="${REPO_ROOT}/src/main.cpp"
)
target_link_libraries(PanelIdlePowerTest PRIVATE GTest::gtest_main)
add_test(NAME PanelIdlePowerTest COMMAND PanelIdlePowerTest)
