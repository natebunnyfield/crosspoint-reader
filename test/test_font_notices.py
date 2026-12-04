"""licenses/fonts.txt must cover every font this repository distributes, and only those.

The public font workflow (release-fonts.yml) builds every family in sd-fonts.yaml
whose sources it can reach -- a download URL or a file committed under
lib/EpdFont/builtinFonts/source -- and copies licenses/fonts.txt beside the
output as LICENSE. A family added to the catalog without a notice would ship
without one; a family needing licensed outlines from local_fonts/ (which
never leave this machine) must not be named, since the repository does not
distribute it.

Run: python3 test/test_font_notices.py
"""

from pathlib import Path
import re
import unittest

import yaml

ROOT = Path(__file__).resolve().parents[1]
NOTICES = (ROOT / "licenses/fonts.txt").read_text(encoding="utf-8")
CATALOG = yaml.safe_load((ROOT / "lib/EpdFont/scripts/sd-fonts.yaml").read_text(encoding="utf-8"))
BAR = "=" * 72
TITLES = re.findall(rf"^{BAR}\n([^\n]+)\n", NOTICES, re.MULTILINE)

# Built only from local outlines, yet free to distribute and covered by a notice:
# a renamed derivative of TeX Gyre Heros (GUST Font License).
LOCAL_BUT_FREE = {"HerosTextCut"}


def sources(family):
    # A `from:` style is synthesized from another style of the same family, so it
    # adds no source of its own; counting it as "" used to make a family with one
    # neither public nor local-only, and the family escaped every check.
    return [
        spec.get("url") or spec.get("zip") or spec.get("path") or ""
        for spec in family["styles"].values()
        if "from" not in spec
    ]


def is_public(family):
    return all(s.startswith("http") or s.startswith("builtinFonts/") for s in sources(family))


def needs_local_outlines(family):
    # One local style is enough: the public workflow cannot build the family.
    return any(s.startswith("local_fonts/") for s in sources(family))


def named(name):
    return any(re.search(rf"\b{re.escape(name)}\b", title) for title in TITLES)


class FontNoticesTest(unittest.TestCase):
    def test_every_public_family_has_a_notice(self):
        missing = [f["name"] for f in CATALOG["families"] if is_public(f) and not named(f["name"])]
        self.assertEqual(missing, [])

    def test_installed_families_built_from_free_sources_have_a_notice(self):
        families = {f["name"]: f for f in CATALOG["families"]}
        missing = [
            name for name in CATALOG["installed_families"]
            if (is_public(families[name]) or name in LOCAL_BUT_FREE) and not named(name)
        ]
        self.assertEqual(missing, [])

    def test_no_family_needing_local_outlines_is_named(self):
        named_local = [
            f["name"] for f in CATALOG["families"]
            if needs_local_outlines(f) and f["name"] not in LOCAL_BUT_FREE
            and re.search(rf"\b{re.escape(f['name'])}\b", NOTICES)
        ]
        self.assertEqual(named_local, [])

    def test_builtin_firmware_fonts_have_a_notice(self):
        for name in ("LibreFranklin", "NotoSans", "iAWriterQuattro"):
            self.assertTrue(named(name), name)

    def test_shared_terms_are_present(self):
        self.assertIn("Shared OFL 1.1 terms", TITLES)
        self.assertIn("Shared GUST Font License terms", TITLES)


if __name__ == "__main__":
    unittest.main()
