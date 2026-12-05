#!/usr/bin/env bash
# Screen-level half of the font-table gate: Home, Settings and a reader page in
# the desktop simulator, each from a fresh copy of an SD template, grain seed
# pinned. Run once per binary, then compare the BMPs with sim_diff.py.
#
#   sim_screens.sh SIM_BINARY SD_TEMPLATE OUT_DIR
#
# SD_TEMPLATE holds books/<one>.epub and .crosspoint/recent.json naming it. No fonts/ directory: the reader falls
# back to the built-in reader face, which is the point.
set -euo pipefail
BIN="$1"
TEMPLATE="$2"
OUT="$3"
mkdir -p "$OUT"
run() {  # name, input script, screenshot schedule
  local sd
  sd="$(mktemp -d)"
  cp -R "$TEMPLATE/." "$sd/"
  CROSSPOINT_SIM_SD="$sd" CROSSPOINT_SIM_GRAIN_SEED=7 CROSSPOINT_SIM_DEVICE_PIXELS=1 \
    CROSSPOINT_SIM_INPUT_SCRIPT="$2" CROSSPOINT_SIM_SCREENSHOTS="$3" \
    "$BIN" > "$OUT/$1.log" 2>&1 || true
  rm -rf "$sd"
}
# The template boots straight into its book (recent.json), so: reader page,
# BACK to Home, then three DOWNs and ENTER to Settings.
run screens "6500:BACK:250;9000:DOWN:250;9500:DOWN:250;10000:DOWN:250;10500:ENTER:250;14000:QUIT"   "6000:$OUT/reader.bmp;8500:$OUT/home.bmp;13500:$OUT/settings.bmp"
ls -l "$OUT"/*.bmp
