#!/usr/bin/env python3
"""Generate .cpfont binary files for SD card font loading.

Font licenses and copyright notices are in licenses/fonts.txt.

Outputs binary .cpfont files containing glyph metadata and uncompressed
2-bit bitmaps, matching the EpdFontData/EpdGlyph/EpdUnicodeInterval struct
layout on the ESP32-C3 (little-endian, RISC-V).

Usage:
    # Single file with specific presets
    python fontconvert_sdcard.py \\
      --intervals latin-ext,greek,cyrillic \\
      --size 14 --style regular \\
      NotoSans-Regular.ttf \\
      -o NotoSansExt_14.cpfont

    # All 4 sizes at once
    python fontconvert_sdcard.py \\
      --intervals cjk \\
      --sizes 12,14,16,18 --style regular \\
      NotoSansCJKsc-Regular.otf \\
      --output-dir NotoSansCJK/

"""

from __future__ import annotations

import ctypes
import struct
import zlib
import sys
import os
import re
import math
import argparse
from collections import namedtuple

from cpfont_version import CPFONT_VERSION

# --- Unicode interval presets ---

INTERVAL_PRESETS = {
    "ascii":       [(0x0020, 0x007E)],
    "latin1":      [(0x0080, 0x00FF)],
    "latin-ext":   [(0x0020, 0x007E), (0x0080, 0x00FF), (0x0100, 0x024F),
                    (0x02B0, 0x02FF), (0x0300, 0x036F), (0x1E00, 0x1EFF), (0x2000, 0x206F),
                    (0x20A0, 0x20CF), (0x2100, 0x214F), (0x2212, 0x2212),
                    (0xFB00, 0xFB06)],
    "greek":       [(0x0370, 0x03FF), (0x1F00, 0x1FFF)],
    "cyrillic":    [(0x0400, 0x04FF), (0x0500, 0x052F)],
    "hebrew":      [(0x0590, 0x05FF), (0xFB1D, 0xFB4F)],
    "arabic":      [(0x0600, 0x06FF), (0x0750, 0x077F), (0x08A0, 0x08FF),
                    (0xFB50, 0xFDF9), (0xFE70, 0xFEFF)],
    "georgian":    [(0x10A0, 0x10FF), (0x2D00, 0x2D2F)],
    "armenian":    [(0x0530, 0x058F)],
    "ethiopic":    [(0x1200, 0x137F), (0x1380, 0x139F), (0x2D80, 0x2DDF)],
    "vietnamese":  [(0x01A0, 0x01B0), (0x1EA0, 0x1EF9)],
    "ipa-chars":   [(0x0250, 0x02AF), (0x02B0, 0x02FF)],
    "punctuation": [(0x2000, 0x206F)],
    "cjk":         [(0x3000, 0x303F), (0x3040, 0x309F), (0x30A0, 0x30FF),
                    (0x4E00, 0x9FFF), (0xF900, 0xFAFF), (0xFF00, 0xFFEF),
                    (0x3190, 0x319F),    # Kanbun reading marks: ㆑ ㆒
                    (0x31F0, 0x31FF),    # Small katakana for Ainu: ㇰ ㇱ
                    (0x3300, 0x33FF),    # CJK Compatibility: ㍉ ㎡
                    (0xFE45, 0xFE46),    # Sesame emphasis dots: ﹅ ﹆
                    (0x20B9F, 0x20B9F)], # 𠮟, the one jōyō kanji outside the main block
    "hangul":      [(0xAC00, 0xD7AF), (0x1100, 0x11FF), (0x3130, 0x318F)],
    "cherokee":    [(0x13A0, 0x13FF), (0xAB70, 0xABBF)],
    "tifinagh":    [(0x2D30, 0x2D7F)],
    # Symbol blocks commonly seen in scifi/popsci/literary fiction.

    "symbols":     [(0x2070, 0x209F), (0x20A0, 0x20CF),
                    (0x2100, 0x214F),    # Letterlike Symbols: ℃ №
                    (0x2150, 0x218F),
                    (0x2460, 0x24FF),    # Enclosed Alphanumerics: ① ⓪ Ⓐ ⑴
                    (0x2190, 0x21FF), (0x2200, 0x22FF), (0x2500, 0x257F),
                    (0x25A0, 0x25FF), (0x2600, 0x26FF), (0x2700, 0x27BF)],
    # Composite preset for English-language literary fiction including scifi/popsci.
    # Greek for physics terms, math operators, geometric shapes, uncommon
    # dialogue punctuation, CJK quote marks, miscellaneous symbols (♪♫♬), dingbats.
    "reading":     [(0x0020, 0x024F), (0x02B0, 0x02FF), (0x0300, 0x036F), (0x0370, 0x03FF),
                    (0x0400, 0x04FF), (0x1E00, 0x1EFF), (0x2000, 0x206F),
                    (0x2070, 0x209F), (0x20A0, 0x20CF), (0x2150, 0x218F),
                    (0x2190, 0x21FF), (0x2200, 0x22FF), (0x2500, 0x257F),
                    (0x25A0, 0x25FF), (0x2600, 0x26FF), (0x2700, 0x27BF),
                    (0x2900, 0x29FF), (0x2E00, 0x2E7F), (0x3000, 0x303F),
                    (0xFB00, 0xFB06)],
    # Matches the built-in font intervals from fontconvert.py exactly
    "builtin":     [(0x0000, 0x007F), (0x0080, 0x00FF), (0x0100, 0x017F),
                    (0x01A0, 0x01A1), (0x01AF, 0x01B0), (0x01C4, 0x021F),
                    (0x0300, 0x036F), (0x0400, 0x04FF),
                    (0x1EA0, 0x1EF9), (0x2000, 0x206F), (0x20A0, 0x20CF),
                    (0x2070, 0x209F), (0x2190, 0x21FF), (0x2200, 0x22FF),
                    (0xFB00, 0xFB06)],
}

# Regex for parsing unnamed hex range intervals: (0xSTART-0xEND)
_HEX_RANGE_PATTERN = re.compile(r'^\(0x([0-9a-fA-F]+)-0x([0-9a-fA-F]+)\)$')

def parse_hex_range(s: str) -> tuple[int, int] | None:
    match = _HEX_RANGE_PATTERN.fullmatch(s)
    if not match:
        return None

    start_hex, end_hex = match.groups()
    start, end = int(start_hex, 16), int(end_hex, 16)

    # Validating Unicode range bounds.
    if start > end or end > 0x10FFFF:
        return None
    return start, end


def resolve_intervals(preset_str):
    """Resolve comma-separated preset names into a merged, sorted, deduplicated interval list."""
    all_intervals = []
    for name in preset_str.split(","):
        name = name.strip().lower()
        unnamed_interval = parse_hex_range(name)
        if name not in INTERVAL_PRESETS and unnamed_interval is None:
            print(f"Error: unknown interval preset '{name}'", file=sys.stderr)
            print(f"Available presets: {', '.join(sorted(INTERVAL_PRESETS.keys()))}", file=sys.stderr)
            print("You can also specify unnamed hex ranges like (0x2100-0x214F)", file=sys.stderr)
            sys.exit(1)

        if unnamed_interval is not None:
            all_intervals.append(unnamed_interval)
        else:
            all_intervals.extend(INTERVAL_PRESETS[name])

    # Always add replacement character
    all_intervals.append((0xFFFD, 0xFFFD))

    # Sort and merge overlapping/adjacent intervals
    all_intervals.sort()
    merged = []
    for start, end in all_intervals:
        if merged and start <= merged[-1][1] + 1:
            merged[-1] = (merged[-1][0], max(merged[-1][1], end))
        else:
            merged.append((start, end))
    return merged


GlyphProps = namedtuple("GlyphProps", [
    "width", "height", "advance_x", "left", "top", "data_length", "data_offset", "code_point"
])

# Intermediate data from rasterizing one font style
StyleRasterData = namedtuple("StyleRasterData", [
    "style_id",                # 0=regular, 1=bold, 2=italic, 3=bolditalic
    "intervals",               # validated intervals [(start, end), ...]
    "all_glyphs",              # [(GlyphProps, packed_bytes), ...]
    "total_bitmap_size",       # int
    "advanceY", "ascender", "descender",
    "kern_left_classes", "kern_right_classes", "kern_matrix",
    "kern_left_class_count", "kern_right_class_count",
    "ligature_pairs",
])


def norm_floor(val):
    return int(math.floor(val / (1 << 6)))


def norm_ceil(val):
    return int(math.ceil(val / (1 << 6)))


# Fixed-point (fp4) output conventions (must match EpdFontData.h / fp4 namespace):
#
#   advanceX    12.4 unsigned fixed-point (uint16_t).
#               12 integer bits, 4 fractional bits = 1/16-pixel resolution.
#               Encoded from FreeType's 16.16 linearHoriAdvance.
#
#   kernMatrix  4.4 signed fixed-point (int8_t).
#               4 integer bits, 4 fractional bits = 1/16-pixel resolution.
#               Range: -8.0 to +7.9375 pixels.
#               Encoded from font design-unit kerning values.
#
# Both share 4 fractional bits so the renderer can add them directly into a
# single int32_t accumulator and defer rounding until pixel placement.

def fp4_from_ft16_16(val):
    """Convert FreeType 16.16 fixed-point to 12.4 fixed-point with rounding."""
    return (val + (1 << 11)) >> 12

def fp4_from_design_units(du, scale):
    """Convert a font design-unit value to 4.4 fixed-point, clamped to int8_t.

    Multiplies by scale (ppem / units_per_em) and shifts into 4 fractional
    bits.  The result is rounded to nearest and clamped to [-128, 127].
    """
    raw = round(du * scale * 16)
    return max(-128, min(127, raw))


# Standard Unicode ligature codepoints for known input sequences.
# Used as a fallback when the GSUB substitute glyph has no cmap entry.
STANDARD_LIGATURE_MAP = {
    (0x66, 0x66):       0xFB00,  # ff
    (0x66, 0x69):       0xFB01,  # fi
    (0x66, 0x6C):       0xFB02,  # fl
    (0x66, 0x66, 0x69): 0xFB03,  # ffi
    (0x66, 0x66, 0x6C): 0xFB04,  # ffl
    (0x17F, 0x74):      0xFB05,  # long-s + t
    (0x73, 0x74):       0xFB06,  # st
}


