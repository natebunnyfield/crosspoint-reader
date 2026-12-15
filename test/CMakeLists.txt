cmake_minimum_required(VERSION 3.16)
project(crosspoint_reader_tests C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

include(FetchContent)

FetchContent_Declare(
  googletest
  GIT_REPOSITORY https://github.com/google/googletest.git
  GIT_TAG v1.17.0
)

set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
set(BUILD_GMOCK OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(googletest)

set(REPO_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/..")

add_library(crosspoint_test_common INTERFACE)
target_include_directories(crosspoint_test_common INTERFACE
  ${REPO_ROOT}
  ${REPO_ROOT}/lib
  # PlatformIO puts every lib/<name> directory on the include path, so firmware
  # sources include their siblings' headers FLAT (<EpdFontFamily.h>). Only the
  # one library that headers outside it include this way is listed: BookNotes.h
  # owns the missing-glyph ledger's lifetime and includes <MissingGlyphLedger.h>,
  # which otherwise breaks every suite that touches book notes at one remove --
  # hyphenation_eval was the first, and it has nothing to do with fonts.
  ${REPO_ROOT}/lib/EpdFont
)
target_compile_options(crosspoint_test_common INTERFACE
  -Wall
  -Wextra
  -pedantic
)

# crosspoint_add_theme_stack(): links the real UITheme + Lyra theme chain
# host-side. See test/cmake/HostThemeStack.cmake for what a caller must still
# supply.
include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/HostThemeStack.cmake)

# ---------------------------------------------------------------------------
# Two things this tree needs are absent from a `git worktree` and present only
# in the primary checkout, and BOTH fail silently rather than loudly:
#
#   .pio/libdeps  PlatformIO writes it per checkout. activity_input needs
#                 ArduinoJson from it and FATAL_ERRORs without it, so at least
#                 that one is loud.
#   fs_           the SD-card tree, gitignored (.gitignore:6). font_switch_churn
#                 and system_font GTEST_SKIP without fonts — nine tests quietly
#                 stop running and the suite still reports 100% pass.
#
# So resolve the primary checkout and fall back to it for both. Symlinking would
# also work but mutates the worktree, and a shared .pio/libdeps means a stray
# `pio run` here writes into the primary checkout's package tree.
find_package(Git QUIET)
execute_process(
  COMMAND ${GIT_EXECUTABLE} rev-parse --path-format=absolute --git-common-dir
  WORKING_DIRECTORY ${REPO_ROOT}
  OUTPUT_VARIABLE _cp_git_common
  OUTPUT_STRIP_TRAILING_WHITESPACE
  ERROR_QUIET
)
if(_cp_git_common)
  # <primary>/.git -> <primary>. Identical to REPO_ROOT outside a worktree.
  get_filename_component(CROSSPOINT_PRIMARY_ROOT "${_cp_git_common}" DIRECTORY)
endif()

# The SD-card tree the font suites read, exported to them as CROSSPOINT_TEST_SD.
# Empty means "none found" — those suites then skip, which is the honest answer.
set(CROSSPOINT_TEST_SD_DIR "")
if(EXISTS "${REPO_ROOT}/fs_")
  set(CROSSPOINT_TEST_SD_DIR "${REPO_ROOT}/fs_")
elseif(CROSSPOINT_PRIMARY_ROOT AND EXISTS "${CROSSPOINT_PRIMARY_ROOT}/fs_")
  set(CROSSPOINT_TEST_SD_DIR "${CROSSPOINT_PRIMARY_ROOT}/fs_")
  message(STATUS "SD-card tree: borrowing ${CROSSPOINT_TEST_SD_DIR} (this worktree has no fs_)")
endif()
if(NOT CROSSPOINT_TEST_SD_DIR)
  message(STATUS "SD-card tree: none found — the font suites will skip")
endif()

# ArduinoJson comes from PlatformIO's lib_deps, not the repo, so it exists only
# under .pio/libdeps after a pio build has run. Header-only, so an include path
# is all any suite needs; any env's copy will do, they are the same package.
# Empty means "not found" — the suites that need it FATAL_ERROR themselves.
file(GLOB _cp_arduinojson_dirs "${REPO_ROOT}/.pio/libdeps/*/ArduinoJson/src")
if(NOT _cp_arduinojson_dirs AND CROSSPOINT_PRIMARY_ROOT)
  file(GLOB _cp_arduinojson_dirs "${CROSSPOINT_PRIMARY_ROOT}/.pio/libdeps/*/ArduinoJson/src")
  if(_cp_arduinojson_dirs)
    message(STATUS "ArduinoJson: borrowing the primary checkout's (this worktree has no .pio)")
  endif()
endif()
set(CROSSPOINT_ARDUINOJSON_DIR "")
if(_cp_arduinojson_dirs)
  list(GET _cp_arduinojson_dirs 0 CROSSPOINT_ARDUINOJSON_DIR)
endif()

# JPEGDEC, same story as ArduinoJson with one addition: a pio build does not
# merely place it, it PATCHES it in place (scripts/patch_jpegdec.py). Any env's
# copy will do -- they are the same package and all get the same patches.
# progressive_jpeg FATAL_ERRORs on both an absent copy and an unpatched one.
file(GLOB _cp_jpegdec_dirs "${REPO_ROOT}/.pio/libdeps/*/JPEGDEC/src")
if(NOT _cp_jpegdec_dirs AND CROSSPOINT_PRIMARY_ROOT)
  file(GLOB _cp_jpegdec_dirs "${CROSSPOINT_PRIMARY_ROOT}/.pio/libdeps/*/JPEGDEC/src")
  if(_cp_jpegdec_dirs)
    message(STATUS "JPEGDEC: borrowing the primary checkout's (this worktree has no .pio)")
  endif()
endif()
set(CROSSPOINT_JPEGDEC_DIR "")
if(_cp_jpegdec_dirs)
  list(GET _cp_jpegdec_dirs 0 CROSSPOINT_JPEGDEC_DIR)
endif()

enable_testing()
include(GoogleTest)

add_subdirectory(streaming_json_parser)
add_subdirectory(release_json_parser)
add_subdirectory(differential_rounding)
add_subdirectory(font_decompressor)
add_subdirectory(spaced_sign_white)
add_subdirectory(missing_glyph_kern)
add_subdirectory(book_metadata_cache)
add_subdirectory(hyphenation_eval)
add_subdirectory(utf8_compose)
add_subdirectory(minibidi_arabic)
add_subdirectory(combining_marks)
add_subdirectory(font_activation)
add_subdirectory(holidays)
add_subdirectory(renderer_bounds)
add_subdirectory(rotated_text)
add_subdirectory(solid_blocks)
add_subdirectory(hires_shapes)
add_subdirectory(return_arrow)
add_subdirectory(image_polarity)
add_subdirectory(bmp_to_bmp)
add_subdirectory(url_utils)
add_subdirectory(dark_mode_polarity)
add_subdirectory(font_switch_churn)
add_subdirectory(sd_kern_measure)
add_subdirectory(sd_font_arrows)
add_subdirectory(system_font)
add_subdirectory(sleep_screen)
add_subdirectory(activity_input)
add_subdirectory(button_hold_timer)
add_subdirectory(home_landing)
add_subdirectory(word_anchor)
add_subdirectory(ble_keymap)
add_subdirectory(markdown_spans)
add_subdirectory(text_buffer)
add_subdirectory(note_naming)
add_subdirectory(keyboard_panel)
add_subdirectory(keyboard_touch)
add_subdirectory(picco_input)
add_subdirectory(editor_fonts)
add_subdirectory(reader_slot_label)
add_subdirectory(option_popup_window)
add_subdirectory(build_heap_gate)
add_subdirectory(ota_preflight)
add_subdirectory(saved_wifi_plan)
add_subdirectory(peer_url)
add_subdirectory(dav_path_decode)
add_subdirectory(build_html)
add_subdirectory(panel_idle_power)
add_subdirectory(stamp_app_desc)
add_subdirectory(app_only_upload)
add_subdirectory(check_board_tag)
add_subdirectory(untrusted_input)
add_subdirectory(malformed_font)
add_subdirectory(settings_display_order)
add_subdirectory(reader_typography_controls)
add_subdirectory(reader_font_sizes)
add_subdirectory(editor_font_preview)
add_subdirectory(omit_fonts)
add_subdirectory(plain_text_files)
add_subdirectory(path_containment)
add_subdirectory(low_battery_guard)
add_subdirectory(progress_file)
add_subdirectory(table_cell_label)
add_subdirectory(table_columns)
add_subdirectory(table_keep_together)
add_subdirectory(definition_list)
add_subdirectory(variation_selector)
add_subdirectory(cascade_lines)
add_subdirectory(toc_anchor_page)
add_subdirectory(auto_justify)
add_subdirectory(line_break_mode)
add_subdirectory(line_break_quality)
add_subdirectory(ligature_control)
add_subdirectory(read_aloud_capture)
add_subdirectory(page_text_metrics)
add_subdirectory(credential_integrity)
add_subdirectory(key_store)
add_subdirectory(single_line_field)
add_subdirectory(text_antialiasing)
add_subdirectory(progressive_jpeg)
add_subdirectory(ruby_serialization)
add_subdirectory(book_notes)
add_subdirectory(css_units)
add_subdirectory(xml_encodings)
add_subdirectory(missing_glyphs)
add_subdirectory(library_sync)
add_subdirectory(font_sync)
add_subdirectory(update_progress)
add_subdirectory(font_commit)
add_subdirectory(font_manifest)
add_subdirectory(log_ring)
add_subdirectory(http_body)
add_subdirectory(chapter_jump)
add_subdirectory(find_in_book)
add_subdirectory(toc_href_resolution)
add_subdirectory(justify_migration)
add_subdirectory(xml_parser_utils)
add_subdirectory(token_boundary)
add_subdirectory(html_to_plain_text)
add_subdirectory(css_parser)
add_subdirectory(font_cache_manager)
add_subdirectory(korean_line_breaking)
add_subdirectory(em_dash_line_breaking)
add_subdirectory(ligature_guard)
add_subdirectory(inflate_stream)
add_subdirectory(zip_file)
add_subdirectory(xtc_parser)
add_subdirectory(fs_helpers)
add_subdirectory(json_save_guard)


add_subdirectory(sd_card_font)
add_subdirectory(content_opf_parser)
add_subdirectory(glyph_bitmap)
add_subdirectory(font_preview_lines)
add_subdirectory(bmp_stream_writer)
