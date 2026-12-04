#!/usr/bin/env python3
"""Build SD card fonts from a declarative YAML config.

Reads sd-fonts.yaml, downloads any missing source fonts, and runs
fontconvert_sdcard.py in parallel for each family.

The "download" here is this script's own, on a developer's machine, fetching
source .ttf files it does not have. It is unrelated to the device-side font
download that used to exist -- that feature and its fonts.json manifest were
removed on 2026-08-10 (it could never install a family completely).

Usage:
    # Generate fonts (output in ./output/)
    python3 build-sd-fonts.py

    # Custom config / output paths
    python3 build-sd-fonts.py --config my-fonts.yaml --output-dir dist/

    # Generate only specific families
    python3 build-sd-fonts.py --only Literata,IBMPlexMono

    # Stream child process output for debugging
    python3 build-sd-fonts.py --verbose

    # Override the per-family timeout (default: 600s)
    python3 build-sd-fonts.py --timeout 1200
"""

import argparse
import hashlib
import os
import shutil
import subprocess
import sys
import tempfile
import threading
import time
import socket
import urllib.request
import zipfile
from concurrent.futures import ProcessPoolExecutor, as_completed
from pathlib import Path

import yaml

SCRIPT_DIR = Path(__file__).parent
FONTCONVERT = SCRIPT_DIR / "fontconvert_sdcard.py"
EPDFONTS_DIR = SCRIPT_DIR.parent  # lib/EpdFont
DEFAULT_CONFIG = SCRIPT_DIR / "sd-fonts.yaml"
DEFAULT_OUTPUT = SCRIPT_DIR / "output"
DOWNLOAD_DIR = SCRIPT_DIR / "downloaded_fonts"
INSTANCE_DIR = SCRIPT_DIR / "instanced_fonts"
PATCHED_DIR = SCRIPT_DIR / "patched_fonts"
SCALED_DIR = SCRIPT_DIR / "scaled_fonts"
# Every codepoint a family's own cmap misses is filled from a fallback face, so
# the fallback's coverage IS the shipped coverage for whatever `intervals:` asks
# for beyond the face -- see the "so the Noto fallback supplies them" notes
# throughout sd-fonts.yaml. The fallback is therefore chosen PER FAMILY, from
# what that family's intervals request, not one global default:
#
#   Latin-only intervals  -> Libre Franklin, committed, no network needed
#   anything wider        -> Noto Sans, downloaded into the gitignored cache
#
# History. b8023ff8 deleted Noto Sans from the fork (built-in UI face ruling)
# including its source TTFs, but left it wired in here, so every SD font build
# died at startup on the missing file. 77a5901b repointed the ONE global default
# at the committed Libre Franklin because that was "the one face guaranteed to
# be present"; it measured the cost on one latin-ext family (iA Writer Quattro)
# and ruled the loss acceptable there, which it is. What it could not cover with
# that measurement is the families whose intervals ask for Greek, Cyrillic, math
# and symbols: Libre Franklin is Latin-only, so those came back EMPTY, and a
# routine `install-sim-fonts.py` rebuild silently shipped a worse font than the
# cards already carry -- TeXGyreSchola 1683 -> 997 glyphs per style, Coelacanth
# 1642 -> 1415, LibreFranklin 1676 -> 895, with no error at any point.
#
# Its own coverage note pointed here: "A future CJK, Arabic or Hebrew family
# needs its own fallback passed per-family, not this default." Selecting per
# family fixes the coverage loss without paying for it on the Latin-only
# families, where filling Latin Extended-B and exotic punctuation from Noto adds
# ~385 glyphs per style and ~50% file size for glyphs 77a5901b already ruled
# unnecessary (measured on iA Writer Quattro and Libris ADF, 2026-08-12).
#
# Noto is fetched rather than committed: it is the mechanism sd-fonts.yaml
# already uses for nearly every family source, and the one lib/EpdFont/
# builtinFonts/source/.gitignore describes ("Fonts like NotoSansCJK are
# downloaded on demand by build-sd-fonts.py"). This URL's cmap is
# codepoint-identical to the repo copy b8023ff8 deleted over the `reading`,
# `latin-ext,greek,cyrillic` and `latin-ext` interval sets (verified
# 2026-08-12), so a rebuild reproduces the shipped .cpfonts' coverage exactly.
#
# Noto Sans is still Latin+Greek+Cyrillic+symbols only. A future CJK, Arabic or
# Hebrew family needs its own fallback named in its recipe, not either of these.
LATIN_FALLBACK_FONT = EPDFONTS_DIR / "builtinFonts/source/LibreFranklin/LibreFranklin-Regular.ttf"
BROAD_FALLBACK_URL = (
    "https://raw.githubusercontent.com/notofonts/notofonts.github.io/"
    "main/fonts/NotoSans/unhinted/ttf/NotoSans-Regular.ttf"
)
BROAD_FALLBACK_FONT = DOWNLOAD_DIR / "_fallback" / "NotoSans-Regular.ttf"

# THE SYMBOL FACE, appended to every non-Latin fallback chain.
#
# NotoSans-Regular does not contain the Arrows block (U+2190-21FF) -- Noto keeps
# arrows in NotoSansSymbols, a face this project did not have. `reading` asks
# for U+2150-22FF, so before this the only family that shipped arrows was the
# one whose OWN face has them, and every other family silently lost them.
# Reported 2026-08-17: "only edgar seems to have unicode arrows", corrected by
# the owner to "it is texgyre not edgar" -- and the built fonts agree with the
# correction, not the first report.
#
# TEX GYRE SCHOLA, not NotoSansSymbols, by owner ruling the same day: "can the
# missing characters in libre franklin be sourced from texgyre instead? drop
# noto." It is already a shipped family here, so this adds no new dependency,
# and it carries U+2190-2193 natively.
#
# It goes LAST in the chain, so it only ever fills what neither the family nor
# the primary fallback has. That ordering is what keeps a serif face from
# restyling glyphs a sans family already provides -- it supplies the arrows
# nobody else has and nothing more.
#
# NOTE ON "drop noto", which was NOT taken and is a question back to the owner:
# TeX Gyre Schola carries 1,053 codepoints against Noto Sans's 2,965, and has no
# Greek or Cyrillic. Measured per family, replacing Noto with it outright takes
# Coelacanth from 79 uncovered codepoints to 1,123 and Edgar from 1,301 to
# 2,692. So Noto stays as the PRIMARY fallback and TeX Gyre is appended after
# it; dropping Noto entirely is a separate, much larger decision.
SYMBOL_FALLBACK_URL = (
    "https://mirrors.ctan.org/fonts/tex-gyre/opentype/texgyreschola-regular.otf"
)
SYMBOL_FALLBACK_FONT = DOWNLOAD_DIR / "_fallback" / "texgyreschola-regular.otf"

# THE LAST RESORT, and the only face that can answer for the Arrows block.
#
# Measured coverage of U+2190-21FF: TeX Gyre Schola 4/128, Noto Sans 0/128,
# NotoSansSymbols 10/128, NotoSansMath 112/128 -- and of the nine arrows a
# reader actually meets (left/right/up/down, both bidirectionals, hook, return,
# and the three double-struck), Math has 9/9 and Schola has 2.
#
# So "drop noto" cannot be taken literally AND keep the arrows: no face already
# in this project carries them. This one sits LAST, behind both TeX Gyre and
# Noto Sans, so it only ever draws a glyph neither of them has.
MATH_FALLBACK_URL = (
    "https://raw.githubusercontent.com/notofonts/notofonts.github.io/"
    "main/fonts/NotoSansMath/hinted/ttf/NotoSansMath-Regular.ttf"
)
MATH_FALLBACK_FONT = DOWNLOAD_DIR / "_fallback" / "NotoSansMath-Regular.ttf"

# THE DINGBAT TAIL. Found 2026-08-20 by diffing the claude-tools epubs against
# installed coverage: U+2717 BALLOT X (tico-spanish-sealed.epub uses it beside
# the U+2713 check Edgar carries) was requested by every `reading` family and
# pruned from every one, because none of the three faces above has ANY of the
# Dingbats block -- NotoSansMath is math, NotoSans proper has none, and plain
# NotoSansSymbols (the first one, 846 glyphs) surprisingly has none either;
# probed directly, only Symbols2 (2,660 glyphs) carries 2700-27BF. Sits LAST so
# it only ever answers for what every other face lacks.
DINGBAT_FALLBACK_URL = (
    "https://raw.githubusercontent.com/notofonts/notofonts.github.io/"
    "main/fonts/NotoSansSymbols2/hinted/ttf/NotoSansSymbols2-Regular.ttf"
)
DINGBAT_FALLBACK_FONT = DOWNLOAD_DIR / "_fallback" / "NotoSansSymbols2-Regular.ttf"