def is_presentation_ligature(lig_cp):
    """True if substituting this output changes only SHAPE, never the text.

    A ligature is a typographic convenience: `fi` -> U+FB01 renders the same
    two letters with their collision resolved, and a reader searching for "fi"
    or copying the word still has "fi". But a font may put rules in the SAME
    `liga` feature whose output is a DISTINCT LETTER — LibrisADF substitutes
    oe -> oe-ligature and ae -> ae-ligature, TeX Gyre Schola and Junicode do
    ij -> ij-ligature. Those are correct in French, Latin and Dutch and wrong
    in English, where they turn "does" into a word spelled with a letter the
    author never wrote, and "Beijing" and "hijack" likewise. Nothing in this
    pipeline knows the language of the book, so the safe default is shape-only.

    Two ranges qualify:

      U+FB00-FB06   the Alphabetic Presentation Forms this project targets:
                    ff fi fl ffi ffl long-s+t st. Unicode itself classes these
                    as compatibility forms of their components.
      U+E000-F8FF   the Private Use Area. A foundry that draws ligatures beyond
                    the standard six has nowhere else to encode them — Edgar
                    ships NINE this way (fb fh fj fk gy ffb ffh ffj ffk at
                    U+E000-E008). They are presentation forms in every sense
                    that matters here; only their encoding is private. A rule
                    that allowed FB00-FB06 alone would silently delete all nine
                    while claiming to remove only letter substitutions.

    Deliberately NOT a per-family opt-out list: a new family would inherit the
    bug by default and the fault only shows up in prose nobody proofs.
    """
    return 0xFB00 <= lig_cp <= 0xFB06 or 0xE000 <= lig_cp <= 0xF8FF


def extract_ligature_glyph_indices_fonttools(font_path):
    """Map standard ligature codepoints without a cmap entry to their glyph IDs.

    Most fonts use unencoded glyphs such as ``f_f`` for standard ligatures.
    The reader represents those substitutions with the Unicode compatibility
    codepoints, so rasterize the GSUB target directly instead of falling back
    to another font for a codepoint that the primary cmap does not contain.
    """
    from fontTools.ttLib import TTFont

    font = TTFont(font_path)
    cmap = font.getBestCmap() or {}
    glyph_to_cp = {gname: cp for cp, gname in cmap.items()}
    glyph_indices = {gname: index for index, gname in enumerate(font.getGlyphOrder())}
    overrides = {}

    if 'GSUB' in font:
        gsub = font['GSUB'].table
        liga_lookup_indices = set()
        if gsub.FeatureList:
            for fr in gsub.FeatureList.FeatureRecord:
                if fr.FeatureTag in ('liga', 'rlig'):
                    liga_lookup_indices.update(fr.Feature.LookupListIndex)

        for li in liga_lookup_indices:
            lookup = gsub.LookupList.Lookup[li]
            for st in lookup.SubTable:
                actual = st.ExtSubTable if lookup.LookupType == 7 and hasattr(st, 'ExtSubTable') else st
                if not hasattr(actual, 'ligatures'):
                    continue
                for first_glyph, ligature_list in actual.ligatures.items():
                    if first_glyph not in glyph_to_cp:
                        continue
                    for lig in ligature_list:
                        if any(component not in glyph_to_cp for component in lig.Component):
                            continue
                        seq = tuple([glyph_to_cp[first_glyph]] + [glyph_to_cp[component] for component in lig.Component])
                        lig_cp = STANDARD_LIGATURE_MAP.get(seq)
                        if lig_cp is not None and lig_cp not in cmap:
                            overrides[lig_cp] = glyph_indices[lig.LigGlyph]

    font.close()
    return overrides


def _extract_pairpos_subtable(subtable, glyph_to_cp, raw_kern):
    """Extract kerning from ONE PairPos subtable (Format 1 or 2).

    Writes into `raw_kern` with `=`, not `+=`: one subtable states one value
    per pair, and the caller — never this function — decides how the subtables
    of a lookup combine.  See `_resolve_lookup_subtables` for that rule.

    A Format-1 record whose XAdvance is ZERO is recorded, because zero is a
    MEANINGFUL value there: it is how a designer writes "this specific pair is
    an exception, do not kern it" against a class rule that would otherwise
    fire.  A Format-2 cell of zero is NOT recorded — a class matrix is mostly
    zeros and a zero cell means "this subtable has nothing to say", which is
    also how HarfBuzz reads it (PairPosFormat2::apply returns false unless a
    nonzero value was applied, so the next subtable still gets its turn, while
    PairPosFormat1 returns true the moment the second glyph is found).
    Measured against hb-shape on DanteMT-Regular at upem 2048, T unkerned
    advance 1300:  "Ta" -> 1161 (class -139, no exception),  "Tà" -> 1265
    (exception -35 WINS over the class -139),  "Tä" -> 1300 (a zero exception,
    NO kern at all, though the class says -139).
    """
    if subtable.Format == 1:
        # Individual pairs
        for i, coverage_glyph in enumerate(subtable.Coverage.glyphs):
            if coverage_glyph not in glyph_to_cp:
                continue
            pair_set = subtable.PairSet[i]
            for pvr in pair_set.PairValueRecord:
                if pvr.SecondGlyph not in glyph_to_cp:
                    continue
                xa = 0
                if hasattr(pvr, 'Value1') and pvr.Value1:
                    xa = getattr(pvr.Value1, 'XAdvance', 0) or 0
                key = (coverage_glyph, pvr.SecondGlyph)
                # First record wins if a subtable lists a pair twice (malformed
                # but harmless): a shaper stops at the first match too.
                raw_kern.setdefault(key, xa)
    elif subtable.Format == 2:
        # Class-based pairs — iterate by class, not by glyph, to avoid
        # O(glyphs²) explosion for CJK fonts with many requested glyphs.
        class_def1 = subtable.ClassDef1.classDefs if subtable.ClassDef1 else {}
        class_def2 = subtable.ClassDef2.classDefs if subtable.ClassDef2 else {}
        coverage_set = set(subtable.Coverage.glyphs)

        # Build reverse mappings: class_id -> list of glyph names
        left_by_class = {}   # only glyphs in coverage AND glyph_to_cp
        for glyph in glyph_to_cp:
            if glyph not in coverage_set:
                continue
            c1 = class_def1.get(glyph, 0)
            left_by_class.setdefault(c1, []).append(glyph)

        right_by_class = {}  # all glyphs in glyph_to_cp
        for glyph in glyph_to_cp:
            c2 = class_def2.get(glyph, 0)
            right_by_class.setdefault(c2, []).append(glyph)

        # Iterate class pairs (typically << glyph pairs)
        for c1, class1_rec in enumerate(subtable.Class1Record):
            if c1 not in left_by_class:
                continue
            for c2, c2_rec in enumerate(class1_rec.Class2Record):
                xa = 0
                if hasattr(c2_rec, 'Value1') and c2_rec.Value1:
                    xa = getattr(c2_rec.Value1, 'XAdvance', 0) or 0
                if xa == 0:
                    continue
                if c2 not in right_by_class:
                    continue
                for lg in left_by_class[c1]:
                    for rg in right_by_class[c2]:
                        raw_kern.setdefault((lg, rg), xa)


def _resolve_lookup_subtables(lookup, glyph_to_cp):
    """Resolve the PairPos subtables of ONE lookup, first match wins.

    OpenType: the subtables of a lookup are searched IN ORDER and only the
    first one that matches is applied ("the client searches the subtables in
    order until it finds a subtable that describes the current glyph
    context").  HarfBuzz implements exactly that -- OT::Lookup::dispatch stops
    at the first subtable whose apply() returns true.

    This function used to be absent, and the extractor SUMMED every subtable
    of a lookup into one dict.  That is the shape a Monotype-style kern lookup
    is built in -- a small Format-1 subtable of EXCEPTIONS in front of a big
    Format-2 class matrix -- so summing applied the exception AND the rule it
    was written to override.  Measured on the 12 installed families
    (docs/kerning-subtable-precedence-2026-09-07.md): DanteMT 26-29 pairs per
    style, Doves 742, InknutJunicode italic 1123, WarblerText up to 1458,
    Edgar up to 88.  Worst observed error was DanteMT "Tà" at -174 design
    units where the designer wrote -35, i.e. five times too tight.

    Returns {(left_glyph, right_glyph): design_units}, zeros included -- a
    zero here is a designer's explicit "do not kern this pair" and must
    survive until the caller has finished overlaying, or the class rule it
    cancels leaks straight back in.
    """
    resolved = {}
    for st in lookup.SubTable:
        # Unwrap Extension (lookup type 9) wrappers. After unwrapping,
        # `lookup.LookupType` is still 9, so we must look at the *effective*
        # type carried on the extension subtable to know whether `actual` is
        # a PairPos table.
        actual = st
        if lookup.LookupType == 9 and hasattr(st, 'ExtSubTable'):
            actual = st.ExtSubTable
        effective_type = getattr(st, 'ExtensionLookupType', lookup.LookupType)
        if not hasattr(actual, 'Format'):
            continue
        # _extract_pairpos_subtable assumes a Type-2 (PairPos) subtable. Other
        # lookup types reachable through the kern feature (cursive attachment,
        # mark-to-mark, contextual, etc.) have a different shape and crash
        # inside the extractor. Skip them with a debug note rather than
        # aborting the whole build. Modern fonts often ship kern via
        # Extension-wrapped PairPos, so checking the effective type instead of
        # the outer type is what makes those lookups actually reach the
        # extractor.
        if effective_type != 2:
            print(f"  Debug: skipping unsupported GPOS kern lookupType="
                  f"{effective_type} (outer={lookup.LookupType}, Format={actual.Format})",
                  file=sys.stderr)
            continue
        sub_kern = {}
        _extract_pairpos_subtable(actual, glyph_to_cp, sub_kern)
        for key, val in sub_kern.items():
            # setdefault, not assignment: an EARLIER subtable already spoke for
            # this pair and a shaper would never have reached this one.
            resolved.setdefault(key, val)
    return resolved


