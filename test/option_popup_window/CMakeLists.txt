# OptionPopup's visible window (ported from upstream 20c086117). Header-only
# arithmetic (components/OptionPopupWindow.h); two cases read the theme and the
# popup as SOURCE text, because neither links host-side here and the invariant
# is that BOTH take the window from that one header.
add_executable(OptionPopupWindowTest OptionPopupWindowTest.cpp)
target_include_directories(OptionPopupWindowTest PRIVATE ${REPO_ROOT}/src)
target_compile_definitions(OptionPopupWindowTest PRIVATE
  CROSSPOINT_BASE_THEME_CPP="${REPO_ROOT}/src/components/themes/BaseTheme.cpp"
  CROSSPOINT_OPTION_POPUP_H="${REPO_ROOT}/src/components/OptionPopup.h")
target_link_libraries(OptionPopupWindowTest PRIVATE GTest::gtest_main)
add_test(NAME OptionPopupWindowTest COMMAND OptionPopupWindowTest)
