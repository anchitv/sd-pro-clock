#!/usr/bin/env bash
# Check that the committed generated files match their generators:
#
#   tools/check_generated.sh
#
#   components/sd_pro_clock/web_page.h        tools/gen_web_page.py web/index.html
#   components/sd_pro_clock/icons_data.h      tools/gen_icons.py (previews/weather-icons.html)
#   components/sd_pro_clock/sky_tables.h      tools/gen_sky_tables.js (previews/src/sky/engine.js)
#   components/sd_pro_repartition/new_ptable.h  tools/ptable_to_header.py, fed the partition
#                             table ESP-IDF's gen_esp32part.py builds from partitions.csv
#   tests/fixtures/geekdisp/c422.jpg  tools/enc422.py <out> 240 232
#
# Every generator writes into a temporary directory (gen_icons.py and
# gen_sky_tables.js only write next to themselves, so they run in a temporary
# copy of their inputs); nothing in the tree is touched. Exits non-zero when a
# file differs or a generator fails. To regenerate a file, run its generator
# as shown in its header comment.
#
# Environment: IDF = ESP-IDF dir for gen_esp32part.py (default: the newest
# under ~/.cache/esphome/idf/frameworks).
set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT" || exit 1
TMP="$(mktemp -d "${TMPDIR:-/tmp}/sdclock-gen.XXXXXX")" || exit 1
trap 'rm -rf "$TMP"' EXIT
export PYTHONDONTWRITEBYTECODE=1

FAIL=0
declare -a SUMMARY=()

compare() {  # label committed generated
  if [ ! -f "$3" ]; then
    SUMMARY+=("FAIL  $1: generator produced no output")
    FAIL=1
  elif cmp -s "$2" "$3"; then
    SUMMARY+=("OK    $1")
  else
    echo "== $1 differs from its generator (diff committed generated, first 20 lines):"
    diff -a "$2" "$3" | head -n 20
    SUMMARY+=("DIFF  $1 (stale or hand-edited; regenerate it)")
    FAIL=1
  fi
}
gen_failed() {
  SUMMARY+=("FAIL  $1: generator failed (see above)")
  FAIL=1
}

# components/sd_pro_clock/web_page.h
C=components/sd_pro_clock
echo "== gen_web_page.py"
if python3 -B tools/gen_web_page.py web/index.html "$TMP/web_page.h"; then
  compare $C/web_page.h $C/web_page.h "$TMP/web_page.h"
else
  gen_failed $C/web_page.h
fi

# icons_data.h and sky_tables.h: generators write to <their root>/$C/..., so
# give them a root of their own with just their inputs
G="$TMP/root"
mkdir -p "$G/tools" "$G/previews" "$G/$C"
cp tools/gen_icons.py tools/gen_sky_tables.js "$G/tools/"
cp previews/weather-icons.html "$G/previews/"
cp -R previews/src "$G/previews/"

echo "== gen_icons.py"
if python3 -B "$G/tools/gen_icons.py" > "$TMP/gen_icons.log" 2>&1; then
  compare $C/icons_data.h $C/icons_data.h "$G/$C/icons_data.h"
else
  cat "$TMP/gen_icons.log"
  gen_failed $C/icons_data.h
fi

echo "== gen_sky_tables.js"
if command -v node >/dev/null 2>&1; then
  if TMPDIR="$TMP" node "$G/tools/gen_sky_tables.js"; then
    compare $C/sky_tables.h $C/sky_tables.h "$G/$C/sky_tables.h"
  else
    gen_failed $C/sky_tables.h
  fi
else
  SUMMARY+=("FAIL  $C/sky_tables.h: node not found")
  FAIL=1
fi

# components/sd_pro_repartition/new_ptable.h
R=components/sd_pro_repartition
echo "== ptable_to_header.py"
if [ -z "${IDF:-}" ]; then
  IDF="$(ls -d "$HOME"/.cache/esphome/idf/frameworks/* 2>/dev/null | sort -V | tail -n 1)"
fi
GEN_PART="${IDF:-}/components/partition_table/gen_esp32part.py"
if [ ! -f "$GEN_PART" ]; then
  SUMMARY+=("FAIL  $R/new_ptable.h: gen_esp32part.py not found (set IDF=<esp-idf dir>)")
  FAIL=1
elif python3 -B "$GEN_PART" --quiet --flash-size 4MB partitions.csv "$TMP/partition-table.bin" \
    && python3 -B tools/ptable_to_header.py "$TMP/partition-table.bin" "$TMP/new_ptable.h"; then
  compare $R/new_ptable.h $R/new_ptable.h "$TMP/new_ptable.h"
else
  gen_failed $R/new_ptable.h
fi

# tests/fixtures/geekdisp/c422.jpg (the other fixtures come from ffmpeg: not checked)
echo "== enc422.py"
if python3 -B tools/enc422.py "$TMP/c422.jpg" 240 232; then
  compare tests/fixtures/geekdisp/c422.jpg tests/fixtures/geekdisp/c422.jpg "$TMP/c422.jpg"
else
  gen_failed tests/fixtures/geekdisp/c422.jpg
fi

echo
echo "== Summary"
for s in "${SUMMARY[@]}"; do echo "  $s"; done
if [ "$FAIL" -ne 0 ]; then
  echo "GENERATED FILES ARE NOT UP TO DATE"
  exit 1
fi
echo "ALL GENERATED FILES UP TO DATE"