def extract_kerning_fonttools(font_path, codepoints, ppem):
    """Extract kerning pairs from a font file using fonttools.

    Returns dict of {(leftCp, rightCp): pixel_adjust} for the given
    codepoints.  Values are scaled from font design units to integer
    pixels at ppem.
    """
    from fontTools.ttLib import TTFont

    font = TTFont(font_path)
    units_per_em = font['head'].unitsPerEm
    cmap = font.getBestCmap() or {}

    # Build glyph_name -> [codepoints] map (preserves aliases where multiple
    # codepoints share a glyph, e.g. space/nbsp)
    glyph_to_cps = {}
    for cp in codepoints:
        gname = cmap.get(cp)
        if gname:
            glyph_to_cps.setdefault(gname, []).append(cp)
    # Flat dict for membership checks and subtable extraction (uses keys only)
    glyph_to_cp = glyph_to_cps

    # Collect raw kerning values in font design units.
    #
    # The two sources are collected SEPARATELY and then overlaid, GPOS winning,
    # rather than summed into one dict. A font that predates OpenType layout
    # commonly ships the SAME pairs twice — once in the legacy `kern` table for
    # non-OT clients, once in GPOS — and summing them applies the designer's
    # correction twice. LibrisADF is such a font: `kern` and the GPOS kern
    # feature carry byte-identical pair sets (1053 pairs, regular), so T+o came
    # out at -214/1000 em instead of -107 and every T/Y pair saturated the
    # int8_t 4.4 floor (-8.0 px) at 18 pt. Overlaying is also what the OpenType
    # spec asks for: where both exist, GPOS supersedes `kern`.
    #
    # Legacy-ONLY pairs still survive the overlay, which is what
    # optical_kern.py depends on — it writes its synthesised pairs into a fresh
    # `kern` table and never emits a pair the designer already ruled on in GPOS
    # (optical_kern.py:390-393), so nothing it produces is shadowed here.
    #
    # gpos_kern may hold an explicit ZERO for a pair (a Format-1 exception that
    # cancels a class rule, see _extract_pairpos_subtable). The overlay must
    # keep that zero and let it erase any legacy value for the same pair: the
    # designer's OpenType ruling is "do not kern this", and reverting to the
    # legacy table's value would be exactly the override this file exists to
    # avoid. `dict.update` does that; the final `if adjust != 0` then drops the
    # pair from the shipped table, which is what "do not kern" means on device.
    raw_kern = {}   # (left_glyph_name, right_glyph_name) -> design_units
    gpos_kern = {}  # same, GPOS only — overlaid onto raw_kern below

    # 1. Legacy kern table
    if 'kern' in font:
        for subtable in font['kern'].kernTables:
            if hasattr(subtable, 'kernTable'):
                for (lg, rg), val in subtable.kernTable.items():
                    if lg in glyph_to_cp and rg in glyph_to_cp:
                        raw_kern[(lg, rg)] = raw_kern.get((lg, rg), 0) + val

    # 2. GPOS 'kern' feature
    if 'GPOS' in font:
        gpos = font['GPOS'].table
        kern_lookup_indices = set()
        if gpos.FeatureList:
            for fr in gpos.FeatureList.FeatureRecord:
                if fr.FeatureTag == 'kern':
                    kern_lookup_indices.update(fr.Feature.LookupListIndex)
        # Subtables of ONE lookup: first match wins (_resolve_lookup_subtables).
        # Separate lookups: SUMMED, because a shaper runs every lookup of the
        # feature in turn and each applies its own adjustment on top of the
        # last. Verified harmless on all 12 installed families: no pair is
        # carried by two different kern lookups in any of them (measured
        # 2026-09-07, cross-lookup overlap 0 everywhere).
        for li in sorted(kern_lookup_indices):
            lookup = gpos.LookupList.Lookup[li]
            for key, val in _resolve_lookup_subtables(lookup, glyph_to_cp).items():
                gpos_kern[key] = gpos_kern.get(key, 0) + val

    font.close()

    # GPOS supersedes the legacy table pair-for-pair; legacy-only pairs remain.
    shadowed = sum(1 for k in gpos_kern if k in raw_kern)
    if shadowed:
        print(f"  Debug: {shadowed} pair(s) present in BOTH the legacy kern table and "
              f"GPOS; GPOS wins (summing them would double the designer's correction)",
              file=sys.stderr)
    raw_kern.update(gpos_kern)

    # Scale design-unit kerning values to 4.4 fixed-point pixels.
    # Expand glyph aliases: if multiple codepoints share a glyph, emit kern
    # pairs for all codepoint combinations.
    scale = ppem / units_per_em
    result = {}  # (leftCp, rightCp) -> 4.4 fixed-point adjust
    for (lg, rg), du in raw_kern.items():
        adjust = fp4_from_design_units(du, scale)
        if adjust != 0:
            for lcp in glyph_to_cps[lg]:
                for rcp in glyph_to_cps[rg]:
                    result[(lcp, rcp)] = adjust
    return result


def derive_kern_classes(kern_map):
    """Derive class-based kerning from a pair map.

    Returns (kern_left_classes, kern_right_classes, kern_matrix,
             kern_left_class_count, kern_right_class_count) where:
    - kern_left_classes: sorted list of (codepoint, classId) tuples
    - kern_right_classes: sorted list of (codepoint, classId) tuples
    - kern_matrix: flat list of int8 values (left_class_count * right_class_count)
    - kern_left_class_count: number of distinct left classes
    - kern_right_class_count: number of distinct right classes
    """
    if not kern_map:
        return [], [], [], 0, 0

    all_left_cps = {lcp for lcp, _ in kern_map}
    all_right_cps = {rcp for _, rcp in kern_map}

    sorted_right_cps = sorted(all_right_cps)
    sorted_left_cps = sorted(all_left_cps)

    # Group left codepoints by identical adjustment row
    left_profile_to_class = {}
    left_class_map = {}
    left_class_id = 1
    for lcp in sorted(all_left_cps):
        row = tuple(kern_map.get((lcp, rcp), 0) for rcp in sorted_right_cps)
        if row not in left_profile_to_class:
            left_profile_to_class[row] = left_class_id
            left_class_id += 1
        left_class_map[lcp] = left_profile_to_class[row]

    # Group right codepoints by identical adjustment column
    right_profile_to_class = {}
    right_class_map = {}
    right_class_id = 1
    for rcp in sorted(all_right_cps):
        col = tuple(kern_map.get((lcp, rcp), 0) for lcp in sorted_left_cps)
        if col not in right_profile_to_class:
            right_profile_to_class[col] = right_class_id
            right_class_id += 1
        right_class_map[rcp] = right_profile_to_class[col]

    kern_left_class_count = left_class_id - 1
    kern_right_class_count = right_class_id - 1

    if kern_left_class_count > 255 or kern_right_class_count > 255:
        print(f"WARNING: kerning class count exceeds uint8_t range "
              f"(left={kern_left_class_count}, right={kern_right_class_count}), "
              f"dropping kerning for this style",
              file=sys.stderr)
        return ([], [], [], 0, 0)

    # Build the class x class matrix
    kern_matrix = [0] * (kern_left_class_count * kern_right_class_count)
    for (lcp, rcp), adjust in kern_map.items():
        lc = left_class_map[lcp] - 1
        rc = right_class_map[rcp] - 1
        kern_matrix[lc * kern_right_class_count + rc] = adjust

    # Build sorted class entry lists
    kern_left_classes = sorted(left_class_map.items())
    kern_right_classes = sorted(right_class_map.items())

    return (kern_left_classes, kern_right_classes, kern_matrix,
            kern_left_class_count, kern_right_class_count)


def extract_ligatures_fonttools(font_path, codepoints):
    """Extract ligature substitution pairs from a font file using fonttools.

    Returns list of (packed_pair, ligature_codepoint) for the given codepoints.
    Multi-character ligatures are decomposed into chained pairs.
    """
    from fontTools.ttLib import TTFont

    font = TTFont(font_path)
    cmap = font.getBestCmap() or {}

    # Build glyph_name -> codepoint and codepoint -> glyph_name maps
    glyph_to_cp = {}
    cp_to_glyph = {}
    for cp, gname in cmap.items():
        glyph_to_cp[gname] = cp
        cp_to_glyph[cp] = gname

    # Collect raw ligature rules: (sequence_of_codepoints) -> ligature_codepoint
    raw_ligatures = {}  # tuple of codepoints -> ligature codepoint

    if 'GSUB' in font:
        gsub = font['GSUB'].table

        LIGATURE_FEATURES = ('liga', 'rlig')
        liga_lookup_indices = set()
        if gsub.FeatureList:
            for fr in gsub.FeatureList.FeatureRecord:
                if fr.FeatureTag in LIGATURE_FEATURES:
                    liga_lookup_indices.update(fr.Feature.LookupListIndex)

        for li in liga_lookup_indices:
            lookup = gsub.LookupList.Lookup[li]
            for st in lookup.SubTable:
                actual = st
                # Unwrap Extension (lookup type 7) wrappers
                if lookup.LookupType == 7 and hasattr(st, 'ExtSubTable'):
                    actual = st.ExtSubTable
                # LigatureSubst is lookup type 4
                if not hasattr(actual, 'ligatures'):
                    continue
                for first_glyph, ligature_list in actual.ligatures.items():
                    if first_glyph not in glyph_to_cp:
                        continue
                    first_cp = glyph_to_cp[first_glyph]
                    for lig in ligature_list:
                        component_cps = []
                        valid = True
                        for comp_glyph in lig.Component:
                            if comp_glyph not in glyph_to_cp:
                                valid = False
                                break
                            component_cps.append(glyph_to_cp[comp_glyph])
                        if not valid:
                            continue
                        seq = tuple([first_cp] + component_cps)
                        if lig.LigGlyph in glyph_to_cp:
                            lig_cp = glyph_to_cp[lig.LigGlyph]
                        elif seq in STANDARD_LIGATURE_MAP:
                            lig_cp = STANDARD_LIGATURE_MAP[seq]
                        else:
                            seq_str = ', '.join(f'U+{cp:04X}' for cp in seq)
                            print(f"ligatures: WARNING: dropping ligature ({seq_str}) -> "
                                  f"glyph '{lig.LigGlyph}': output glyph has no cmap entry "
                                  f"and input sequence is not in STANDARD_LIGATURE_MAP",
                                  file=sys.stderr)
                            continue
                        raw_ligatures[seq] = lig_cp

    font.close()

    # Filter: only keep ligatures where all input and output codepoints are
    # in our generated glyph set, and all codepoints fit in 16 bits.
    #
    # The on-disk format packs each component as a uint16 (the 3+ chained
    # path packs `intermediate_cp << 16 | last_cp`, where `intermediate_cp`
    # is the lig_cp of the prefix). Dropping any seq with an SMP cp here —
    # plus any lig_cp > 0xFFFF — means every cp that reaches `packed = … <<
    # 16 | …` below is already 16-bit safe, including the chained path
    # (intermediate_cp = filtered[prefix] is filtered too).
    codepoints_set = set(codepoints)
    filtered = {}
    for seq, lig_cp in raw_ligatures.items():
        if lig_cp not in codepoints_set or lig_cp > 0xFFFF:
            continue
        if any(cp > 0xFFFF for cp in seq):
            continue
        if not is_presentation_ligature(lig_cp):
            print(f"ligatures: skipping {''.join(chr(c) for c in seq)} -> "
                  f"U+{lig_cp:04X} ({chr(lig_cp)}): output is a LETTER, not a "
                  f"presentation form — substituting it would change the text",
                  file=sys.stderr)
            continue
        if all(cp in codepoints_set for cp in seq):
            filtered[seq] = lig_cp

    # Decompose into chained pairs
    pairs = []
    # First pass: collect all 2-codepoint ligatures
    two_char = {seq: lig_cp for seq, lig_cp in filtered.items() if len(seq) == 2}
    for seq, lig_cp in two_char.items():
        packed = (seq[0] << 16) | seq[1]
        pairs.append((packed, lig_cp))

    # Second pass: decompose 3+ codepoint ligatures into chained pairs
    for seq, lig_cp in filtered.items():
        if len(seq) < 3:
            continue
        prefix = seq[:-1]
        last_cp = seq[-1]
        if prefix in filtered:
            intermediate_cp = filtered[prefix]
            packed = (intermediate_cp << 16) | last_cp
            pairs.append((packed, lig_cp))
        else:
            print(f"ligatures: skipping {len(seq)}-char ligature "
                  f"({', '.join(f'U+{cp:04X}' for cp in seq)}) -> U+{lig_cp:04X}: "
                  f"no intermediate ligature for prefix", file=sys.stderr)

    # Sort by packed pair key — on-device lookup uses binary search
    pairs.sort(key=lambda p: p[0])
    return pairs