# The blocks Libre Franklin is qualified to serve: Latin proper, its phonetic
# and combining companions, the Latin Extended Additional/Vietnamese block,
# General Punctuation and the f-ligatures -- exactly the reach 77a5901b measured
# it over. `latin-ext` resolves inside this set; `reading`, `greek`, `cyrillic`,
# `symbols` and the rest do not.
LATIN_FALLBACK_RANGES = [
    (0x0000, 0x024F),  # ASCII, Latin-1, Latin Extended-A/B
    (0x02B0, 0x02FF),  # Spacing modifier letters
    (0x0300, 0x036F),  # Combining diacritics
    (0x1E00, 0x1EFF),  # Latin Extended Additional (Vietnamese)
    (0x2000, 0x206F),  # General punctuation
    (0xFB00, 0xFB06),  # f-ligatures
    (0xFFFD, 0xFFFD),  # Replacement char, appended to every interval set
]


def fallback_font_for(intervals: str) -> Path:
    """The PRIMARY fallback face for one family, from its `intervals:` string.

    Libre Franklin when every requested codepoint is Latin (committed, offline,
    and what 77a5901b measured); Noto Sans otherwise.
    """
    from fontconvert_sdcard import resolve_intervals

    for start, end in resolve_intervals(intervals):
        if not any(lo <= start and end <= hi for lo, hi in LATIN_FALLBACK_RANGES):
            return BROAD_FALLBACK_FONT
    return LATIN_FALLBACK_FONT


def fallback_chain_for(intervals: str) -> list[Path]:
    """Every fallback face for one family, in the order they are tried.

    TEX GYRE SCHOLA FIRST, by owner ruling 2026-08-17 ("make texgyre with
    primary", after "can the missing characters in libre franklin be sourced
    from texgyre instead? drop noto"). It is a shipped family here rather than a
    downloaded stranger, and it carries the arrows that started this.

    NOTO STAYS BEHIND IT, and that is the half the owner did not ask for and
    should know about: TeX Gyre Schola has 1,053 codepoints to Noto Sans's
    2,965, and no Greek or Cyrillic at all. Measured, replacing Noto outright
    rather than ordering ahead of it takes Coelacanth from 79 uncovered
    codepoints to 1,123 and Edgar from 1,301 to 2,692. Ordering TeX Gyre first
    gives every glyph it HAS to it -- which is the instruction -- while leaving
    Noto to answer for the Greek and Cyrillic it does not have. Deleting Noto is
    one line from here if that is wanted.

    A Latin-only family keeps its single committed face: nothing it can ask for
    reaches the blocks this is about.
    """
    primary = fallback_font_for(intervals)
    if primary == LATIN_FALLBACK_FONT:
        return [primary]
    return [SYMBOL_FALLBACK_FONT, primary, MATH_FALLBACK_FONT, DINGBAT_FALLBACK_FONT]


_orig_getaddrinfo = socket.getaddrinfo


def _ipv4_only_getaddrinfo(*args, **kwargs):
    """getaddrinfo variant that drops AAAA records (IPv4 only)."""
    return [ai for ai in _orig_getaddrinfo(*args, **kwargs) if ai[0] == socket.AF_INET]


def download_font(url: str, dest: Path, retries: int = 3) -> Path:
    """Download a font file if not already cached. Returns the local path.

    Some sources (e.g. mirrors.ctan.org) are round-robin redirectors that land
    on a different mirror each request; a mirror may advertise an IPv6 address a
    host without an IPv6 route cannot reach ([Errno 101] Network is unreachable).
    Retry on failure, forcing IPv4 resolution after the first attempt.
    """
    if dest.exists():
        return dest
    dest.parent.mkdir(parents=True, exist_ok=True)
    print(f"  Downloading {dest.name}...")
    last_err = None
    for attempt in range(1, retries + 1):
        force_ipv4 = attempt > 1
        if force_ipv4:
            socket.getaddrinfo = _ipv4_only_getaddrinfo
        try:
            urllib.request.urlretrieve(url, dest)
            break
        except Exception as e:  # noqa: BLE001 - reported via RuntimeError below
            last_err = e
            dest.unlink(missing_ok=True)
            if attempt < retries:
                print(f"  Attempt {attempt} failed ({e}); retrying (IPv4-only)...")
        finally:
            if force_ipv4:
                socket.getaddrinfo = _orig_getaddrinfo
    else:
        raise RuntimeError(f"Failed to download {url}: {last_err}") from last_err
    size_kb = dest.stat().st_size / 1024
    print(f"  Downloaded {dest.name} ({size_kb:.0f} KB)")
    return dest


def extract_static_instance(source_path: Path, axes: dict, family_name: str, style_name: str) -> Path:
    """Use fonttools instancer to pin variable font axes, producing a static TTF.

    Caches the result in INSTANCE_DIR/<family>/<style>_<axes>_<mtime>.ttf.
    Returns the path to the static font file.
    """
    from fontTools.varLib.instancer import instantiateVariableFont
    from fontTools.ttLib import TTFont

    mtime = int(source_path.stat().st_mtime)
    axis_key = "_".join(f"{k}{v}" for k, v in sorted(axes.items()))
    cache_name = f"{style_name}_{axis_key}_{mtime}.ttf"
    cached = INSTANCE_DIR / family_name / cache_name

    if cached.exists():
        return cached

    # Clean old cached instances for this style
    cached.parent.mkdir(parents=True, exist_ok=True)
    for old in cached.parent.glob(f"{style_name}_*.ttf"):
        old.unlink()

    print(f"  Extracting static instance: {family_name}/{style_name} ({axis_key})")
    # Atomic write: save to a temp file first, then rename. A crash or save()
    # exception would otherwise leave a corrupt `cached` file that future runs
    # would happily reuse via the `cached.exists()` check above.
    tmp_fd, tmp_name = tempfile.mkstemp(suffix=".ttf", dir=cached.parent)
    os.close(tmp_fd)
    tmp_path = Path(tmp_name)
    # Keep separate handles for the source variable font and the static
    # instance: instantiateVariableFont with default inplace=False returns a
    # *new* TTFont, so rebinding `font` would otherwise strand the source's
    # file handle open until GC runs.
    #
    # updateFontNames=True   — rewrite the name table so the saved font
    #                          reports its weight/style accurately rather
    #                          than retaining the variable-font names.
    # optimize=False         — skip the gvar interpolation optimisation;
    #                          fully pinning every axis drops gvar anyway,
    #                          so the work would be wasted.
    source_font = TTFont(str(source_path))
    try:
        # updateFontNames=True rewrites the name table from the STAT axis-value
        # records, which only exist for NAMED instances -- it raises
        # "Cannot find Axis Values {...}" the moment you pin an axis to a
        # coordinate the foundry did not name. Pinning an unnamed coordinate is
        # the entire point of a variable font (Junicode's ENLA x-height axis is
        # continuous 0-100 with no named stops at all), so fall back to leaving
        # the names alone. Nothing downstream reads them: the family name comes
        # from the yaml and the converter reads outlines.
        try:
            font = instantiateVariableFont(source_font, axes, updateFontNames=True, optimize=False)
        except Exception as name_err:  # noqa: BLE001 - reported, then retried
            print(f"  (unnamed axis position, keeping source names: {name_err})")
            source_font.close()
            source_font = TTFont(str(source_path))
            font = instantiateVariableFont(source_font, axes, updateFontNames=False, optimize=False)
        try:
            font.save(str(tmp_path))
        finally:
            font.close()
    except Exception:
        tmp_path.unlink(missing_ok=True)
        raise
    finally:
        source_font.close()
    tmp_path.replace(cached)

    return cached


def apply_cmap_drops(source_path: Path, codepoints, family_name: str, style_name: str) -> Path:
    """Delete cmap entries so the Noto fallback fills those codepoints instead.

    For sources whose cmap points at the WRONG outline. fontconvert_sdcard.py
    reaches for the fallback face only when `face.get_char_index(cp) == 0`
    (see its `load_glyph`), so a codepoint that maps to a real-but-wrong glyph
    renders that wrong glyph and never falls back. Removing the entry is the
    only lever: the font has no correct outline to point at.

    Not a styling knob — reach for it only with a rendered contact sheet
    showing the wrong letter, and list the exact codepoints. Narrowing the
    family's `intervals:` would NOT work: a codepoint outside every interval is
    dropped from the build entirely rather than fallen back.

    Patched into PATCHED_DIR/<family>/cmap/, a directory of its own so
    apply_metrics_override's stale-file sweep (which globs `<style>_*` in
    PATCHED_DIR/<family>/) cannot delete this function's output — which is its
    input when both are configured.
    """
    from fontTools.ttLib import TTFont

    wanted = sorted({int(c) for c in codepoints})
    if not wanted:
        return source_path

    mtime = int(source_path.stat().st_mtime)
    key = "_".join(f"{c:04X}" for c in wanted)
    cached = PATCHED_DIR / family_name / "cmap" / f"{style_name}_{key}_{mtime}{source_path.suffix}"
    if cached.exists():
        return cached

    cached.parent.mkdir(parents=True, exist_ok=True)
    for old in cached.parent.glob(f"{style_name}_*{source_path.suffix}"):
        old.unlink()

    # recalcBBoxes=False for the same reason apply_metrics_override needs it:
    # re-walking CFF charstrings crashes on seac-style endchar.
    font = TTFont(str(source_path), recalcBBoxes=False, recalcTimestamp=False)
    try:
        dropped = 0
        for table in font["cmap"].tables:
            for cp in wanted:
                if cp in table.cmap:
                    del table.cmap[cp]
                    dropped += 1
        print(f"  Dropping {len(wanted)} cmap codepoints: {family_name}/{style_name} "
              f"({dropped} subtable entries) -> Noto fallback")
        tmp_fd, tmp_name = tempfile.mkstemp(suffix=source_path.suffix, dir=cached.parent)
        os.close(tmp_fd)
        tmp_path = Path(tmp_name)
        try:
            font.save(str(tmp_path))
        except Exception:
            tmp_path.unlink(missing_ok=True)
            raise
    finally:
        font.close()
    tmp_path.replace(cached)
    return cached


