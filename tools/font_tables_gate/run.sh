#!/usr/bin/env bash
# The whole gate: baseline (BASE rev, committed headers) vs this tree (packed
# headers), at render scales 1, 2 and 3, plus a Now-vs-Now control.
#
#   tools/font_tables_gate/run.sh [BASE_REV]     (default fce17c064)
#
# Exit status 0 only when every report pair is byte-identical.
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../.." && pwd)"
BASE="${1:-fce17c064}"
OUT="${GATE_OUT:-$(mktemp -d)}"
mkdir -p "$OUT/base"
git -C "$ROOT" archive "$BASE" lib src tools/calendar_preview | tar -x -C "$OUT/base"
export GATE_SDK="$ROOT/freeink-sdk"  # submodule; not in the archive
status=0
for S in 1 2 3; do
  "$HERE/build.sh" "$OUT/base" "$OUT/base$S" orig "$S"
  "$HERE/build.sh" "$ROOT" "$OUT/port$S" packed "$S"
  "$OUT/base$S" "$OUT/base$S.txt" >/dev/null
  "$OUT/base$S" "$OUT/base$S.again.txt"
  "$OUT/port$S" "$OUT/port$S.txt"
  cmp "$OUT/base$S.txt" "$OUT/base$S.again.txt" && echo "scale $S: now-vs-now identical" || status=1
  if cmp "$OUT/base$S.txt" "$OUT/port$S.txt"; then
    echo "scale $S: base-vs-port identical ($(wc -l < "$OUT/port$S.txt") lines)"
  else
    echo "scale $S: DIFFERS -- $(diff "$OUT/base$S.txt" "$OUT/port$S.txt" | grep -c '^>') lines"
    status=1
  fi
done
echo "reports in $OUT"
exit $status
