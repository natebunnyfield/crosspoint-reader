#!/usr/bin/env bash
# Build the font-table pixel gate against one tree. docs/font-tables-2026-12-04.md.
#
#   build.sh TREE OUT_BIN [orig|packed] [SCALE]
#
# TREE    a checkout (or `git archive` of one) holding lib/ src/ tools/calendar_preview/
# orig    compile the committed headers in TREE/lib/EpdFont/builtinFonts
# packed  run TREE's share_builtin_tables.py and compile what it writes
# SCALE   CROSSPOINT_RENDER_SCALE (1, 2 or 3); default 1
#
# The gate source and the face list come from THIS directory, so the baseline
# and the port run the identical walk. GATE_NEW_API is defined when TREE has
# EpdFontData::glyphAt (the ported lookup API).
set -euo pipefail
TREE="$(cd "$1" && pwd)"
OUT="$2"
MODE="${3:-orig}"
SCALE="${4:-1}"
HERE="$(cd "$(dirname "$0")" && pwd)"
SDK="${GATE_SDK:-$TREE/freeink-sdk}"
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT

# One FACE per #include in all.h, tiers included (no #if guards: the gate draws
# every face directly).
python3 - "$TREE/lib/EpdFont/builtinFonts/all.h" "$WORK/faces.inc" <<'EOF'
import re, sys
names = re.findall(r"^#include <builtinFonts/(\w+)\.h>$", open(sys.argv[1]).read(), re.M)
with open(sys.argv[2], "w") as f:
    for n in names:
        f.write(f"FACE({n})\n")
EOF

if [[ "$MODE" == "packed" ]]; then
  python3 "$TREE/lib/EpdFont/scripts/share_builtin_tables.py" "$TREE/lib/EpdFont/builtinFonts" "$WORK/gen" >/dev/null
  {
    echo '#include "BuiltinFontTables.generated.h"'
    sed 's/FACE(\(.*\))/#include "\1.h"/' "$WORK/faces.inc"
  } > "$WORK/includes.inc"
  FONT_INC=(-I"$WORK/gen")
else
  sed 's/FACE(\(.*\))/#include <builtinFonts\/\1.h>/' "$WORK/faces.inc" > "$WORK/includes.inc"
  FONT_INC=()
fi
cat > "$WORK/faces.cpp" <<'EOF'
#include <EpdFontData.h>
#include "includes.inc"
struct GateFace { const char* name; const EpdFontData* data; };
extern const GateFace kGateFaces[] = {
#define FACE(n) {#n, &n},
#include "faces.inc"
#undef FACE
};
extern const int kGateFaceCount = sizeof(kGateFaces) / sizeof(kGateFaces[0]);
EOF

API=()
grep -q "glyphAt" "$TREE/lib/EpdFont/EpdFontData.h" && API=(-DGATE_NEW_API)

CP="$TREE/tools/calendar_preview"
INC=(-I"$CP" -I"$TREE/src" -I"$TREE/lib/GfxRenderer" -I"$TREE/lib/EpdFont" -I"$TREE/lib/Utf8"
     -I"$TREE/lib/MiniBidi" -I"$TREE/lib/Memory" -I"$TREE/lib/InflateReader" -I"$TREE/lib/uzlib/src"
     -I"$SDK/libs/ui/FreeInkUI/include")
gcc -c -O1 -I"$TREE/lib/uzlib/src" -I"$SDK/libs/ui/FreeInkUI/include" "$TREE/lib/uzlib/src/tinflate.c" -o "$WORK/tinflate.o"
gcc -c -O1 -I"$TREE/lib/MiniBidi" "$TREE/lib/MiniBidi/minibidi.c" -o "$WORK/minibidi.o"
gcc -c -O1 "$CP/uzlib_checksums.c" -o "$WORK/uzlib_checksums.o"
g++ -std=gnu++2a -O1 -c -I"$WORK" ${FONT_INC[@]+"${FONT_INC[@]}"} -I"$TREE/lib/EpdFont" "$WORK/faces.cpp" -o "$WORK/faces.o"
g++ -std=gnu++2a -O1 -DCROSSPOINT_RENDER_SCALE="$SCALE" ${API[@]+"${API[@]}"} -include Arduino.h -o "$OUT" \
  "$HERE/gate.cpp" "$WORK/faces.o" \
  "$TREE/lib/GfxRenderer/GfxRenderer.cpp" "$TREE/lib/GfxRenderer/Bitmap.cpp" \
  "$TREE/lib/GfxRenderer/BitmapHelpers.cpp" "$TREE/lib/GfxRenderer/FontCacheManager.cpp" \
  "$TREE/lib/EpdFont/EpdFont.cpp" "$TREE/lib/EpdFont/EpdFontFamily.cpp" "$TREE/lib/EpdFont/LigatureControl.cpp" \
  "$TREE/lib/EpdFont/FontDecompressor.cpp" "$TREE/lib/EpdFont/SdCardFont.cpp" \
  "$TREE/lib/Utf8/Utf8.cpp" "$TREE/lib/MiniBidi/BidiUtils.cpp" "$TREE/lib/Memory/BuildScratch.cpp" \
  "$TREE"/lib/InflateReader/*.cpp "$WORK/tinflate.o" "$WORK/minibidi.o" "$WORK/uzlib_checksums.o" \
  "$CP/sd_font_stub.cpp" "${INC[@]}"
echo "built $OUT ($MODE, scale $SCALE${API:+, new API})"