# name -> the component glyphs it is built from. Only the Unicode presentation
# forms are buildable, because `fontconvert_sdcard.py`'s extractor keeps a
# ligature only when its OUTPUT has a cmap entry or its INPUT sequence is in
# that file's STANDARD_LIGATURE_MAP, and `is_presentation_ligature()` then
# restricts the output to U+FB00-FB06 or the PUA. Anything else -- oe, ae, ij --
# is a LETTER substitution and is refused downstream anyway, correctly: nothing
# in this pipeline knows the book's language.
# name -> (output codepoint, component codepoints). Addressed by CODEPOINT and
# never by glyph name: a face is free to call its U+FB01 glyph `fi`, `f_i` or
# `uniFB01`, and the first version of this stage assumed `fi` and would have
# told an AGL-named face that it "does not draw" a ligature it draws. The name
# is then looked up through the face's own cmap, which also makes it impossible
# to emit `sub f i by fi;` against a glyph that is NOT the U+FB01 one -- a
# mis-mapped `fi` used to be accepted here and silently dropped downstream as a
# LETTER substitution, on stderr a default build discards.
SYNTH_LIGATURE_CODEPOINTS = {
    "ff":  (0xFB00, (0x0066, 0x0066)),
    "fi":  (0xFB01, (0x0066, 0x0069)),
    "fl":  (0xFB02, (0x0066, 0x006C)),
    "ffi": (0xFB03, (0x0066, 0x0066, 0x0069)),
    "ffl": (0xFB04, (0x0066, 0x0066, 0x006C)),
    "st":  (0xFB06, (0x0073, 0x0074)),
}

# Bumped whenever the rules this stage writes, or the way it writes them,
# change. It is part of the cache key: without it a patched file produced by an
# older, WRONGER version of this function stays eligible forever, because the
# key's other components (source mtime, requested names) do not move when this
# file is edited. That is not hypothetical -- the `tables={"GSUB"}` fix below
# changed the output of this stage and nothing in the old key noticed.
SYNTH_LIGATURE_STAGE_VERSION = 4


def _load_fontconvert():
    """Import fontconvert_sdcard.py as a module, for its interval and ligature logic.

    The build normally shells out to it. Re-implementing `resolve_intervals` or
    the extractor's filters here would put one rule in two places, and the whole
    point of the post-condition below is to ask the REAL consumer whether it can
    see the ligature -- an approximation of it would answer for a different
    program.
    """
    import importlib.util
    # SCRIPT_DIR on sys.path first: fontconvert_sdcard.py does
    # `from cpfont_version import CPFONT_VERSION` at import time, which resolves
    # only because it is normally run as a script FROM this directory.
    if str(SCRIPT_DIR) not in sys.path:
        sys.path.insert(0, str(SCRIPT_DIR))
    spec = importlib.util.spec_from_file_location("fontconvert_sdcard", FONTCONVERT)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def _verify_synth_ligatures(cached: Path, names: list, intervals: str,
                            family_name: str, style_name: str) -> Path:
    """POST-CONDITION: ask the real consumer whether it can see what we wrote.

    `apply_synth_ligatures`'s other checks prove nothing was LOST. This proves
    something was GAINED, which is the half the first version did not have --
    and there are at least three silent routes from "liga written" to "ligs=0
    in the .cpfont", none of which any other check catches:

      1. `intervals:` that does not cover U+FB00-FB06. The extractor drops the
         pair with a bare `continue`. Only latin-ext, reading and builtin carry
         the block; ascii, latin1, greek, cyrillic and the rest do not.
      2. `ffi`/`ffl` requested without `ff`. The extractor decomposes a 3-glyph
         ligature into chained pairs and drops the chain when the prefix has no
         rule of its own.
      3. a ligature glyph mapped outside U+FB00-FB06, which
         `is_presentation_ligature()` refuses as a LETTER substitution.

    All three print to fontconvert's stderr, and build-sd-fonts echoes only
    lines containing "PRUNED" on success -- so all three are invisible in a
    default build. Hence a gate rather than a comment.

    It runs on the CACHE-HIT path too, deliberately: the patched file does not
    depend on `intervals:`, so a family that narrows its intervals would
    otherwise keep a cached file that is fine on its own terms and produces no
    ligatures at all in the build that uses it.
    """
    fc = _load_fontconvert()
    resolved = fc.resolve_intervals(intervals)
    codepoints = [cp for lo, hi in resolved for cp in range(lo, hi + 1)]
    seen = {lig_cp for _, lig_cp in fc.extract_ligatures_fonttools(str(cached), codepoints)}
    wanted = {SYNTH_LIGATURE_CODEPOINTS[n][0] for n in names}
    lost = sorted(wanted - seen)
    if lost:
        cached.unlink(missing_ok=True)
        raise RuntimeError(
            f"{family_name}/{style_name}: wrote `liga` for {', '.join(names)}, but "
            f"fontconvert's own extractor cannot see "
            f"{', '.join('U+%04X' % cp for cp in lost)} under intervals '{intervals}'. "
            f"Most likely the intervals do not cover U+FB00-FB06, or a 3-glyph ligature "
            f"was requested without its 2-glyph prefix.")
    return cached


def _ligature_lookups(font):
    """Every LigatureSubst lookup reachable from `liga`/`rlig`, resolving extensions."""
    if "GSUB" not in font or font["GSUB"].table is None:
        return []
    gsub = font["GSUB"].table
    if gsub.FeatureList is None or gsub.LookupList is None:
        return []
    want = set()
    for fr in gsub.FeatureList.FeatureRecord:
        if fr.FeatureTag in ("liga", "rlig"):
            want.update(fr.Feature.LookupListIndex)
    out = []
    for li in sorted(want):
        for st in gsub.LookupList.Lookup[li].SubTable:
            st = st.ExtSubTable if hasattr(st, "ExtSubTable") else st
            if hasattr(st, "ligatures"):
                out.append(st)
    return out


def _merge_ligature_rules(font, names, family_name, style_name):
    """Append the missing ligature rules to the face's OWN liga lookup.

    Adds nothing else and replaces nothing: the other features, the other
    lookups, GPOS and every other table are the bytes they were. Refuses a rule
    the face already has, so a foundry that adds f+i in a later release gets
    re-examined rather than silently double-mapped.
    """
    from fontTools.ttLib.tables import otTables

    cmap = font.getBestCmap() or {}
    glyphs = set(font.getGlyphOrder())
    subtables = _ligature_lookups(font)
    if not subtables:
        raise RuntimeError(f"{family_name}/{style_name}: no ligature lookup to merge into")
    target = subtables[0]

    added = []
    # A style where every requested rule was already present adds nothing, and
    # that is a valid outcome -- see the `already` branch below.
    for n in names:
        lig_cp, comp_cps = SYNTH_LIGATURE_CODEPOINTS[n]
        need = [lig_cp] + list(comp_cps)
        unmapped = [cp for cp in need if cp not in cmap]
        if unmapped:
            raise RuntimeError(
                f"{family_name}/{style_name}: synth_ligatures '{n}' needs "
                f"{', '.join('U+%04X' % cp for cp in unmapped)}, which this face does not map.")
        out_glyph = cmap[lig_cp]
        comps = [cmap[cp] for cp in comp_cps]
        if any(g not in glyphs for g in [out_glyph] + comps):
            raise RuntimeError(f"{family_name}/{style_name}: '{n}' maps to a glyph not in the order")
        first, rest = comps[0], comps[1:]
        # ALREADY THERE IS SUCCESS, NOT A CONFLICT. `synth_ligatures:` is a
        # FAMILY key and a family can mix sources -- Doves borrows Junicode for
        # its italic, and Junicode has had f+i all along. Refusing the build
        # because one style already does what was asked for would make the key
        # unusable on exactly the families that need it most. The requested
        # end state is "this ligature fires", and it already does; the
        # post-condition below still proves it through the real extractor, so
        # a face that only APPEARS to have the rule is still caught.
        already = None
        for st in subtables:
            for lig in st.ligatures.get(first, []):
                if list(lig.Component) == rest:
                    already = lig.LigGlyph
        if already is not None:
            print(f"  liga already present: {family_name}/{style_name} {n} "
                  f"({' '.join(comps)} -> {already}), left alone")
            continue
        lig = otTables.Ligature()
        lig.Component = rest
        lig.LigGlyph = out_glyph
        lig.CompCount = len(comps)
        target.ligatures.setdefault(first, []).append(lig)
        # Longest first: OpenType matches ligatures in list order, so an f+i
        # appended ahead of nothing is fine, but a two-glyph rule sitting before
        # a three-glyph one would shadow it.
        target.ligatures[first].sort(key=lambda L: -len(L.Component))
        added.append(n)
    return added


