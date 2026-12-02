# scripts/build_html.py minifies the File Transfer pages and checks that their
# scripts still parse (R-16, R-17). Needs node, as the build's own check does.
find_package(Python3 COMPONENTS Interpreter REQUIRED)
add_test(NAME BuildHtmlTest
         COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/build_html_test.py)
