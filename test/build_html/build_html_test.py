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
    """rjsmin since upstream 057e16a45: comments go, literal contents stay, and the
    two patterns rjsmin corrupts stop the build instead."""

    def js(self, src):
        return minify_js(src, "page")

    def test_comments_go(self):
        out = self.js("let a = 1;\n\n  // note\nlet b = 2; /* block */ // trailing\n")
        self.assertNotIn("note", out)
        self.assertNotIn("block", out)
        self.assertNotIn("trailing", out)
        self.assertIn("let b=2", out)

    def test_template_literal_contents_stay(self):
        lit = "`body {\n  margin: 0;\n\n  // part of the string\n}`"
        self.assertIn(lit, self.js("const css = " + lit + ";\n// gone\nf();\n"))

    def test_string_and_regex_contents_stay(self):
        out = self.js("s = 'a // b'; t = \"/* c */\"; r = /[`/]/g;\n")
        for part in ["'a // b'", '"/* c */"', "/[`/]/g"]:
            self.assertIn(part, out)

    def test_division_after_a_keyword_named_property(self):
        self.assertIn("a.in/2", self.js("x = a.in / 2;\n"))

    def test_a_nested_template_literal_stops_the_build(self):
        with self.assertRaises(SystemExit):
            self.js("x = `a ${b ? `c` : ''}`;\n")

    def test_a_regex_after_an_arrow_stops_the_build_until_parenthesized(self):
        with self.assertRaises(SystemExit):
            self.js("f(x => /re/.test(x));\n")
        self.assertIn("(/re/)", self.js("f(x => (/re/).test(x));\n"))


@unittest.skipUnless(shutil.which("node"), "node not found")
class Gate(unittest.TestCase):
    def page(self, js):
        check_inline_scripts("page", minify_html(f"<html><script>{js}</script></html>", "page"))

    def test_accepts_a_classic_script(self):
        self.page("async function f() { await g(); return 1; }\nf();")

    def test_rejects_what_a_browser_rejects(self):
        for js in ['const r = await fetch("/x");', 'import x from "/y.js";', "return 1;", "let a = ;"]:
            with self.assertRaises(SystemExit, msg=js):
                self.page(js)


if __name__ == "__main__":
    unittest.main()