def apply_synth_ligatures(source_path: Path, ligatures: list, intervals: str,
                          family_name: str, style_name: str) -> Path:
    """Write a minimal `liga` feature into a face that draws ligatures but has no GSUB.

    Some commercial cuts ship the ligature OUTLINES and cmap them at
    U+FB01/FB02 while carrying no `liga` rule to reach them -- DTL Romulus has
    no GSUB table at all, DTL Fleischmann has one holding zero features. The
    glyphs are there and the reader would use them; nothing in the file says
    when. This stage supplies the missing rule and nothing else.

    **It never invents an outline.** Every name listed must already exist as a
    glyph in the face, with a cmap entry, and so must each of its components --
    otherwise this raises rather than silently shipping a shorter list. A face
    with no `ff` drawn cannot get an `ff` ligature here; that would be drawing,
    not patching, and is out of scope for a build script.

    **It refuses a face that already has `liga` or `rlig`.** A source that
    gains one in a later release must be re-examined rather than patched over,
    since the foundry's own rules are authoritative and would now be competing
    with these.

    Cached in PATCHED_DIR/<family>/liga/, its own directory for the same reason
    apply_cmap_drops has one: apply_metrics_override's stale-file sweep globs
    `<style>_*` directly in PATCHED_DIR/<family>/ and would otherwise delete
    this function's output, which is that function's input.
    """
    from fontTools.ttLib import TTFont
    from fontTools.feaLib.builder import addOpenTypeFeaturesFromString

    names = [str(n) for n in ligatures]
    if not names:
        return source_path
    unknown = [n for n in names if n not in SYNTH_LIGATURE_CODEPOINTS]
    if unknown:
        raise RuntimeError(
            f"{family_name}/{style_name}: synth_ligatures names {unknown}, which are not "
            f"buildable presentation forms. Allowed: {sorted(SYNTH_LIGATURE_CODEPOINTS)}")

    mtime = int(source_path.stat().st_mtime)
    stamp = hashlib.sha1(
        repr((SYNTH_LIGATURE_STAGE_VERSION, sorted(names),
              sorted(SYNTH_LIGATURE_CODEPOINTS.items()))).encode()).hexdigest()[:8]
    key = "-".join(names)
    cached = (PATCHED_DIR / family_name / "liga"
              / f"{style_name}_{key}_{stamp}_{mtime}{source_path.suffix}")
    if cached.exists():
        return _verify_synth_ligatures(cached, names, intervals, family_name, style_name)

    cached.parent.mkdir(parents=True, exist_ok=True)
    for old in cached.parent.glob(f"{style_name}_*{source_path.suffix}"):
        old.unlink()

    font = TTFont(str(source_path), recalcBBoxes=False, recalcTimestamp=False)
    try:
        if "GSUB" in font:
            gsub = font["GSUB"].table
            existing = set()
            if gsub is not None and gsub.FeatureList is not None:
                existing = {fr.FeatureTag for fr in gsub.FeatureList.FeatureRecord}
            if existing:
                # TWO PATHS FROM HERE, and which one runs is decided by whether
                # the face already has a `liga`/`rlig` LIGATURE lookup to add to.
                #
                # feaLib REPLACES the GSUB table rather than merging into it, so
                # writing `liga` into a face carrying smcp/onum/frac/dlig would
                # delete those too -- the silent kind of loss the GPOS bug was.
                # For a face with OTHER features but no ligature lookup there is
                # nothing safe to do, so it is still refused.
                #
                # But a face can DRAW a ligature, cmap it, and simply have no
                # rule reaching it, while carrying twenty other features that
                # must survive. Doves Type Text is exactly that: `liga` covers
                # ff, fl, ffi and ffl and has no f+i rule at all, and the face
                # also carries calt, ccmp, smcp, ss01-ss08 and swsh. Replacing
                # its GSUB to add one rule would cost all of them. So when a
                # ligature lookup exists we MERGE into it -- appending a
                # LigatureSubst entry with fontTools, touching no other lookup,
                # no other feature and no other table.
                if not _ligature_lookups(font):
                    raise RuntimeError(
                        f"{family_name}/{style_name}: source has GSUB features "
                        f"{sorted(existing)} but no liga/rlig ligature lookup to merge into. "
                        f"This stage would have to REPLACE GSUB and delete them. "
                        f"Remove synth_ligatures: -- the foundry's own rules win.")
                merged = _merge_ligature_rules(font, names, family_name, style_name)
                if "DSIG" in font:
                    del font["DSIG"]
                tmp_fd, tmp_name = tempfile.mkstemp(suffix=source_path.suffix, dir=cached.parent)
                os.close(tmp_fd)
                tmp_path = Path(tmp_name)
                try:
                    font.save(str(tmp_path))
                except Exception:
                    tmp_path.unlink(missing_ok=True)
                    raise
                font.close()
                tmp_path.replace(cached)
                print(f"  Merged liga: {family_name}/{style_name} -> {', '.join(merged)} "
                      f"(into the face's own lookup; {len(existing)} features preserved)")
                return _verify_synth_ligatures(cached, names, intervals, family_name, style_name)

        # `or {}` because a face with only a Mac (1,0) cmap returns None here,
        # and build_family catches RuntimeError only -- an AttributeError would
        # escape the worker and kill the whole run with a traceback instead of
        # one clean FAILED line. Same defence as fontconvert_sdcard.py:241.
        cmap = font.getBestCmap() or {}
        glyphs = set(font.getGlyphOrder())
        rules = []
        for n in names:
            lig_cp, comp_cps = SYNTH_LIGATURE_CODEPOINTS[n]
            need = [lig_cp] + list(comp_cps)
            unmapped = [cp for cp in need if cp not in cmap]
            if unmapped:
                raise RuntimeError(
                    f"{family_name}/{style_name}: synth_ligatures '{n}' needs "
                    f"{', '.join('U+%04X' % cp for cp in unmapped)}, which this face does not "
                    f"map. This stage patches, it does not draw -- drop '{n}' from the list.")
            absent = [cmap[cp] for cp in need if cmap[cp] not in glyphs]
            if absent:
                raise RuntimeError(
                    f"{family_name}/{style_name}: '{n}' maps to glyph(s) {absent} that are not "
                    f"in the glyph order. The face's cmap disagrees with itself.")
            out_glyph = cmap[lig_cp]
            comp_glyphs = " ".join(cmap[cp] for cp in comp_cps)
            rules.append(f"    sub {comp_glyphs} by {out_glyph};")

        fea = ("languagesystem DFLT dflt;\n"
               "languagesystem latn dflt;\n"
               "feature liga {\n" + "\n".join(rules) + "\n} liga;\n")
        print(f"  Synthesising liga: {family_name}/{style_name} -> {', '.join(names)}")

        # `tables={"GSUB"}` is LOAD-BEARING, not tidiness. Without it feaLib
        # builds every table the feature file could describe and REPLACES them
        # -- and a .fea with no positioning rules builds an empty GPOS, so the
        # face's kerning is deleted. Caught 2026-09-06 on DTL Romulus: the
        # first cut of this stage dropped GPOS from all four styles, and only
        # the bold showed it (kernL=0), because the other three happen to carry
        # a legacy `kern` table that the converter also reads and that survived.
        # All four faces hold ~1410 pairs; three of them were quietly reading
        # them from the fallback path while the bold had none left.
        gpos_before = None
        if "GPOS" in font and font["GPOS"].table is not None:
            gpos_before = len(font["GPOS"].table.LookupList.Lookup or []) \
                if font["GPOS"].table.LookupList is not None else 0
        addOpenTypeFeaturesFromString(font, fea, tables={"GSUB"})
        gpos_after = None
        if "GPOS" in font and font["GPOS"].table is not None:
            gpos_after = len(font["GPOS"].table.LookupList.Lookup or []) \
                if font["GPOS"].table.LookupList is not None else 0
        if gpos_before != gpos_after:
            raise RuntimeError(
                f"{family_name}/{style_name}: writing `liga` changed GPOS from "
                f"{gpos_before} lookups to {gpos_after}. This stage must add a "
                f"substitution and touch nothing else -- kerning would be lost "
                f"silently in any style with no legacy `kern` table to fall back on.")

        # The signature covered the bytes this stage just changed, so it is now
        # a signature over something that no longer exists.
        if "DSIG" in font:
            del font["DSIG"]

        tmp_fd, tmp_name = tempfile.mkstemp(suffix=source_path.suffix, dir=cached.parent)
        os.close(tmp_fd)
        tmp_path = Path(tmp_name)
        try:
            font.save(str(tmp_path))
        except Exception:
            tmp_path.unlink(missing_ok=True)
            raise
    finally:
        font.close()
    tmp_path.replace(cached)
    return _verify_synth_ligatures(
        cached, names, intervals, family_name, style_name)