def synth_params_for_size(synthetic, size):
    """Compute per-size synthetic-style parameters in FreeType units.

    `synthetic` is a dict with optional keys:
      embolden_em  x-strength as a fraction of the em (0 = no embolden)
      y_ratio      y-strength as a fraction of x-strength (default 0.5 —
                   vertical growth eats x-height and closes counters, so it
                   gets half strength)
      slant_deg    oblique shear angle in degrees (0 = no shear)
      baseline_shift_em
                   raise (+) or lower (-) the whole outline, as a fraction of
                   the em. NOT a design change: it reconciles two faces whose
                   BASELINE CONVENTIONS differ. A face draws its flat-bottomed
                   letters a couple of units below y=0 so the rasterizer has
                   something to round; the amount is the designer's choice and
                   two faces need not agree. Doves puts its flat bottoms at
                   -2/1000 em and Coelacanth Italic at -10, so mixing them in
                   one line lands the italic a whole pixel low once the
                   rounding falls the wrong way. Measured, not guessed: read
                   both faces' yMin histograms and shift by the difference.

    Returns (x_strength, y_strength, shear_xy, y_shift) where the strengths and
    the shift are 26.6 pixel units at this size's ppem (the converter renders at
    150 DPI, so ppem = size * 150 / 72) and shear_xy is the 16.16 matrix
    coefficient.
    """
    ppem = size * 150.0 / 72.0

    def at_size(key, default):
        """`key@<size>` wins over `key` for this one size."""
        return float(synthetic.get(f"{key}@{size}", synthetic.get(key, default)))

    embolden_em = at_size("embolden_em", 0.0)
    y_ratio = at_size("y_ratio", 0.5)
    slant_deg = at_size("slant_deg", 0.0)
    baseline_shift_em = at_size("baseline_shift_em", 0.0)
    x_strength = int(round(embolden_em * ppem * 64))
    y_strength = int(round(x_strength * y_ratio))
    shear_xy = int(round(math.tan(math.radians(slant_deg)) * 0x10000)) if slant_deg else 0
    y_shift = int(round(baseline_shift_em * ppem * 64))
    return x_strength, y_strength, shear_xy, y_shift


def double_strike_px_for_size(synthetic, size):
    """Horizontal overprint offset, in whole device pixels at this size.

    A typewriter had no bold cut. Emphasis was the same slug struck twice with
    the carriage barely advanced, so the letterform is not redrawn -- it is
    printed on top of itself a hair to the right. Emulating THAT rather than
    emboldening the outline matters for a monospace face: growing an outline
    also grows the advance (measured +7.5% at embolden_em 0.045), which breaks
    the one guarantee a mono face makes, that every glyph fills the same cell.
    An overprint leaves the advance untouched.

    Two spellings, so a value can be pinned either way:
      double_strike_px  absolute device pixels at the rasterised size
      double_strike_em  a fraction of the em, which scales across size slots
                        and across hi-res tiers
    """
    if not synthetic:
        return 0
    ppem = size * 150.0 / 72.0
    if "double_strike_em" in synthetic:
        return int(round(float(synthetic["double_strike_em"]) * ppem))
    return int(round(float(synthetic.get("double_strike_px", 0))))


def underline_connect_params(synthetic):
    """Settings for joining a drawn underline cut across the monospace grid.

    An underline face draws its rule inside the glyph's own bbox, so the rule
    stops short of the advance and the line breaks at every character. Measured
    on Nitti Typewriter Underline at 75 ppem: the rule spans pen-x 3..41 on `a`
    and 5..39 on `n` against an advance of 45, losing 7 and 11 px per cell.

    Returns (enabled, overlap_px, min_cov). min_cov defaults to
    0.80, not 0.85. The rule's two antialiased end columns fall under the ink
    threshold, so a 13-column bar measures 11/13 = 0.846 -- and a default of
    0.85 sat just above a value this face produces naturally, silently leaving
    13 glyphs unjoined at 1x including SPACE, H and z. Measured across 645
    glyphs, dropping to 0.80 rescues exactly those 13 and changes nothing else.
    """
    if not synthetic:
        return False, 0, 0.80
    if not synthetic.get("underline_connect"):
        return False, 0, 0.80
    overlap = int(round(float(synthetic.get("underline_overlap_px", 1))))
    min_cov = float(synthetic.get("underline_min_cov", 0.80))
    return True, max(0, overlap), min_cov


def strike_jitter_for_glyph(synthetic, code_point):
    """Per-glyph variation of the second impression: (dx, dy, ink).

    A typewriter's slugs do not all strike alike -- one sits a hair high, the
    next prints a touch dry -- and it is that unevenness, more than the weight,
    that makes typed text look typed. Baked per GLYPH at build time, so `a`
    differs from `e` differs from `H` across the whole face.

    DETERMINISTIC, keyed on the codepoint and an explicit seed rather than a
    live RNG. Two builds of one recipe must be byte-identical: the build cache
    is content-addressed, cards are verified by hash, and a cut you liked has to
    be reproducible. A random() here would quietly break all three.

    Knobs, all optional:
      double_strike_jitter_px    max |dx| and |dy| deviation, whole pixels
      double_strike_dy           base vertical offset, whole pixels
      double_strike_ink_jitter   0..1, how much the strike's coverage may drop
      double_strike_seed         change to reshuffle the whole face
    """
    if not synthetic:
        return 0, 0, 1.0
    jitter = int(round(float(synthetic.get("double_strike_jitter_px", 0))))
    base_dy = int(round(float(synthetic.get("double_strike_dy", 0))))
    ink_jitter = float(synthetic.get("double_strike_ink_jitter", 0.0))
    if jitter == 0 and base_dy == 0 and ink_jitter == 0.0:
        return 0, base_dy, 1.0

    seed = int(synthetic.get("double_strike_seed", 0))
    # zlib.crc32 rather than hash(): Python salts str/bytes hashing per process
    # (PYTHONHASHSEED), so hash() would give a different face on every run --
    # the exact non-reproducibility this function exists to avoid.
    h = zlib.crc32(f"{seed}:{code_point}".encode())
    dx = (h % (2 * jitter + 1)) - jitter if jitter else 0
    dy = ((h >> 8) % (2 * jitter + 1)) - jitter if jitter else 0
    # Dryness varies between `ink_min` and full, never below.
    #
    # Without a floor, ink jitter dims some glyphs enough that they read as
    # WEAK rather than dry, and a handful of weak letters costs the line its
    # boldness even though total ink coverage barely moves (measured: 19.50%
    # with jitter vs 19.16% without -- the eye is reading per-glyph weight, not
    # coverage). The floor keeps the texture and drops the weak letters.
    ink_min = float(synthetic.get("double_strike_ink_min", 0.0))
    ink = 1.0 - ((h >> 16) & 0xFF) / 255.0 * ink_jitter
    if ink < ink_min:
        ink = ink_min
    return dx, base_dy + dy, ink


def spacing_params_for_size(spacing, ppem):
    """Per-size advance deltas, in FreeType 16.16, from an em-relative spec.

    Returns (tracking, word_space): tracking is added to EVERY glyph's advance,
    word_space additionally to U+0020/U+00A0 only. Both are advance-only --
    outlines and bitmaps are untouched, so this letterspaces a face without
    distorting a single letterform.

    Exists for MIXED-SOURCE families. A borrowed italic keeps its own donor's
    fit and word space, which are drawn against a different roman: Junicode's
    space measures 0.32 em against Inknut's 0.28, so an italic phrase inside an
    Inknut sentence opens up at every word boundary while the letters sit right.
    Neither `scale:` nor the wdth axis can fix that -- both move the space in
    proportion with everything else.
    """
    if not spacing:
        return 0, 0
    track = int(round(spacing.get("tracking_em", 0.0) * ppem * 65536))
    word = int(round(spacing.get("word_space_em", 0.0) * ppem * 65536))
    return track, word


