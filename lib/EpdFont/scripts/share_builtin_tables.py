"""Share immutable built-in font tables and compact their glyph records.

Ported from upstream 7e1476442. Runs as a PlatformIO pre-script ([base] and
[env:simulator]) and rewrites nothing in the repo: it reads the committed
headers named by lib/EpdFont/builtinFonts/all.h and writes a packed copy of
each, plus BuiltinFontTables.generated.h and BuiltinFontsShared.generated.h,
into .pio/builtin_fonts/<env>. main.cpp includes the packed aggregate when
CROSSPOINT_PACKED_BUILTIN_FONTS is defined.

Two transforms, both exact:
  * a table whose element type and whole initializer match another face's is
    emitted once and referenced by both;
  * a face whose every glyph record fits EpdBuiltinGlyph (and whose dataLength
    is the packed size EpdFontData::glyphAt computes) gets the 8-byte records.
    A face with one glyph that does not fit keeps its EpdGlyph table.

The fork's licensed editor faces (PragmataPro, Nitti) are not in all.h and are
included by main.cpp straight from builtinFonts/, unpacked. The iOS build
(simulator repo CMake) does not run this script and compiles the unpacked
headers, which is the same code path with builtinGlyphs == nullptr.

Standalone, for the pixel gate (tools/font_tables_gate):
    python3 share_builtin_tables.py lib/EpdFont/builtinFonts OUT_DIR
"""

import argparse
import hashlib
from pathlib import Path
import re
import tempfile

# Match fontconvert.py's static arrays, not arbitrary C++ objects. Keep the
# declared element type and the entire normalized initializer in the key.
TABLE = re.compile(
    r"^static const (EpdUnicodeInterval|EpdLigaturePair|(?:u?int(?:8|16)_t)) "
    r"(\w+(?:Intervals|Kern(?:Left|Right)(?:Codepoints|ClassIds)|"
    r"KernRowOffsets|KernSparse(?:Cols|Values)|LigaturePairs))"
    r"\[\] = \{\n(.*?)^\};",
    re.MULTILINE | re.DOTALL,
)
FACE_INCLUDE = re.compile(r"^#include <builtinFonts/(\w+\.h)>$", re.MULTILINE)
COMMENT = re.compile(r"//[^\n]*|/\*.*?\*/", re.DOTALL)


GLYPHS = re.compile(r"^static const EpdGlyph (\w+Glyphs)\[\] = \{\n(.*?)^\};", re.M | re.S)
GLYPH_ROW = re.compile(r"\s*\{\s*(-?\d+(?:,\s*-?\d+){6})\s*\},\s*(?://[^\n]*)?")
DESCRIPTOR = re.compile(r"^(static (?:constexpr|const) EpdFontData \w+ = )\{\n(.*?)^\};", re.M | re.S)