def apply_metrics_override(source_path: Path, metrics: dict, family_name: str, style_name: str) -> Path:
    """Rewrite a font's vertical metrics before conversion.

    `metrics` comes from the family's YAML block: {ascent, descent, linegap}
    in font units **per 1000 upem** (scaled for 2048/4096-upem fonts). All
    three metric homes are set consistently — hhea (what FreeType's
    face.size.height, i.e. the .cpfont advanceY, is derived from), OS/2 typo,
    and OS/2 win — the same way the hand-patched S-tier sources were built.

    Exists for faces whose stock metrics are sized for scripts the built
    charset never includes (Inknut Antiqua: hhea 1703/-876 for Devanagari
    stacks = 2.58 em line height on Latin-only text). Cached in
    PATCHED_DIR/<family>/, keyed on the values + source mtime.
    """
    from fontTools.ttLib import TTFont

    ascent = int(metrics["ascent"])
    descent = int(metrics["descent"])  # negative, hhea convention
    linegap = int(metrics.get("linegap", 0))
    if descent > 0:
        raise ValueError(
            f"{family_name}: metrics.descent must be negative (hhea convention), got {descent}")

    mtime = int(source_path.stat().st_mtime)
    cache_name = f"{style_name}_a{ascent}_d{descent}_g{linegap}_{mtime}{source_path.suffix}"
    cached = PATCHED_DIR / family_name / cache_name
    if cached.exists():
        return cached

    cached.parent.mkdir(parents=True, exist_ok=True)
    for old in cached.parent.glob(f"{style_name}_*{source_path.suffix}"):
        old.unlink()

    print(f"  Patching metrics: {family_name}/{style_name} -> {ascent}/{descent} gap {linegap}")
    # recalcBBoxes=False: on save, fontTools would otherwise re-walk every
    # charstring to recompute hhea bounds — clobbering nothing here (we set the
    # values explicitly) and crashing outright on CFF fonts that use the
    # deprecated seac-style two-argument endchar (Coelacanth: "not enough
    # values to unpack (expected 4, got 2)" in psCharStrings.op_endchar).
    font = TTFont(str(source_path), recalcBBoxes=False, recalcTimestamp=False)
    try:
        scale = font["head"].unitsPerEm / 1000.0
        asc = round(ascent * scale)
        desc = round(descent * scale)
        gap = round(linegap * scale)
        hhea = font["hhea"]
        hhea.ascent, hhea.descent, hhea.lineGap = asc, desc, gap
        os2 = font["OS/2"]
        os2.sTypoAscender, os2.sTypoDescender, os2.sTypoLineGap = asc, desc, gap
        os2.usWinAscent, os2.usWinDescent = asc, -desc
        # Atomic write, mirroring extract_static_instance: never leave a
        # truncated file where the cached.exists() check would reuse it.
        tmp_fd, tmp_name = tempfile.mkstemp(suffix=source_path.suffix, dir=cached.parent)
        os.close(tmp_fd)
        tmp_path = Path(tmp_name)
        try:
            font.save(str(tmp_path))
        except Exception:
            tmp_path.unlink(missing_ok=True)
            raise
    finally:
        font.close()
    tmp_path.replace(cached)
    return cached


def apply_upem_scale(source_path: Path, scale: float, family_name: str, style_name: str) -> Path:
    """Render a face larger or smaller relative to the em, without touching outlines.

    `scale` is a plain multiplier on rendered glyph size: 1.27 makes every
    glyph 27% bigger at a given point size. Implemented by shrinking
    `head.unitsPerEm` (new = old / scale) and changing NOTHING else -- outline
    coordinates, advance widths and GPOS kern values are all in font units, so
    they keep their proportions to each other and all grow together relative to
    the em. That is why this is a one-field edit rather than a transform:
    scaling the outlines instead would round every coordinate and every kern
    value, and would need hmtx and GPOS rewritten to match.

    Exists for MIXED-SOURCE families -- one where the roman and the italic come
    from different typefaces, so their x-heights were never drawn to agree.
    A metrics override cannot fix that: it rewrites hhea/OS2 line metrics only,
    which sets line spacing, not glyph size. Junicode's italic measures 0.416 em
    x-height against Inknut's 0.530, so an unscaled pairing renders the italic
    visibly smaller than the roman it sits beside.

    Caveat worth knowing: TrueType hinting instructions are compiled against the
    original upem, so they fire at a different ppem after this. Check the
    rendered x-height ramp for skipped pixel sizes rather than assuming, and
    reach for family-level `force_autohint` if the native hints misbehave.

    Cached in SCALED_DIR/<family>/, keyed on the scale + source mtime.
    """
    from fontTools.ttLib import TTFont

    if scale <= 0:
        raise ValueError(f"{family_name}/{style_name}: scale must be positive, got {scale}")

    mtime = int(source_path.stat().st_mtime)
    cache_name = f"{style_name}_s{scale:g}_{mtime}{source_path.suffix}"
    cached = SCALED_DIR / family_name / cache_name
    if cached.exists():
        return cached

    cached.parent.mkdir(parents=True, exist_ok=True)
    for old in cached.parent.glob(f"{style_name}_*{source_path.suffix}"):
        old.unlink()

    # recalcBBoxes=False for the same reason apply_metrics_override needs it:
    # re-walking charstrings crashes on CFF fonts using the deprecated
    # two-argument endchar, and nothing here invalidates the stored bounds
    # (they are in font units, which do not change).
    font = TTFont(str(source_path), recalcBBoxes=False, recalcTimestamp=False)
    try:
        old_upem = font["head"].unitsPerEm
        new_upem = round(old_upem / scale)
        if new_upem < 16:
            raise ValueError(
                f"{family_name}/{style_name}: scale {scale} would drop unitsPerEm to "
                f"{new_upem}, below any sane floor")
        print(f"  Scaling {family_name}/{style_name} x{scale:g}: upem {old_upem} -> {new_upem}")
        font["head"].unitsPerEm = new_upem
        tmp_fd, tmp_name = tempfile.mkstemp(suffix=source_path.suffix, dir=cached.parent)
        os.close(tmp_fd)
        tmp_path = Path(tmp_name)
        try:
            font.save(str(tmp_path))
        except Exception:
            tmp_path.unlink(missing_ok=True)
            raise
    finally:
        font.close()
    tmp_path.replace(cached)
    return cached


def extract_zip_member(url: str, member: str, family_name: str) -> Path:
    """Fetch a release archive and pull one font file out of it.

    Some foundries (e.g. Junicode) publish only a zip of the whole family, with
    no per-file raw URLs. The archive is cached in DOWNLOAD_DIR/_archives/ and
    shared across styles/families; the extracted member is cached next to the
    plain-url downloads so the rest of the pipeline sees an ordinary file.
    """
    zip_path = DOWNLOAD_DIR / "_archives" / url.rsplit("/", 1)[-1]
    dest = DOWNLOAD_DIR / family_name / Path(member).name
    if dest.exists():
        return dest
    download_font(url, zip_path)
    dest.parent.mkdir(parents=True, exist_ok=True)
    with zipfile.ZipFile(zip_path) as zf:
        try:
            with zf.open(member) as src, open(dest, "wb") as out:
                shutil.copyfileobj(src, out)
        except KeyError:
            raise FileNotFoundError(
                f"{family_name}: '{member}' not found in {zip_path.name}"
            ) from None
    return dest


def resolve_font_path(style_spec: dict, family_name: str, style_name: str) -> Path:
    """Resolve a style spec (path, url, or zip+member) to a local font file path.

    If 'variable' key is present, extracts a static instance via fonttools
    instancer after resolving the source file.
    """
    if "path" in style_spec:
        resolved = EPDFONTS_DIR / style_spec["path"]
        if not resolved.exists():
            raise FileNotFoundError(f"{family_name}/{style_name}: {resolved} not found")
    elif "zip" in style_spec:
        if "member" not in style_spec:
            raise ValueError(f"{family_name}/{style_name}: 'zip' requires 'member'")
        resolved = extract_zip_member(style_spec["zip"], style_spec["member"], family_name)
    elif "url" in style_spec:
        url = style_spec["url"]
        # Derive a stable filename from the URL
        filename = url.rsplit("/", 1)[-1]
        dest = DOWNLOAD_DIR / family_name / filename
        resolved = download_font(url, dest)
    else:
        raise ValueError(f"{family_name}/{style_name}: must have 'path', 'url', or 'zip'")

    # If variable font axes are specified, extract a static instance
    if "variable" in style_spec:
        resolved = extract_static_instance(
            resolved, style_spec["variable"], family_name, style_name
        )

    return resolved