def rasterize_font_style(fontfile, size, intervals, style_id=0, force_autohint=False,
                         no_hinting=False,
                         drop_codepoints=None,
                         fallback_fontfile=None, synthetic=None, spacing=None,
                         line_height_px=None, line_height_scale=None):
    """Rasterize all glyphs for one font style. Returns StyleRasterData.

    `synthetic`, when set, is a dict (see synth_params_for_size) describing a
    build-time synthetic style: glyph outlines are emboldened and/or sheared
    before rendering, per docs/synthetic-font-styles.md.

    `spacing`, when set, is a dict (see spacing_params_for_size) of advance-only
    tracking and word-space deltas.

    `no_hinting` loads the PRIMARY face's glyphs with FT_LOAD_NO_HINTING: the
    outline is scaled and rendered with no grid fitting at all. Fallback faces
    keep the default load, so a family that opts out of hinting does not also
    change the Noto/TeX Gyre glyphs it borrows. For a face that ships no
    bytecode the default is FreeType's autohinter, which is not neutral -- on
    Albo it drew the roman 4-10% heavier than its outline and, on one e
    outline, sealed the mouth at 8-9.75 ppem (crosspoint-simulator
    docs/albo-hinting-options-2026-09-26.md). Exclusive with force_autohint.
    """
    import freetype

    if no_hinting and force_autohint:
        raise ValueError("no_hinting and force_autohint are mutually exclusive")

    style_names = {0: "regular", 1: "bold", 2: "italic", 3: "bolditalic"}
    style_label = style_names.get(style_id, str(style_id))

    face = freetype.Face(fontfile)
    # Set font size at 150 DPI (matching fontconvert.py) BEFORE any glyph load.
    # load_glyph() with FT_LOAD_RENDER renders at the active size, so calling
    # it before set_char_size() would waste work at the default size and risk
    # Invalid_Size_Handle on some fonts.
    face.set_char_size(size << 6, size << 6, 150, 150)
    ligature_glyph_indices = extract_ligature_glyph_indices_fonttools(fontfile)
    # A CHAIN, not one face. `fallback_fontfile` may name several faces
    # separated by os.pathsep, tried in order.
    #
    # Why: NotoSans-Regular -- the broad fallback -- does NOT contain the Arrows
    # block (U+2190-21FF). Noto puts arrows in NotoSansSymbols. So every family
    # that asked for `reading` (which covers U+2150-22FF) and did not happen to
    # have arrows in its OWN face shipped without them, and the only family that
    # showed arrows was TeXGyreSchola, whose face has them natively. Reported
    # 2026-08-17: "only edgar seems to have unicode arrows" / "it is texgyre not
    # edgar". One fallback cannot cover the union of blocks `reading` asks for.
    fallback_faces = []
    for part in (fallback_fontfile or "").split(os.pathsep):
        if not part:
            continue
        face_i = freetype.Face(part)
        face_i.set_char_size(size << 6, size << 6, 150, 150)
        fallback_faces.append(face_i)

    # Synthetic styles must split load from render so the outline can be
    # modified in between; real styles keep the single-call FT_LOAD_RENDER
    # fast path.
    track_adv, word_adv = spacing_params_for_size(spacing, face.size.x_ppem)
    if track_adv or word_adv:
        print(f"  [{style_label}] Spacing: tracking={track_adv / 65536:.2f} px, "
              f"word space {word_adv / 65536:+.2f} px (advance only)", file=sys.stderr)

    synth_x, synth_y, synth_shear, synth_dy = (0, 0, 0, 0)
    ds_px = double_strike_px_for_size(synthetic, size)
    if synthetic:
        synth_x, synth_y, synth_shear, synth_dy = synth_params_for_size(synthetic, size)
        print(f"  [{style_label}] Synthetic: embolden x={synth_x} y={synth_y} (26.6 px units), "
              f"shear xy={synth_shear} (16.16), baseline dy={synth_dy} (26.6 px units), "
              f"double-strike {ds_px} px", file=sys.stderr)
        load_flags = freetype.FT_LOAD_DEFAULT | freetype.FT_LOAD_NO_BITMAP
    else:
        load_flags = freetype.FT_LOAD_RENDER
    if force_autohint:
        load_flags |= freetype.FT_LOAD_FORCE_AUTOHINT
    # The primary face's flags. Fallback faces always take `load_flags`.
    primary_flags = load_flags | (freetype.FT_LOAD_NO_HINTING if no_hinting else 0)
    if no_hinting:
        print(f"  [{style_label}] Hinting: none (FT_LOAD_NO_HINTING, primary face only)", file=sys.stderr)

    def apply_synthetic_and_render(f):
        """Embolden (centered) then shear the loaded outline, then render.

        Order matters: embolden-then-shear — shearing first distorts the
        stroke stress that the embolden then amplifies. Fallback-font glyphs
        get the same treatment; the strengths are pixel-space (26.6 at this
        ppem), so they apply uniformly regardless of the source font's UPM.
        """
        slot = f.glyph
        if slot.format == freetype.FT_GLYPH_FORMAT_OUTLINE:
            outline_ref = ctypes.byref(slot.outline._FT_Outline)
            if synth_x or synth_y:
                err = freetype.FT_Outline_EmboldenXY(outline_ref, synth_x, synth_y)
                if err:
                    raise RuntimeError(
                        f"FT_Outline_EmboldenXY failed (error {err}) for style {style_label}")
                # Center the growth (KOReader's trick) so bearings stay honest.
                freetype.FT_Outline_Translate(outline_ref, -(synth_x // 2), -(synth_y // 2))
            if synth_shear:
                m = freetype.FT_Matrix()
                m.xx = 0x10000
                m.xy = synth_shear
                m.yx = 0
                m.yy = 0x10000
                freetype.FT_Outline_Transform(outline_ref, ctypes.byref(m))
            if synth_dy:
                # LAST, and deliberately so. The embolden's centering translate
                # already moved the outline down by half the y-strength; shear
                # leaves y alone. Applying the baseline shift after both means
                # the number in the recipe is the shift that actually lands,
                # rather than one the later steps eat into. bitmap_top comes
                # out of FT_Render_Glyph below, so it follows the outline and
                # needs no correction of its own.
                freetype.FT_Outline_Translate(outline_ref, 0, synth_dy)
            err = freetype.FT_Render_Glyph(slot._FT_GlyphSlot, freetype.FT_RENDER_MODE_NORMAL)
            if err:
                raise RuntimeError(
                    f"FT_Render_Glyph failed (error {err}) for style {style_label}")

    def load_glyph(code_point):
        glyph_index = face.get_char_index(code_point)
        if glyph_index == 0:
            glyph_index = ligature_glyph_indices.get(code_point, 0)
        if glyph_index > 0:
            face.load_glyph(glyph_index, primary_flags)
            if synthetic:
                apply_synthetic_and_render(face)
            return face
        for fb in fallback_faces:
            fallback_glyph_index = fb.get_char_index(code_point)
            if fallback_glyph_index > 0:
                fb.load_glyph(fallback_glyph_index, load_flags)
                if synthetic:
                    apply_synthetic_and_render(fb)
                return fb
        return None

    # Validate intervals: remove codepoints not present in the font.
    # Only check glyph existence via get_char_index — do NOT call
    # load_glyph here, as that triggers FT_LOAD_RENDER at the target
    # DPI and doubles total rasterization time for no benefit.
    print(f"  [{style_label}] Validating intervals against font...", file=sys.stderr)
    validated_intervals = []
    # The audit trail for silent pruning. Every REQUESTED codepoint that no
    # face in the chain can supply lands here and is PRINTED below -- this
    # audit exists because U+2212 MINUS shipped missing from three families
    # and the first anyone knew was tofu in a Claude reply on the device
    # (docs/font-unicode-coverage.md, 2026-08-20). Explicit --drop-codepoints
    # are not listed: those are chosen, not lost.
    pruned_codepoints = []
    for i_start, i_end in intervals:
        start = i_start
        for code_point in range(i_start, i_end + 1):
            has_primary = face.get_char_index(code_point) != 0 or code_point in ligature_glyph_indices
            has_fallback = any(fb.get_char_index(code_point) != 0
                               for fb in fallback_faces)
            if not has_primary and not has_fallback and code_point not in (drop_codepoints or ()):
                pruned_codepoints.append(code_point)
            # An explicit drop is treated as "not covered" so it splits the
            # interval through the SAME path a genuinely missing glyph takes.
            # Dropping via the source cmap does not work here: the fallback face
            # would simply supply the glyph instead, which is exactly what
            # happened when U+2E3B (three-em dash, 276 px wide at 3x) survived a
            # cmap drop and still overflowed EpdGlyph's uint8 width.
            if code_point in (drop_codepoints or ()):
                has_primary = False
                has_fallback = False
            if not has_primary and not has_fallback:
                if start < code_point:
                    validated_intervals.append((start, code_point - 1))
                start = code_point + 1
        if start <= i_end:
            validated_intervals.append((start, i_end))

    if pruned_codepoints:
        # Compact ranges, so a lost block reads as one line, not 256.
        ranges = []
        for cp in pruned_codepoints:
            if ranges and cp == ranges[-1][1] + 1:
                ranges[-1][1] = cp
            else:
                ranges.append([cp, cp])
        pretty = ", ".join(f"U+{a:04X}" if a == b else f"U+{a:04X}-{b:04X}"
                           for a, b in ranges)
        print(f"  [{style_label}] PRUNED {len(pruned_codepoints)} requested "
              f"codepoint(s) no face in the chain can supply: {pretty}",
              file=sys.stderr)

    intervals = validated_intervals
    total_glyphs = sum(end - start + 1 for start, end in intervals)
    print(f"  [{style_label}] Validated: {len(intervals)} intervals, {total_glyphs} glyphs", file=sys.stderr)

    # Rasterize all glyphs
    total_bitmap_size = 0
    all_glyphs = []

    for i_start, i_end in intervals:
        for code_point in range(i_start, i_end + 1):
            f = load_glyph(code_point)
            if f is None:
                glyph = GlyphProps(0, 0, 0, 0, 0, 0, total_bitmap_size, code_point)
                all_glyphs.append((glyph, b''))
                continue

            bitmap = f.glyph.bitmap

            # Build 4-bit grayscale bitmap (same logic as fontconvert.py).
            #
            # FreeType returns the buffer with bitmap.pitch as the row stride
            # in bytes, which can be negative when the bitmap is stored
            # bottom-up. Iterating bitmap.buffer linearly assumes
            # pitch == width and a top-down layout — that holds in the common
            # case but breaks on padded or flipped bitmaps and corrupts the
            # output. Walk by (row, col) using the real pitch instead.
            #
            # Cache bitmap.buffer in a local — ctypes struct field access
            # creates a new Python wrapper object each time, so re-evaluating
            # it per pixel is catastrophically slow.
            # Normalise FreeType's buffer to a flat top-down list of 8-bit
            # coverage, then optionally overprint it. Doing this here means the
            # rest of the pipeline reads one plain list and never has to think
            # about pitch, flips, or the strike.
            _abs_pitch = abs(bitmap.pitch)
            _fbuf = bitmap.buffer
            src8 = []
            for y in range(bitmap.rows):
                ro = y * _abs_pitch if bitmap.pitch >= 0 else (bitmap.rows - 1 - y) * _abs_pitch
                src8.extend(_fbuf[ro:ro + bitmap.width])

            # Join a drawn underline rule across the cell.
            #
            # The rule is EXTENDED BY REPLICATING ONE OF ITS OWN COLUMNS, not by
            # drawing a rectangle. The bar is not a clean box -- it has soft top
            # and bottom edges and tapered end caps -- and copying a real
            # interior column carries that exact vertical ink profile outward,
            # so the join keeps the face's inky character instead of pasting a
            # hard-edged synthetic bar next to it. The tapered caps are
            # overwritten, which is precisely what has to happen for the rule to
            # become continuous.
            #
            # It reaches one pixel PAST the advance on each side so neighbouring
            # cells overlap rather than merely abut: abutting relies on exact
            # integer placement, and a single rounding step reopens the seam.
            # Overlap is free here because compositing is max(), so the doubled
            # region cannot print darker than the rule already is.
            glyph_left = f.glyph.bitmap_left
            ul_on, ul_overlap, ul_min_cov = underline_connect_params(synthetic)
            if ul_on and bitmap.width and bitmap.rows:
                gtop = f.glyph.bitmap_top
                bar_rows = []
                for y in range(bitmap.rows):
                    if y <= gtop:
                        continue          # at or above the baseline: not the rule
                    row = src8[y * bitmap.width:(y + 1) * bitmap.width]
                    if sum(1 for v in row if v > 32) >= ul_min_cov * bitmap.width:
                        bar_rows.append(y)
                if bar_rows:
                    # Source column: the one carrying the most ink through the
                    # band, i.e. a fully-inked interior column rather than a
                    # tapered end.
                    best_x, best_sum = 0, -1
                    for x in range(bitmap.width):
                        t = sum(src8[y * bitmap.width + x] for y in bar_rows)
                        if t > best_sum:
                            best_sum, best_x = t, x
                    col = {y: src8[y * bitmap.width + best_x] for y in bar_rows}

                    adv_px = int(round(f.glyph.linearHoriAdvance / 65536.0))
                    lo = -ul_overlap                      # pen-space span the
                    hi = adv_px + ul_overlap              # rule must cover
                    new_left = min(glyph_left, lo)
                    new_right = max(glyph_left + bitmap.width, hi)
                    new_w = new_right - new_left
                    shift = glyph_left - new_left

                    buf = [0] * (new_w * bitmap.rows)
                    for y in range(bitmap.rows):
                        rs = y * bitmap.width
                        rd = y * new_w + shift
                        buf[rd:rd + bitmap.width] = src8[rs:rs + bitmap.width]
                    for y in bar_rows:
                        v = col[y]
                        if not v:
                            continue
                        rd = y * new_w
                        for x in range(lo - new_left, hi - new_left):
                            if v > buf[rd + x]:
                                buf[rd + x] = v
                    src8 = buf
                    bitmap_width = new_w
                    glyph_left = new_left
                else:
                    bitmap_width = bitmap.width
            else:
                bitmap_width = bitmap.width

            render_w = bitmap_width
            render_rows = bitmap.rows
            pad_top = 0
            jx, jy, jink = strike_jitter_for_glyph(synthetic, code_point)
            off_x = max(0, ds_px + jx)
            off_y = jy
            if (off_x or off_y) and bitmap_width and bitmap.rows:
                # Overprint: max-composite the same coverage shifted right.
                #
                # Composited at 8-bit coverage, BEFORE the 2-bit quantisation
                # below, because ink overlaps as ink -- a strike landing half on
                # an antialiased edge should darken it, not stack two hard
                # edges. Compositing after quantisation loses exactly that.
                #
                # max(), not add(): a second impression of the same ribbon
                # cannot print darker than the ribbon's own black. Adding would
                # bloom every overlap to full black and lose the letterform.
                #
                # The bitmap grows by the offset; the ADVANCE deliberately does
                # not, which is the whole point of doing it this way.
                # The strike may sit above the baseline-relative top or below the
                # bottom row, so the bitmap grows in whichever direction it
                # went. `top` moves with pad_top -- it is the distance from the
                # baseline to the FIRST row, and we just added rows above.
                pad_top = max(0, -off_y)
                pad_bot = max(0, off_y)
                render_w = bitmap_width + off_x
                render_rows = bitmap.rows + pad_top + pad_bot
                comp = [0] * (render_w * render_rows)
                for y in range(bitmap.rows):
                    rs = y * bitmap_width
                    rd0 = (y + pad_top) * render_w              # first impression
                    rd1 = (y + pad_top + off_y) * render_w      # the strike
                    for x in range(bitmap_width):
                        v = src8[rs + x]
                        if not v:
                            continue
                        if v > comp[rd0 + x]:
                            comp[rd0 + x] = v
                        # Ink jitter dims the SECOND impression only: the first
                        # is the keystroke itself, the strike is the one that
                        # catches a drier part of the ribbon.
                        sv = int(v * jink) if jink < 1.0 else v
                        if sv > comp[rd1 + x + off_x]:
                            comp[rd1 + x + off_x] = sv
                src8 = comp

            pixels4g = []
            px = 0
            for y in range(render_rows):
                row_offset = y * render_w
                for x in range(render_w):
                    v = src8[row_offset + x]
                    if x % 2 == 0:
                        px = (v >> 4)
                    else:
                        px = px | (v & 0xF0)
                        pixels4g.append(px)
                        px = 0
                if render_w % 2 > 0:
                    pixels4g.append(px)
                    px = 0

            # Downsample to 2-bit bitmap
            pixels2b = []
            px = 0
            pitch = (render_w // 2) + (render_w % 2)
            for y in range(render_rows):
                for x in range(render_w):
                    px = px << 2
                    bm = pixels4g[y * pitch + (x // 2)]
                    bm = (bm >> ((x % 2) * 4)) & 0xF

                    if bm >= 12:
                        px += 3
                    elif bm >= 8:
                        px += 2
                    elif bm >= 4:
                        px += 1

                    if (y * render_w + x) % 4 == 3:
                        pixels2b.append(px)
                        px = 0
            if (render_w * render_rows) % 4 != 0:
                # Outer parens are for clarity: in Python `*` binds tighter
                # than `<<`, so the original `px << (4 - … % 4) * 2` already
                # evaluates as `px << ((4 - … % 4) * 2)`. Match the explicit
                # bracketing here so the shift width is obvious at a glance,
                # mirroring the inner-loop style in fontconvert.py.
                px = px << ((4 - (render_w * render_rows) % 4) * 2)
                pixels2b.append(px)

            packed = bytes(pixels2b)
            # Advance compensation for synthetic embolden: add the full
            # x-strength to the advance (FreeType and KOReader both do;
            # skipping it is what makes faux bold look cramped). The
            # strength is 26.6, linearHoriAdvance is 16.16: << 10 converts.
            # Advance-only spacing. Tracking lands on every glyph; the word-space
            # delta only on the two space characters, so the two knobs stay
            # independent -- tracking a face tighter must not also close its word
            # gaps. Clamped at zero: a negative advance would walk the cursor
            # backwards and overprint the previous glyph.
            spacing_adv = track_adv
            if code_point in (0x20, 0xA0):
                spacing_adv += word_adv
            advance_16_16 = max(0, f.glyph.linearHoriAdvance + (synth_x << 10) + spacing_adv)

            glyph = GlyphProps(
                width=render_w,
                height=render_rows,
                advance_x=fp4_from_ft16_16(advance_16_16),
                left=glyph_left,
                top=f.glyph.bitmap_top + pad_top,
                # left moves when the rule extends past the original bbox
                data_length=len(packed),
                data_offset=total_bitmap_size,
                code_point=code_point,
            )
            total_bitmap_size += len(packed)
            all_glyphs.append((glyph, packed))

    # Get font metrics from pipe character (same heuristic as fontconvert.py)
    load_glyph(ord('|'))

    # Leading override.
    #
    # advanceY otherwise comes straight from the face's own OS/2 metrics, which
    # is right until you swap one face for another in a fixed UI. Measured at
    # 12 pt: the four iA/IBM editor faces all sit at 33 px, PragmataPro at 28,
    # Nitti Typewriter at 25 -- so Nitti sets 24% denser than the face it
    # replaces even though its advance and x-height match exactly. This makes
    # the leading a decision rather than an inherited property.
    #
    # It changes ONLY the line advance. Glyphs, advance widths and the x-height
    # are untouched, so nothing reflows horizontally.
    advanceY = norm_ceil(face.size.height)
    if line_height_px:
        # Absolute: correct only for a single-size family. Across a ramp it
        # pins every size to one leading while the glyphs keep growing, so 18pt
        # overflows a line sized for 12pt. Use line_height_scale for a ramp.
        advanceY = int(line_height_px)
    elif line_height_scale:
        advanceY = int(round(advanceY * line_height_scale))
    ascender = norm_ceil(face.size.ascender)
    descender = norm_floor(face.size.descender)

    print(f"  [{style_label}] Metrics: advanceY={advanceY}, ascender={ascender}, descender={descender}", file=sys.stderr)
    print(f"  [{style_label}] Bitmap: {total_bitmap_size} bytes ({total_bitmap_size / 1024:.1f} KB)", file=sys.stderr)

    # --- Extract kerning and ligatures ---
    ppem = size * 150.0 / 72.0
    all_cps = set(g.code_point for g, _ in all_glyphs)

    kern_map = extract_kerning_fonttools(fontfile, all_cps, ppem)
    # SMP codepoints (> U+FFFF) cannot be stored in the uint16 kern codepoint
    # field; drop them before class derivation to avoid a downstream
    # struct.error when packing the binary kern tables.
    kern_map = {(lcp, rcp): v for (lcp, rcp), v in kern_map.items() if lcp <= 0xFFFF and rcp <= 0xFFFF}
    print(f"  [{style_label}] Kerning: {len(kern_map)} pairs extracted", file=sys.stderr)

    (kern_left_classes, kern_right_classes, kern_matrix,
     kern_left_class_count, kern_right_class_count) = derive_kern_classes(kern_map)

    if kern_map:
        matrix_size = kern_left_class_count * kern_right_class_count
        entries_size = (len(kern_left_classes) + len(kern_right_classes)) * 3
        print(f"  [{style_label}] Kerning classes: {kern_left_class_count} left, {kern_right_class_count} right, "
              f"{matrix_size + entries_size} bytes", file=sys.stderr)

    # SMP codepoints in ligature inputs / outputs are filtered inside
    # extract_ligatures_fonttools (see the codepoints_set filter), so every
    # entry returned here is already 16-bit safe.
    ligature_pairs = extract_ligatures_fonttools(fontfile, all_cps)
    if len(ligature_pairs) > 255:
        print(f"  [{style_label}] WARNING: {len(ligature_pairs)} ligature pairs exceeds uint8_t max (255), truncating",
              file=sys.stderr)
        ligature_pairs = ligature_pairs[:255]
    print(f"  [{style_label}] Ligatures: {len(ligature_pairs)} pairs", file=sys.stderr)

    return StyleRasterData(
        style_id=style_id,
        intervals=intervals,
        all_glyphs=all_glyphs,
        total_bitmap_size=total_bitmap_size,
        advanceY=advanceY,
        ascender=ascender,
        descender=descender,
        kern_left_classes=kern_left_classes,
        kern_right_classes=kern_right_classes,
        kern_matrix=kern_matrix,
        kern_left_class_count=kern_left_class_count,
        kern_right_class_count=kern_right_class_count,
        ligature_pairs=ligature_pairs,
    )


# --- Binary packing helpers ---

# EpdGlyph struct: 16 bytes, little-endian
GLYPH_STRUCT_FORMAT = "<BBHhhH2xI"
assert struct.calcsize(GLYPH_STRUCT_FORMAT) == 16


def pack_style_sections(sd):
    """Pack one StyleRasterData into binary section bytearrays.
    Returns (intervals_data, glyphs_data, kern_left, kern_right, kern_matrix, ligatures, bitmaps)."""
    intervals_data = bytearray()
    offset = 0
    for i_start, i_end in sd.intervals:
        intervals_data += struct.pack("<III", i_start, i_end, offset)
        offset += i_end - i_start + 1

    glyphs_data = bytearray()
    # EpdGlyph.width and .height are uint8_t, so a glyph over 255 px on
    # either axis cannot be expressed. struct.pack reports that as a bare
    # "'B' format requires 0 <= number <= 255" with no clue WHICH glyph or
    # even which field, which is useless in a 4-style 1800-glyph build --
    # it cost a 3x build run to work out that the answer was "the largest
    # size, one outlier codepoint". Say exactly what and how big -- and say it
    # about EVERY offender, not just the first: each rebuild of a hi-res tier
    # costs minutes, so a one-at-a-time report turns a 3-codepoint problem into
    # three full build cycles.
    oversized = []
    for glyph, packed in sd.all_glyphs:
        if glyph.width > 255 or glyph.height > 255:
            oversized.append((glyph.code_point, glyph.width, glyph.height))
    if oversized:
        seen = {}
        for cp, w, h in oversized:
            prev = seen.get(cp)
            if prev is None or (w, h) > prev:
                seen[cp] = (w, h)
        detail = ", ".join(
            f"U+{cp:04X} ({seen[cp][0]}x{seen[cp][1]} px)" for cp in sorted(seen)
        )
        raise ValueError(
            f"{len(seen)} glyph(s) rasterise over the 255 px limit of EpdGlyph's "
            f"uint8 width/height: {detail}. Either drop these codepoints for "
            f"this size (drop_codepoints in sd-fonts.yaml, or --drop-codepoints "
            f"for a single build) or build this family at a smaller size / "
            f"lower hi-res tier."
        )
    for glyph, packed in sd.all_glyphs:
        glyphs_data += struct.pack(GLYPH_STRUCT_FORMAT,
                                   glyph.width, glyph.height, glyph.advance_x,
                                   glyph.left, glyph.top,
                                   glyph.data_length, glyph.data_offset)

    kern_left_data = bytearray()
    for cp, cls in sd.kern_left_classes:
        kern_left_data += struct.pack("<HB", cp, cls)

    kern_right_data = bytearray()
    for cp, cls in sd.kern_right_classes:
        kern_right_data += struct.pack("<HB", cp, cls)

    kern_matrix_data = bytearray()
    if sd.kern_matrix:
        kern_matrix_data = bytearray(struct.pack(f"<{len(sd.kern_matrix)}b", *sd.kern_matrix))

    ligature_data = bytearray()
    for packed_pair, lig_cp in sd.ligature_pairs:
        ligature_data += struct.pack("<II", packed_pair, lig_cp)

    bitmap_data = bytearray()
    for glyph, packed in sd.all_glyphs:
        bitmap_data += packed
    assert len(bitmap_data) == sd.total_bitmap_size

    return (intervals_data, glyphs_data, kern_left_data, kern_right_data,
            kern_matrix_data, ligature_data, bitmap_data)


def style_sections_total_size(sections):
    """Total byte size of all sections returned by pack_style_sections()."""
    return sum(len(s) for s in sections)


# --- File writers ---

def generate_cpfont_multistyle(style_fonts, size, intervals, output_path,
                               force_autohint=False, fallback_style_fonts=None,
                               no_hinting=False,
                               synth_specs=None, spacing_specs=None, line_height_px=None, line_height_scale=None,
                               drop_codepoints=None):
    """Generate a multi-style v4 .cpfont file.

    style_fonts: dict of {style_id: fontfile_path} e.g. {0: "Regular.ttf", 2: "Italic.ttf"}
    fallback_style_fonts: optional dict of {style_id: fallback_fontfile_path}
    synth_specs: optional dict of {style_id: synthetic_spec_dict} for styles
        synthesized from another style's font file (embolden/shear at build
        time, see docs/synthetic-font-styles.md)
    """
    MAGIC = b"CPFONT\x00\x00"
    HEADER_SIZE = 32
    STYLE_TOC_ENTRY_SIZE = 32
    flags = 1  # always 2-bit grayscale
    style_count = len(style_fonts)

    # Rasterize each style
    raster_data = {}  # style_id -> StyleRasterData
    fallback_style_fonts = fallback_style_fonts or {}
    synth_specs = synth_specs or {}
    spacing_specs = spacing_specs or {}
    for style_id in sorted(style_fonts.keys()):
        fontfile = style_fonts[style_id]
        fallback_fontfile = fallback_style_fonts.get(style_id)
        print(f"  Rasterizing style {style_id}...", file=sys.stderr)
        raster_data[style_id] = rasterize_font_style(
            fontfile, size, intervals, style_id=style_id,
            force_autohint=force_autohint,
            no_hinting=no_hinting,
            drop_codepoints=drop_codepoints,
            fallback_fontfile=fallback_fontfile,
            synthetic=synth_specs.get(style_id),
            spacing=spacing_specs.get(style_id),
            line_height_px=line_height_px,
            line_height_scale=line_height_scale)

    # Pack binary sections for each style
    packed_sections = {}  # style_id -> tuple of section bytearrays
    for style_id, sd in raster_data.items():
        packed_sections[style_id] = pack_style_sections(sd)

    # Calculate data offsets (after header + TOC)
    data_start = HEADER_SIZE + style_count * STYLE_TOC_ENTRY_SIZE
    current_offset = data_start

    style_offsets = {}  # style_id -> absolute file offset
    for style_id in sorted(packed_sections.keys()):
        style_offsets[style_id] = current_offset
        current_offset += style_sections_total_size(packed_sections[style_id])

    # Build global header
    # V4 header: magic(8) + version(2) + flags(2) + styleCount(1) + reserved(19) = 32
    header = struct.pack("<8sHHB19s", MAGIC, CPFONT_VERSION, flags, style_count, bytes(19))
    assert len(header) == HEADER_SIZE

    # Build style TOC entries
    # Each entry: styleId(1) + pad(3) + intervalCount(4) + glyphCount(4) +
    #   advanceY(1) + ascender(2) + descender(2) + kernL(2) + kernR(2) +
    #   kernLCls(1) + kernRCls(1) + ligCount(1) + dataOffset(4) + reserved(4) = 32
    STYLE_TOC_FORMAT = "<B3xIIBhhHHBBBI4x"
    assert struct.calcsize(STYLE_TOC_FORMAT) == STYLE_TOC_ENTRY_SIZE

    toc_data = bytearray()
    for style_id in sorted(raster_data.keys()):
        sd = raster_data[style_id]
        if sd.advanceY > 255:
            print(f"ERROR: advanceY ({sd.advanceY}) exceeds uint8 range for "
                  f"style {style_id} size {size}. This likely means the font "
                  f"size is too large for this format.",
                  file=sys.stderr)
            sys.exit(1)
        toc_data += struct.pack(STYLE_TOC_FORMAT,
                                style_id,
                                len(sd.intervals), len(sd.all_glyphs),
                                sd.advanceY, sd.ascender, sd.descender,
                                len(sd.kern_left_classes), len(sd.kern_right_classes),
                                sd.kern_left_class_count, sd.kern_right_class_count,
                                len(sd.ligature_pairs),
                                style_offsets[style_id])

    # Write output
    os.makedirs(os.path.dirname(output_path) if os.path.dirname(output_path) else ".", exist_ok=True)
    total_file_size = 0
    with open(output_path, "wb") as f:
        f.write(header)
        f.write(toc_data)
        for style_id in sorted(packed_sections.keys()):
            for section in packed_sections[style_id]:
                f.write(section)
        total_file_size = f.tell()

    # Print summary
    print(f"  Output: {output_path} (v4, {style_count} styles)", file=sys.stderr)
    print(f"    Header+TOC: {HEADER_SIZE + len(toc_data)} bytes", file=sys.stderr)
    for style_id in sorted(raster_data.keys()):
        sd = raster_data[style_id]
        secs = packed_sections[style_id]
        style_names = {0: "regular", 1: "bold", 2: "italic", 3: "bolditalic"}
        sname = style_names.get(style_id, str(style_id))
        ssize = style_sections_total_size(secs)
        print(f"    {sname}: {len(sd.all_glyphs)} glyphs, {len(sd.intervals)} intervals, "
              f"{ssize} bytes", file=sys.stderr)
    print(f"    Total: {total_file_size} bytes ({total_file_size / 1024 / 1024:.2f} MB)", file=sys.stderr)
    return total_file_size


def main():
    parser = argparse.ArgumentParser(
        description="Generate .cpfont files for SD card font loading.",
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog=f"Available interval presets: {', '.join(sorted(INTERVAL_PRESETS.keys()))}"
    )

    # Font file (positional, optional for multi-style mode)
    parser.add_argument("fontfile", nargs="?", default=None,
                        help="Path to the font file (single-style mode).")
    parser.add_argument("--intervals", dest="intervals",
                        help="Comma-separated interval presets (e.g., 'latin-ext,greek,cyrillic').")
    parser.add_argument("--size", type=int, dest="size",
                        help="Single font size to generate.")
    parser.add_argument("--sizes", dest="sizes",
                        help="Comma-separated sizes (e.g., '12,14,16,18').")
    parser.add_argument("--style", dest="style", default="regular",
                        choices=["regular", "bold", "italic", "bolditalic"],
                        help="Font style for single-style mode (default: regular).")
    parser.add_argument("--name", dest="name",
                        help="Font family name for output filenames (default: derived from font filename).")
    parser.add_argument("--force-autohint", dest="force_autohint", action="store_true",
                        help="Force FreeType auto-hinter instead of native font hinting.")
    parser.add_argument("--no-hinting", dest="no_hinting", action="store_true",
                        help="Load the primary face with FT_LOAD_NO_HINTING (no grid fitting; "
                             "fallback faces unchanged). Exclusive with --force-autohint.")
    parser.add_argument("-o", "--output", dest="output",
                        help="Output file path (for single-size mode).")
    parser.add_argument("--output-dir", dest="output_dir",
                        help="Output directory for multi-size mode.")
    parser.add_argument("--list-presets", action="store_true",
                        help="List available interval presets and exit.")

    # Multi-style mode: per-style font file arguments (generates v4 .cpfont)
    parser.add_argument("--regular", dest="font_regular",
                        help="Font file for regular style (enables multi-style v4 mode).")
    parser.add_argument("--bold", dest="font_bold",
                        help="Font file for bold style.")
    parser.add_argument("--italic", dest="font_italic",
                        help="Font file for italic style.")
    parser.add_argument("--bolditalic", dest="font_bolditalic",
                        help="Font file for bold-italic style.")
    parser.add_argument("--fallback-regular", dest="fallback_regular",
                        help="Fallback font file for regular style.")
    parser.add_argument("--fallback-bold", dest="fallback_bold",
                        help="Fallback font file for bold style.")
    parser.add_argument("--fallback-italic", dest="fallback_italic",
                        help="Fallback font file for italic style.")
    parser.add_argument("--fallback-bolditalic", dest="fallback_bolditalic",
                        help="Fallback font file for bold-italic style.")

    # Synthetic style specs: comma-separated key=value pairs, e.g.
    # "embolden_em=0.039,slant_deg=11". Keys: embolden_em, y_ratio, slant_deg.
    SYNTH_HELP = ("Synthesize this style from its font file at build time: "
                  "comma-separated key=value pairs "
                  "(embolden_em, y_ratio, slant_deg).")
    parser.add_argument("--synth-regular", dest="synth_regular", help=SYNTH_HELP)
    parser.add_argument("--synth-bold", dest="synth_bold", help=SYNTH_HELP)
    parser.add_argument("--synth-italic", dest="synth_italic", help=SYNTH_HELP)
    parser.add_argument("--synth-bolditalic", dest="synth_bolditalic", help=SYNTH_HELP)

    # Advance-only spacing: comma-separated key=value pairs, e.g.
    # "tracking_em=0.012,word_space_em=-0.04". Keys: tracking_em, word_space_em.
    SPACE_HELP = ("Advance-only spacing for this style: comma-separated "
                  "key=value pairs (tracking_em, word_space_em), em-relative. "
                  "Outlines are untouched.")
    parser.add_argument("--line-height-scale", dest="line_height_scale", type=float, default=None,
                        help="Multiply the face's own line advance. Use this for a size ramp; "
                             "--line-height pins one absolute value and only suits a single size.")
    parser.add_argument("--line-height", dest="line_height", type=int, default=None,
                        help="Override the line advance, in whole pixels, for every style. "
                             "Glyphs and advance widths are untouched.")
    parser.add_argument("--space-regular", dest="space_regular", help=SPACE_HELP)
    parser.add_argument("--space-bold", dest="space_bold", help=SPACE_HELP)
    parser.add_argument("--space-italic", dest="space_italic", help=SPACE_HELP)
    parser.add_argument("--space-bolditalic", dest="space_bolditalic", help=SPACE_HELP)
    parser.add_argument(
        "--drop-codepoints", dest="drop_codepoints", default="",
        help="Comma-separated codepoints (0x2E3B or 11835) to omit from COVERAGE "
             "entirely, primary and fallback alike. Needed when a glyph cannot be "
             "expressed: EpdGlyph's width/height are uint8, so anything over 255 px "
             "on either axis fails to pack, and which glyph offends depends on the "
             "rasterised size rather than on the family."
    )

    args = parser.parse_args()

    if args.list_presets:
        print("Available interval presets:")
        for name, ranges in sorted(INTERVAL_PRESETS.items()):
            total = sum(e - s + 1 for s, e in ranges)
            print(f"  {name:15s}  {len(ranges)} range(s), ~{total} codepoints")
        sys.exit(0)

    # Detect multi-style mode
    style_fonts = {}
    if args.font_regular:
        style_fonts[0] = args.font_regular
    if args.font_bold:
        style_fonts[1] = args.font_bold
    if args.font_italic:
        style_fonts[2] = args.font_italic
    if args.font_bolditalic:
        style_fonts[3] = args.font_bolditalic

    fallback_style_fonts = {}
    if args.fallback_regular:
        fallback_style_fonts[0] = args.fallback_regular
    if args.fallback_bold:
        fallback_style_fonts[1] = args.fallback_bold
    if args.fallback_italic:
        fallback_style_fonts[2] = args.fallback_italic
    if args.fallback_bolditalic:
        fallback_style_fonts[3] = args.fallback_bolditalic

    def parse_kv_spec(spec_str, style_label, allowed, flag):
        spec = {}
        for part in spec_str.split(","):
            part = part.strip()
            if not part:
                continue
            if "=" not in part:
                print(f"Error: --{flag}-{style_label}: expected key=value, got '{part}'",
                      file=sys.stderr)
                sys.exit(1)
            key, _, value = part.partition("=")
            key = key.strip()
            # `key@<size>` overrides `key` for that one point size. Added for
            # baseline_shift_em, where the defect being corrected is per-size:
            # a hinter snaps the baseline zone differently at different ppems,
            # so one em-relative number cannot serve every size. Any key may
            # take the form; the base name still has to be a known one.
            base_key, at, size_part = key.partition("@")
            if at:
                if base_key not in allowed:
                    print(f"Error: --{flag}-{style_label}: unknown key '{base_key}' "
                          f"in '{key}' (allowed: {', '.join(sorted(allowed))})",
                          file=sys.stderr)
                    sys.exit(1)
                try:
                    int(size_part)
                except ValueError:
                    print(f"Error: --{flag}-{style_label}: '{key}' — '{size_part}' "
                          f"is not a point size", file=sys.stderr)
                    sys.exit(1)
            elif key not in allowed:
                print(f"Error: --{flag}-{style_label}: unknown key '{key}' "
                      f"(allowed: {', '.join(sorted(allowed))})", file=sys.stderr)
                sys.exit(1)
            try:
                spec[key] = float(value)
            except ValueError:
                print(f"Error: --{flag}-{style_label}: '{key}' value '{value}' is not a number",
                      file=sys.stderr)
                sys.exit(1)
        return spec

    SYNTH_KEYS = {"embolden_em", "y_ratio", "slant_deg", "baseline_shift_em",
                  "double_strike_px", "double_strike_em",
                  "double_strike_dy", "double_strike_jitter_px",
                  "double_strike_ink_jitter", "double_strike_ink_min",
                  "double_strike_seed", "underline_connect",
                  "underline_overlap_px", "underline_min_cov"}
    SPACE_KEYS = {"tracking_em", "word_space_em"}
    synth_specs = {}
    spacing_specs = {}
    for style_id, style_label, synth_str, space_str in (
            (0, "regular", args.synth_regular, args.space_regular),
            (1, "bold", args.synth_bold, args.space_bold),
            (2, "italic", args.synth_italic, args.space_italic),
            (3, "bolditalic", args.synth_bolditalic, args.space_bolditalic)):
        if synth_str:
            synth_specs[style_id] = parse_kv_spec(synth_str, style_label, SYNTH_KEYS, "synth")
        if space_str:
            spacing_specs[style_id] = parse_kv_spec(space_str, style_label, SPACE_KEYS, "space")

    is_multistyle = len(style_fonts) > 0
    fontfile = args.fontfile

    # Require --intervals
    if not args.intervals:
        print("Error: --intervals is required (e.g., --intervals latin-ext,greek,cyrillic)", file=sys.stderr)
        print(f"Available presets: {', '.join(sorted(INTERVAL_PRESETS.keys()))}", file=sys.stderr)
        sys.exit(1)

    drop_codepoints = {int(c, 0) for c in (args.drop_codepoints or "").split(",") if c.strip()}
    if drop_codepoints:
        print(f"  Dropping {len(drop_codepoints)} codepoint(s) from coverage: "
              + ", ".join(f"U+{c:04X}" for c in sorted(drop_codepoints)), file=sys.stderr)

    intervals = resolve_intervals(args.intervals)

    # Determine sizes
    if args.sizes:
        sizes = [int(s.strip()) for s in args.sizes.split(",")]
    elif args.size:
        sizes = [args.size]
    else:
        print("Error: --size or --sizes is required", file=sys.stderr)
        sys.exit(1)

    # Validate early: single-style mode requires a font file
    if not is_multistyle and not fontfile:
        print("Error: fontfile is required in single-style mode", file=sys.stderr)
        sys.exit(1)

    # Determine font name
    if args.name:
        font_name = args.name
    elif is_multistyle:
        # Derive from the regular font file
        ref_file = style_fonts[min(style_fonts.keys())]
        base = os.path.splitext(os.path.basename(ref_file))[0]
        for suffix in ["-Regular", "-Bold", "-Italic", "-BoldItalic",
                       "-regular", "-bold", "-italic", "-bolditalic"]:
            if base.endswith(suffix):
                base = base[:-len(suffix)]
                break
        font_name = base
    else:
        base = os.path.splitext(os.path.basename(fontfile))[0]
        for suffix in ["-Regular", "-Bold", "-Italic", "-BoldItalic",
                       "-regular", "-bold", "-italic", "-bolditalic"]:
            if base.endswith(suffix):
                base = base[:-len(suffix)]
                break
        font_name = base

    if not is_multistyle:
        # Single font file provided: wrap as a single-style v4 font
        style_map = {"regular": 0, "bold": 1, "italic": 2, "bolditalic": 3}
        style_fonts[style_map[args.style]] = fontfile

    # Always generate v4 format
    if args.output and len(sizes) != 1:
        print("Error: --output can only be used with a single size", file=sys.stderr)
        sys.exit(1)
    output_dir = args.output_dir if args.output_dir else f"{font_name}/"
    total_size = 0
    for sz in sizes:
        if args.output and len(sizes) == 1:
            output_path = args.output
        else:
            filename = f"{font_name}_{sz}.cpfont"
            output_path = os.path.join(output_dir, filename)
        print(f"Generating {output_path} (size {sz}, {len(style_fonts)} style(s), v4)...", file=sys.stderr)
        total_size += generate_cpfont_multistyle(
            style_fonts, sz, intervals, output_path,
            force_autohint=args.force_autohint,
            no_hinting=args.no_hinting,
            fallback_style_fonts=fallback_style_fonts,
            synth_specs=synth_specs,
            spacing_specs=spacing_specs,
            line_height_px=args.line_height,
            line_height_scale=args.line_height_scale,
            drop_codepoints=drop_codepoints)
    print(f"\nTotal: {len(sizes)} files, {total_size / 1024 / 1024:.2f} MB", file=sys.stderr)


if __name__ == "__main__":
    main()