def compact_glyphs(name, face):
    glyphs = GLYPHS.search(face)
    if not glyphs:
        return face
    descriptor = DESCRIPTOR.search(face)
    fields = [field.strip() for field in COMMENT.sub("", descriptor[2]).split(",")] if descriptor else []
    if len(fields) < 8 or fields[1] != glyphs[1] or fields[7] not in ("true", "false"):
        raise ValueError(f"{name}: unrecognized built-in font descriptor")
    per_byte = 4 if fields[7] == "true" else 8
    rows = []
    for line in glyphs[2].splitlines():
        match = GLYPH_ROW.fullmatch(line)
        if not match:
            raise ValueError(f"{name}: invalid glyph record: {line}")
        w, h, advance, left, top, length, offset = map(int, match[1].split(","))
        if not (0 <= w <= 255 and 0 <= h <= 255 and 0 <= advance <= 65535
                and -128 <= left <= 127 and -128 <= top <= 127 and 0 <= offset <= 65535
                and length == (w * h + per_byte - 1) // per_byte):
            # Future larger faces can still use the original full-width representation.
            return face
        rows.append(f"    {{ {w}, {h}, {advance}, {left}, {top}, {offset} }},")
    compact = f"static const EpdBuiltinGlyph {glyphs[1]}[] = {{\n" + "\n".join(rows) + "\n};"
    fields_text = descriptor[2].replace(glyphs[1] + ",", "nullptr,", 1)
    wrapped = f"{descriptor[1]}withBuiltinGlyphs({{\n{fields_text}}}, {glyphs[1]});"
    return face.replace(glyphs[0], compact).replace(descriptor[0], wrapped)


def write_changed(path, text):
    if not path.exists() or path.read_text(encoding="utf-8") != text:
        with tempfile.NamedTemporaryFile(
            mode="w", encoding="utf-8", dir=path.parent, delete=False
        ) as output:
            temp_path = Path(output.name)
            try:
                output.write(text)
                output.close()
                temp_path.replace(path)
            finally:
                temp_path.unlink(missing_ok=True)


def generate(source, output):
    """Generate a profile-local aggregate and return the number of shared tables."""
    manifest = (source / "all.h").read_text(encoding="utf-8")
    names = FACE_INCLUDE.findall(manifest)
    if not names:
        raise ValueError("no built-in font faces in all.h")
    faces = {name: (source / name).read_text(encoding="utf-8") for name in names}
    tables = {}
    keys = {}

    for name, face in faces.items():
        for match in TABLE.finditer(face):
            element_type, symbol, initializer = match.groups()
            normalized = re.sub(r"\s+", "", COMMENT.sub("", initializer))
            key = element_type, normalized
            keys[name, symbol] = key
            count, _ = tables.get(key, (0, initializer))
            tables[key] = count + 1, initializer

    shared = {}
    declarations = []
    for key, (count, initializer) in sorted(tables.items()):
        if count < 2:
            continue
        element_type, normalized = key
        digest = hashlib.sha256(f"{element_type}:{normalized}".encode()).hexdigest()
        symbol = f"table_{digest[:24]}"
        shared[key] = symbol
        declarations.append(f"static const {element_type} {symbol}[] = {{\n{initializer}}};\n")

    output.mkdir(parents=True, exist_ok=True)
    write_changed(
        output / "BuiltinFontTables.generated.h",
        "#pragma once\n#include <EpdFontData.h>\n\n"
        "namespace builtin_font_tables {\n\n"
        + "\n".join(declarations)
        + "\n}  // namespace builtin_font_tables\n",
    )
    for name, face in faces.items():
        def replace(match):
            symbol = match[2]
            shared_symbol = shared.get(keys[name, symbol])
            if shared_symbol is None:
                return match[0]
            return f"static constexpr auto& {symbol} = builtin_font_tables::{shared_symbol};"

        write_changed(output / name, compact_glyphs(name, TABLE.sub(replace, face)))

    manifest = FACE_INCLUDE.sub(r'#include "\1"', manifest)
    write_changed(
        output / "BuiltinFontsShared.generated.h",
        '#pragma once\n#include "BuiltinFontTables.generated.h"\n'
        + manifest.removeprefix("#pragma once\n"),
    )
    return len(shared)


try:
    Import("env")  # PlatformIO/SCons
except NameError:
    if __name__ == "__main__":
        parser = argparse.ArgumentParser(description=__doc__)
        parser.add_argument("source", type=Path)
        parser.add_argument("output", type=Path)
        args = parser.parse_args()
        print(f"Shared {generate(args.source, args.output)} built-in font tables")
else:
    source = Path(env.subst("$PROJECT_DIR")) / "lib/EpdFont/builtinFonts"
    # NOT $BUILD_DIR, as upstream has it. On 2026-12-04 the first
    # `pio run -e simulator` after a platformio.ini edit failed on a missing
    # BuiltinFontsShared.generated.h with the define set, and the second run
    # passed. The cause is NOT established: PlatformIO's checksum clean runs
    # before any pre-script (platformio/run/cli.py, clean_build_dir), so it is
    # not that. Outside $BUILD_DIR, every env built first time after a later
    # ini edit. docs/font-tables-2026-12-04.md.
    output = Path(env.subst("$PROJECT_WORKSPACE_DIR")) / "builtin_fonts" / env.subst("$PIOENV")
    generate(source, output)
    env.Append(CPPPATH=[str(output)], CPPDEFINES=["CROSSPOINT_PACKED_BUILTIN_FONTS"])