def _stream_pipe(pipe, prefix: str, dest: list[str]):
    """Read lines from a pipe, print with prefix, and accumulate into dest."""
    for line in pipe:
        dest.append(line)
        print(f"  [{prefix}] {line}", end="", flush=True)


def build_family(
    family: dict, output_base: Path, verbose: bool = False, timeout: int = 600, scale: int = 1,
    extra_drops: list | None = None
) -> tuple[str, bool, str]:
    """Build a single font family. Returns (name, success, message)."""
    name = family["name"]
    # A hi-res tier lands in <Family>/<scale>x/ with the SAME filenames as the
    # 1x set -- SdCardFontManager::hiResCompanionPath() takes the 1x path and
    # splices "<scale>x/" in front of the basename, so a 3x file must keep the
    # 1x name (Coelacanth_13.cpfont, rasterised at 39 pt) rather than being
    # renamed for its own point size.
    output_dir = output_base / name if scale == 1 else output_base / name / f"{scale}x"
    output_dir.mkdir(parents=True, exist_ok=True)

    # Every .cpfont already here before this run. A hi-res build that FAILS
    # leaves fontconvert's partial output behind under rasterisation-ppem names,
    # and one of those names can collide with a real slot -- 2 x 7 pt is
    # "<Family>_14.cpfont", which is also the 14 pt slot's filename. That file
    # then loads as the 14 pt companion and draws half-size glyphs on a
    # full-size advance grid. Discarding exactly what this run created is the
    # only precise way to undo it; deleting by name pattern would take out a
    # good file from an earlier build. See docs/inknut-l-slot-2026-08-26.md.
    preexisting = {p.name for p in output_dir.glob("*.cpfont")}

    def discard_partial_output() -> None:
        """Remove the .cpfont files THIS run produced. Called on failure only."""
        for f in output_dir.glob("*.cpfont"):
            if f.name not in preexisting:
                f.unlink()

    def rename_to_slot_names() -> str:
        """Give a hi-res cut the 1x filename it must load under.

        fontconvert names each file for the ppem it rasterised, so a 3x cut of a
        13 pt slot lands as <Family>_39.cpfont. SdCardFontManager builds the
        companion path by splicing "<scale>x/" in front of the 1x BASENAME, so
        the file has to keep the 1x name and simply carry finer pixels. Renaming
        here rather than teaching fontconvert a second naming rule keeps the
        number in a filename meaning one thing everywhere: the size SLOT, not the
        rasterisation.

        Returns "" on success, or the reason the tier is not well-formed.

        TWO-PHASE, because a ramp can map one file's ppem name onto another
        file's slot name: with sizes [7, ..., 14] at scale 2 the 7 pt cut is
        built as _14 and the 14 pt cut's slot name IS _14. Renaming in place
        happened to work only because `sizes:` is ascending; parking every file
        under a temporary name first makes it work whatever the order.
        """
        if scale == 1:
            return ""
        staged = []
        for base in family["sizes"]:
            built = output_dir / f"{name}_{base * scale}.cpfont"
            if built.exists():
                tmp = output_dir / f"{name}_{base}.cpfont.slot"
                built.replace(tmp)
                staged.append((tmp, output_dir / f"{name}_{base}.cpfont"))
        for tmp, final in staged:
            tmp.replace(final)

        # A GATE, not a comment. Every slot must exist under its 1x name and no
        # rasterisation-ppem file may survive: those two conditions are exactly
        # what a half-finished tier violates, and nothing downstream checks --
        # SdCardFontManager finds the companion by exact filename and a wrong
        # one loads as happily as a right one.
        missing = [b for b in family["sizes"]
                   if not (output_dir / f"{name}_{b}.cpfont").is_file()]
        if missing:
            return (f"{scale}x tier is incomplete: no file for slot(s) "
                    f"{', '.join(str(m) for m in missing)}")
        # An orphan THIS RUN made is fatal: it means the rename did not cover
        # what fontconvert wrote, which is the state that shipped a 14 ppem file
        # as the 14 pt slot. A PRE-EXISTING orphan is a stale cut from an older
        # ramp -- dead weight (lookup is by 1x filename, so nothing can reach
        # it) but not this build's doing, and failing on it would reject a
        # perfectly good ramp change and then discard the good output with it.
        # Say so and carry on; install-sim-fonts.py prunes them on the card.
        slot_names = {f"{name}_{b}.cpfont" for b in family["sizes"]}
        here = {f.name for f in output_dir.glob("*.cpfont")}
        made_orphans = sorted(here - slot_names - preexisting)
        if made_orphans:
            return (f"{scale}x tier carries file(s) this build made that are not "
                    f"slot names and will never load: {', '.join(made_orphans)}")
        stale = sorted((here - slot_names) & preexisting)
        if stale:
            print(f"  {name}: WARNING: {scale}x carries {len(stale)} file(s) from an "
                  f"older ramp that nothing can load: {', '.join(stale)}",
                  file=sys.stderr)
        return ""

    styles = family.get("styles", {})
    intervals = family["intervals"]
    # The FILENAME keeps the 1x size; only the rasterised ppem is multiplied.
    sizes = ",".join(str(s * scale) for s in family["sizes"])
    fallback_font = os.pathsep.join(str(p) for p in fallback_chain_for(intervals))

    # Resolve all font file paths (downloads as needed).
    # Two passes: styles with real sources first, then `from:` styles, which
    # reuse another style's resolved file (optionally with a `synthetic:`
    # embolden/shear spec applied at conversion time — see
    # docs/synthetic-font-styles.md).
    try:
        resolved_styles = {}
        synth_flags = {}
        space_flags = {}
        fallback_heads = {}
        # Advance-only spacing, collected over EVERY style. Flat keys rather
        # than a nested map, and deliberately NOT folded into the `from:` pass
        # below the way `synthetic:` is: a synthetic style borrows another
        # style's file, whereas tracking applies to a style that has its own.
        # Reading it in that pass silently skips every real-source style, which
        # is every style that normally wants it.
        for style_name, style_spec in styles.items():
            space = {k: style_spec[k] for k in ("tracking_em", "word_space_em")
                     if k in style_spec}
            if space:
                space_flags[style_name] = ",".join(f"{k}={v}" for k, v in sorted(space.items()))
            # `synthetic:` on a style that has its OWN source, rather than only
            # on a `from:` alias. A synthetic style borrows another style's file
            # because the family ships no such cut; a real cut can still want an
            # embolden on top of it, when the axis it rides runs out before the
            # target does. Collected here so both cases work; the `from:` pass
            # below still handles aliases and would otherwise be the only path.
            if "from" not in style_spec and "synthetic" in style_spec:
                synth_flags[style_name] = ",".join(
                    f"{k}={v}" for k, v in sorted(style_spec["synthetic"].items()))
        for style_name, style_spec in styles.items():
            if "from" in style_spec:
                continue
            resolved_styles[style_name] = resolve_font_path(style_spec, name, style_name)
        # Per-style glyph scale, FIRST in the chain. Before the metrics
        # override because that one computes its font-unit values as
        # `ascent * upem/1000` -- running it second keeps the line metrics
        # em-relative and so identical across scaled and unscaled styles,
        # which is the whole point (one advanceY for the whole family).
        # Before `from:` aliasing too, so a synthetic inherits the scale.
        for style_name, style_spec in styles.items():
            if "from" in style_spec or "scale" not in style_spec:
                continue
            resolved_styles[style_name] = apply_upem_scale(
                resolved_styles[style_name], float(style_spec["scale"]), name, style_name)
        # Family-level cmap drops, before the metrics patch so the two chain
        # (drops -> metrics -> conversion) and before `from:` aliasing so
        # synthetics inherit both.
        # YAML drops are permanent facts about a family (Freight Sans' broken
        # fraction glyphs). extra_drops come from --drop-codepoints and belong to
        # THIS build only, which is what makes them usable for a hi-res tier: a
        # glyph over 255 px cannot be expressed in EpdGlyph's uint8 width/height,
        # but that is a property of the SIZE, not of the family, so dropping it
        # from the 1x cut as well would be wrong. A codepoint missing from the
        # hi-res tier degrades exactly one character -- hiRes->getGlyph() returns
        # null and that glyph alone renders 1x-replicated.
        drops = family.get("drop_codepoints")
        if drops:
            for style_name in list(resolved_styles):
                resolved_styles[style_name] = apply_cmap_drops(
                    resolved_styles[style_name], drops, name, style_name)
        # Family-level synthetic `liga`, after the cmap drops (so a dropped
        # codepoint cannot be a ligature component) and before the metrics
        # patch and `from:` aliasing (so both chain and synthetics inherit it).
        synth_ligs = family.get("synth_ligatures")
        if synth_ligs:
            for style_name in list(resolved_styles):
                resolved_styles[style_name] = apply_synth_ligatures(
                    resolved_styles[style_name], synth_ligs, family["intervals"],
                    name, style_name)
        # Family-level metrics override, applied to the real sources before
        # `from:` styles alias them, so synthetics inherit the patched file.
        metrics = family.get("metrics")
        if metrics:
            for style_name in list(resolved_styles):
                resolved_styles[style_name] = apply_metrics_override(
                    resolved_styles[style_name], metrics, name, style_name)
        for style_name, style_spec in styles.items():
            if "from" not in style_spec:
                continue
            base = style_spec["from"]
            if base not in resolved_styles:
                return name, False, (
                    f"{name}/{style_name}: 'from: {base}' must name another "
                    f"style in this family with a real source (path/url/zip)")
            resolved_styles[style_name] = resolved_styles[base]
            synth = style_spec.get("synthetic")
            if synth:
                synth_flags[style_name] = ",".join(
                    f"{k}={v}" for k, v in sorted(synth.items()))

        # `synthetic:` ON A STYLE THAT HAS ITS OWN SOURCE, not derived from
        # another. Added 2026-09-07 for the case the schema had no way to say:
        # a family whose italic is BORROWED from another typeface and needs its
        # ink matched to the roman it sits beside. Doves Type borrows
        # Coelacanth's italic, whose stroke is 79% of Doves' at matched
        # x-height -- emboldening it is the only lever that closes that gap,
        # since `scale:` moves size and weight together and cannot change their
        # ratio.
        #
        # Emboldening a REAL style was always supported; it just had to be
        # spelled `from:`, which creates a NEW style rather than modifying an
        # existing one (Caledonia CC's bolditalic emboldens its real italic
        # exactly this way). This is the same machinery reached without the
        # detour. Nothing changes for a style that does not ask for it.
        for style_name, style_spec in styles.items():
            if "from" in style_spec or "synthetic" not in style_spec:
                continue
            synth_flags[style_name] = ",".join(
                f"{k}={v}" for k, v in sorted(style_spec["synthetic"].items()))

        # `fallback_head:` -- faces spliced in FRONT of the chain, per style.
        #
        # For a family DERIVED from another typeface. Heros Text Cut is cut
        # from TeX Gyre Heros and carries 395 of the 647 codepoints Heros has
        # inside `reading`; the other 252 -- its Greek, its arrows, its math
        # operators, its f-ligatures, its Vietnamese -- were filled from the
        # ordinary chain, which begins with TeX Gyre Schola, a SERIF. A
        # neo-grotesque page was setting `alpha beta Delta pi` in Century
        # Schoolbook. Owner ruling 2026-09-16: "if heros has symbols, text cut
        # should use those before using Schola."
        #
        # PER STYLE, because the ordinary chain is not: every style of every
        # family gets Schola REGULAR, so a bold page's fallback glyphs have
        # always come back at regular weight. A head named per style fixes that
        # for the family that uses it, and each entry takes the same keys as a
        # style source (`path`/`url`/`zip`, `variable:`, `scale:`) -- `scale:`
        # matters, because the family's own styles may carry one and a head at
        # a different em renders its glyphs at a different size from the text
        # around them.
        #
        # It only ever ADDS a face at the front: everything the head lacks
        # still falls through to Schola, Noto Sans, Noto Sans Math and Noto
        # Sans Symbols 2 exactly as before, so a family without this key builds
        # byte-for-byte as it did.
        head_specs = family.get("fallback_head") or {}
        for style_name, head_spec in head_specs.items():
            if style_name not in resolved_styles:
                return name, False, (
                    f"{name}: fallback_head names style '{style_name}', which "
                    f"this family does not have")
            head = resolve_font_path(head_spec, name, f"fbhead-{style_name}")
            if "scale" in head_spec:
                head = apply_upem_scale(head, float(head_spec["scale"]),
                                        name, f"fbhead-{style_name}")
            fallback_heads[style_name] = head

    except (FileNotFoundError, RuntimeError) as e:
        return name, False, str(e)

    # Build the fontconvert_sdcard.py command
    cmd = [sys.executable, str(FONTCONVERT)]

    def chain_for_style(style_name: str) -> str:
        """The fallback chain one style is built against.

        `fallback_font` is the family-wide chain; a `fallback_head:` entry for
        this style goes in front of it. Joined with os.pathsep, which is what
        fontconvert_sdcard.py splits on.
        """
        head = fallback_heads.get(style_name)
        return os.pathsep.join([str(head), fallback_font]) if head else str(fallback_font)

    multi_style = len(resolved_styles) > 1 or "regular" not in resolved_styles
    has_any_multi = any(k in resolved_styles for k in ("regular", "bold", "italic", "bolditalic"))

    if has_any_multi and len(resolved_styles) > 1:
        # Multi-style mode
        for style_name, font_path in resolved_styles.items():
            cmd.extend([f"--{style_name}", str(font_path)])
            cmd.extend([f"--fallback-{style_name}", chain_for_style(style_name)])
    else:
        # Single-style mode
        style_name = next(iter(resolved_styles))
        font_path = resolved_styles[style_name]
        cmd.append(str(font_path))
        cmd.extend(["--style", style_name])
        cmd.extend([f"--fallback-{style_name}", chain_for_style(style_name)])

    for style_name, spec in synth_flags.items():
        cmd.extend([f"--synth-{style_name}", spec])
    for style_name, spec in space_flags.items():
        cmd.extend([f"--space-{style_name}", spec])

    # Family-level leading override. Not per-style: a family whose styles
    # disagreed on line advance would fuse or gap depending on which style a
    # line happened to start with, and getLineHeight() reads REGULAR anyway.
    if family.get("line_height"):
        cmd.extend(["--line-height", str(int(family["line_height"]))])
    if family.get("line_height_scale"):
        cmd.extend(["--line-height-scale", str(float(family["line_height_scale"]))])

    cmd.extend(["--intervals", intervals])
    cmd.extend(["--sizes", sizes])
    # Build-level drops go to the CONVERTER, not through apply_cmap_drops: a
    # cmap drop only hides the glyph from the primary face, and the fallback
    # then supplies it. See the note in fontconvert_sdcard's interval validator.
    if extra_drops:
        cmd.extend(["--drop-codepoints", ",".join(hex(c) for c in extra_drops)])
    cmd.extend(["--name", name])
    cmd.extend(["--output-dir", str(output_dir) + "/"])

    if family.get("force_autohint", False):
        cmd.append("--force-autohint")
    # `hinting: none` -- no grid fitting for this family's own faces (fallbacks
    # keep theirs). The only value: anything else is a typo that would
    # otherwise build silently with the default hinter.
    hinting = family.get("hinting")
    if hinting is not None:
        if hinting != "none":
            raise ValueError(f"{name}: hinting: {hinting!r} -- the only accepted value is 'none'")
        if family.get("force_autohint", False):
            raise ValueError(f"{name}: hinting: none and force_autohint are mutually exclusive")
        cmd.append("--no-hinting")

    # Run fontconvert_sdcard.py
    start = time.monotonic()
    try:
        if verbose:
            proc = subprocess.Popen(
                cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True
            )
            stdout_lines: list[str] = []
            stderr_lines: list[str] = []
            t_out = threading.Thread(
                target=_stream_pipe, args=(proc.stdout, name, stdout_lines)
            )
            t_err = threading.Thread(
                target=_stream_pipe, args=(proc.stderr, f"{name}/err", stderr_lines)
            )
            t_out.start()
            t_err.start()
            try:
                proc.wait(timeout=timeout)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()
                elapsed = time.monotonic() - start
                return name, False, f"Timed out after {elapsed:.0f}s"
            finally:
                t_out.join()
                t_err.join()

            if proc.returncode != 0:
                err = "".join(stderr_lines).strip()
                discard_partial_output()
                return name, False, err or f"Exit code {proc.returncode}"
            problem = rename_to_slot_names()
            if problem:
                discard_partial_output()
                return name, False, problem
            return name, True, ""
        else:
            result = subprocess.run(
                cmd, capture_output=True, text=True, timeout=timeout,
            )
            if result.returncode != 0:
                discard_partial_output()
                return name, False, result.stderr.strip() or f"Exit code {result.returncode}"
            # The pruning audit (fontconvert_sdcard.py "PRUNED ...") arrives on
            # the child's stderr, which this non-verbose path captures and, on
            # success, used to DISCARD -- so the audit printed into a void and
            # U+2717 vanished from a build without a line of output. Success is
            # exactly when those lines matter: on failure the whole stderr is
            # surfaced anyway.
            for line in result.stderr.splitlines():
                if "PRUNED" in line:
                    print(f"  {name}: {line.strip()}", file=sys.stderr)
            problem = rename_to_slot_names()
            if problem:
                discard_partial_output()
                return name, False, problem
            return name, True, ""
    except subprocess.TimeoutExpired as e:
        elapsed = time.monotonic() - start
        tail = ""
        captured = getattr(e, "stderr", None) or getattr(e, "stdout", None)
        if captured:
            lines = captured.strip().splitlines()
            tail = "\n    Last output:\n" + "\n".join(f"    | {l}" for l in lines[-20:])
        discard_partial_output()
        return name, False, f"Timed out after {elapsed:.0f}s{tail}"
    except Exception as e:
        discard_partial_output()
        return name, False, str(e)


