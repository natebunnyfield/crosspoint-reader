"""scripts/build_html.py: the minifier keeps string contents, and the gate
parses a page's scripts as a browser does."""

import os
import pathlib
import runpy
import shutil
import tempfile
import unittest

SCRIPT = pathlib.Path(__file__).resolve().parents[2] / "scripts" / "build_html.py"

# The script does its work on import, over src/ below the working directory;
# an empty directory gives it nothing to do.
_old = os.getcwd()
with tempfile.TemporaryDirectory() as empty:
    os.chdir(empty)
    try:
        m = runpy.run_path(str(SCRIPT))
    finally:
        os.chdir(_old)
minify_js = m["minify_js"]
minify_html = m["minify_html"]
check_inline_scripts = m["check_inline_scripts"]


class MinifyJs(unittest.TestCase):
    def test_comments_and_blank_lines_go(self):
        self.assertEqual(minify_js("let a = 1;\n\n  // note\nlet b = 2; // kept\n"),
                         "let a = 1;\nlet b = 2; // kept\n")

    def test_template_literal_lines_stay(self):
        js = "const css = `body {\n  margin: 0;\n\n  // part of the string\n}`;\n\n// gone\nf();\n"
        self.assertEqual(minify_js(js), js.replace("\n\n// gone\n", "\n"))

    def test_nested_template_lines_stay(self):
        js = "x = `a ${list.map(i => { return `b\n\n${i}`; })}\n\n// c`;\n// gone\n"
        self.assertEqual(minify_js(js), js.replace("// gone\n", ""))

    def test_code_inside_a_substitution_is_still_code(self):
        self.assertEqual(minify_js("x = `a ${f(\n// note\n1)} b`;\n"), "x = `a ${f(\n1)} b`;\n")

    def test_continued_string_lines_stay(self):
        js = "x = 'a\\\n\\\n// b';\n"
        self.assertEqual(minify_js(js), js)

    def test_backtick_in_comment_string_or_regex_opens_nothing(self):
        for line in ["// a ` b", "/* a ` b */", "s = \"`\";", "s = 'it\\'s `';", "r = /[`/]/g;", "return /`/;"]:
            self.assertEqual(minify_js(line + "\n\n// gone\nf();\n").count("gone"), 0, line)

    def test_division_is_not_a_regex(self):
        self.assertEqual(minify_js("x = a / b; y = `1\n\n2` / c;\n\n"), "x = a / b; y = `1\n\n2` / c;\n")

    def test_operands_before_a_slash(self):
        for js in ["x = i++ / 2; s = `a\n\n// b`;\n",
                   "x = i++ / 2, s = `x\n\n// keep\n`;\ny = i-- / 2, t = 'a`';\n",
                   "x = a.in / 2; s = `k\n\nb`;\n",
                   "if (a) /`/.test(b);\ns = `k\n\n// b`;\nif (a) /'/.test(b);\n",
                   "x = f(a) / 2; s = `k\n\nb` / 2;\n"]:
            self.assertEqual(minify_js(js), js)

    def test_the_line_closing_a_block_comment_stays(self):
        self.assertEqual(minify_js("/*\n// */\nf();\n"), "/*\n// */\nf();\n")

    def test_a_literal_it_cannot_close_stops_the_build(self):
        with self.assertRaises(SystemExit):
            minify_js("x = `a\n")


@unittest.skipUnless(shutil.which("node"), "node not found")
class Gate(unittest.TestCase):
    def page(self, js):
        check_inline_scripts("page", minify_html(f"<html><script>{js}</script></html>"))

    def test_accepts_a_classic_script(self):
        self.page("async function f() { await g(); return 1; }\nf();")

    def test_rejects_what_a_browser_rejects(self):
        for js in ['const r = await fetch("/x");', 'import x from "/y.js";', "return 1;", "let a = ;"]:
            with self.assertRaises(SystemExit, msg=js):
                self.page(js)


if __name__ == "__main__":
    unittest.main()