def main():
    parser = argparse.ArgumentParser(description="Build SD card fonts from YAML config")
    parser.add_argument(
        "--config", default=str(DEFAULT_CONFIG), help="Path to font families YAML config"
    )
    parser.add_argument(
        "--output-dir", default=str(DEFAULT_OUTPUT), help="Output directory for .cpfont files"
    )
    parser.add_argument("--only", help="Comma-separated family names to build (default: all)")
    parser.add_argument(
        "--drop-codepoints", default="",
        help="Comma-separated codepoints (0x2E3B or 11835) to omit from THIS "
             "build only, on top of the family's own drop_codepoints. Needed "
             "for hi-res tiers: a glyph wider or taller than 255 px cannot be "
             "expressed by EpdGlyph's uint8 fields, and the offender is "
             "size-dependent rather than a property of the family."
    )
    parser.add_argument(
        "--scale", type=int, default=1,
        help="Hi-res tier to build: multiplies every size and writes into "
             "<output>/<Family>/<scale>x/ (default 1, the base tier). The "
             "device reads 1x; host builds read the tier matching "
             "CROSSPOINT_RENDER_SCALE, and SdCardFontManager derives that "
             "directory name from the scale itself."
    )
    parser.add_argument(
        "--jobs", "-j", type=int, default=None,
        help="Max parallel jobs (default: number of families)"
    )
    parser.add_argument("--clean", action="store_true", help="Clean output directory before building")
    parser.add_argument(
        "--verbose", "-v", action="store_true",
        help="Stream child process output in real time (useful for debugging timeouts)"
    )
    parser.add_argument(
        "--timeout", type=int, default=600,
        help="Per-family timeout in seconds (default: 600)"
    )
    args = parser.parse_args()

    # Load config
    config_path = Path(args.config)
    if not config_path.exists():
        print(f"ERROR: Config not found: {config_path}", file=sys.stderr)
        sys.exit(1)

    with open(config_path) as f:
        config = yaml.safe_load(f)

    extra_drops = [int(c, 0) for c in args.drop_codepoints.split(",") if c.strip()]

    def _codepoints(values) -> list[int]:
        """Accept 0x2E3B (PyYAML resolves it to an int) and "0x2E3B" alike."""
        return [v if isinstance(v, int) else int(str(v), 0) for v in (values or ())]

    # Tier drops come from the RECIPE, so every caller gets them -- the direct
    # `--only X --scale 2` invocation that fills build/seedfonts as much as
    # install-sim-fonts.py's orchestrated run. They used to live only in the
    # latter, and the tree the iOS bundle is built from was the one that paid:
    # docs/inknut-l-slot-2026-08-26.md.
    tier_drops = {int(k): _codepoints(v)
                  for k, v in (config.get("tier_drops") or {}).items()}
    global_tier_drops = tier_drops.get(args.scale, [])

    families = config.get("families", [])
    if not families:
        print("ERROR: No families defined in config", file=sys.stderr)
        sys.exit(1)

    # Filter if --only specified
    if args.only:
        only_names = set(args.only.split(","))
        families = [f for f in families if f["name"] in only_names]
        missing = only_names - {f["name"] for f in families}
        if missing:
            print(f"WARNING: families not found in config: {', '.join(missing)}", file=sys.stderr)
        if not families:
            print("ERROR: no matching families after --only filter", file=sys.stderr)
            sys.exit(1)

    output_base = Path(args.output_dir)

    if args.clean and output_base.exists():
        print(f"Cleaning {output_base}...")
        shutil.rmtree(output_base)

    output_base.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(EPDFONTS_DIR.parent.parent / "licenses/fonts.txt", output_base / "LICENSE")

    # Resolve the fallback faces this run needs, before the parallel build
    # phase: workers would otherwise race on the same download cache path. Fail
    # loudly rather than build without one — a missing fallback costs hundreds
    # of glyphs per style and raises no other error anywhere.
    chosen_fallbacks: dict[Path, list[str]] = {}
    for f in families:
        for fb in fallback_chain_for(f["intervals"]):
            chosen_fallbacks.setdefault(fb, []).append(f["name"])
    needed_fallbacks = set(chosen_fallbacks)
    for path, names in chosen_fallbacks.items():
        print(f"Fallback glyphs from {path.name}: {', '.join(sorted(names))}")
    # `fallback_head:` faces are NOT in chosen_fallbacks -- that dict exists to
    # decide which shared faces this run must download, and a head is resolved
    # per family inside the worker. Print it anyway: the list above is what
    # anyone diagnosing a wrong fallback glyph reads, and a head missing from
    # it reads as "the head is not in play".
    for f in families:
        head = f.get("fallback_head") or {}
        if head:
            print(f"Fallback glyphs FIRST from the {f['name']} head: "
                  f"{', '.join(sorted(head))}")
    if LATIN_FALLBACK_FONT in needed_fallbacks and not LATIN_FALLBACK_FONT.is_file():
        print(
            f"ERROR: Missing Latin fallback font: {LATIN_FALLBACK_FONT}\n"
            "It is committed to this repo; a checkout is incomplete.",
            file=sys.stderr,
        )
        sys.exit(1)
    if MATH_FALLBACK_FONT in needed_fallbacks:
        try:
            download_font(MATH_FALLBACK_URL, MATH_FALLBACK_FONT)
        except Exception as exc:
            print(f"ERROR: could not fetch the math fallback: {exc}", file=sys.stderr)
            sys.exit(1)
    if DINGBAT_FALLBACK_FONT in needed_fallbacks:
        try:
            download_font(DINGBAT_FALLBACK_URL, DINGBAT_FALLBACK_FONT)
        except Exception as exc:
            print(f"ERROR: could not fetch the dingbat fallback: {exc}", file=sys.stderr)
            sys.exit(1)
    if SYMBOL_FALLBACK_FONT in needed_fallbacks:
        try:
            download_font(SYMBOL_FALLBACK_URL, SYMBOL_FALLBACK_FONT)
        except Exception as exc:
            print(
                f"ERROR: could not fetch the symbol fallback: {exc}\n"
                f"Expected at {SYMBOL_FALLBACK_FONT}, from {SYMBOL_FALLBACK_URL}.\n"
                "Without it every non-Latin family ships without arrows.",
                file=sys.stderr,
            )
            sys.exit(1)
    if BROAD_FALLBACK_FONT in needed_fallbacks:
        try:
            download_font(BROAD_FALLBACK_URL, BROAD_FALLBACK_FONT)
        except Exception as e:  # noqa: BLE001 - reported and fatal
            print(
                f"ERROR: could not obtain the broad-coverage fallback font: {e}\n"
                f"Expected at {BROAD_FALLBACK_FONT}, from {BROAD_FALLBACK_URL}.\n"
                "Families asking for Greek, Cyrillic, math or symbols fill those "
                "from it; building without it silently ships reduced coverage.",
                file=sys.stderr,
            )
            sys.exit(1)

    # Download phase (sequential — avoids hammering servers)
    print(f"\n=== Resolving {len(families)} font families ===\n")
    for family in families:
        for style_name, style_spec in family.get("styles", {}).items():
            if "url" in style_spec or "zip" in style_spec:
                try:
                    resolve_font_path(style_spec, family["name"], style_name)
                except Exception as e:
                    print(f"ERROR: {e}", file=sys.stderr)
                    sys.exit(1)

    # Build phase (parallel)
    max_workers = args.jobs or len(families)
    verbose = args.verbose
    timeout = args.timeout
    print(f"\n=== Building {len(families)} families ({max_workers} parallel jobs, timeout {timeout}s) ===\n")

    failed = []
    with ProcessPoolExecutor(max_workers=max_workers) as executor:
        futures = {
            executor.submit(build_family, family, output_base, verbose, timeout, args.scale,
                            sorted(set(extra_drops) | set(global_tier_drops) | set(
                                _codepoints((family.get("hires_drops") or {}).get(args.scale)))
                            )): family["name"]
            for family in families
        }
        for future in as_completed(futures):
            name, success, message = future.result()
            if success:
                # Count output files
                family_dir = output_base / name
                count = len(list(family_dir.glob("*.cpfont")))
                size = sum(f.stat().st_size for f in family_dir.glob("*.cpfont"))
                print(f"  OK: {name} ({count} files, {size / 1024 / 1024:.1f} MB)")
            else:
                print(f"  FAILED: {name}: {message}", file=sys.stderr)
                failed.append(name)

    # Summary
    print("\n=== Summary ===\n")
    total_files = len(list(output_base.rglob("*.cpfont")))
    total_size = sum(f.stat().st_size for f in output_base.rglob("*.cpfont"))
    print(f"Total: {total_files} .cpfont files ({total_size / 1024 / 1024:.1f} MB)")

    if failed:
        print(f"\nFailed families: {', '.join(failed)}", file=sys.stderr)

    if failed:
        sys.exit(1)


if __name__ == "__main__":
    main()
