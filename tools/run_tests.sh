#!/usr/bin/env bash
# Run every project test, from the project root (wherever it is called from):
#
#   tools/run_tests.sh
#
#  * Python: pytest over tests/ (also collects the unittest-style files), via
#    `uv run --with pytest`.
#  * C++: every tests/test_*.cpp, built and run as a host program with the first
#    compiler found among g++, clang++ and `zig c++` (zig from PATH, from $ZIG, or
#    uv's cached ziglang package), -std=gnu++20 -Wall -Wextra, UBSan where the
#    build supports it. Build outputs go to a temporary directory outside the tree.
#
# Per-file build options come from marker lines in the test file's comments (a
# new test needs no edit here), or from the table below for files without them:
#   RUN_TESTS_FLAGS: <extra flags>      (paths relative to the project root;
#                                        -l... go after the sources)
#   RUN_TESTS_C_SOURCES: <files>        compiled as C (gcc/clang/zig cc), linked in
#   RUN_TESTS_32BIT: only               32-bit build only (pointer/long size checks)
#   RUN_TESTS_32BIT: also               also a 32-bit build (when zig is available)
#   RUN_TESTS_CONSTEXPR: yes            raise the compile-time evaluation limit
# Text in parentheses after a value is a comment. -I. is always passed. Tests
# run with the project root as the working directory.
#
# Exits non-zero when any suite fails; prints a summary.
set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT" || exit 1

# file name -> markers (same syntax as the in-file markers, one per line)
table_entry() {
  case "$1" in
    test_webui_logic.cpp) printf '%s\n' "RUN_TESTS_FLAGS: -Icomponents/sd_pro_clock" "RUN_TESTS_32BIT: also" ;;
    test_geo_logic.cpp) printf '%s\n' "RUN_TESTS_FLAGS: -Icomponents/sd_pro_clock" ;;
    test_repartition_logic.cpp) printf '%s\n' "RUN_TESTS_FLAGS: -Icomponents/sd_pro_repartition -Werror" ;;
    test_clockface_logic.cpp)
      printf '%s\n' "RUN_TESTS_FLAGS: -Icomponents/sd_pro_clock -Itools/bench/src/stub" "RUN_TESTS_32BIT: only" \
        "RUN_TESTS_CONSTEXPR: yes" ;;
    test_geekdisp.cpp) printf '%s\n' "RUN_TESTS_32BIT: also" ;;  # flags + C sources: in the file
  esac
}

TMP="$(mktemp -d "${TMPDIR:-/tmp}/sdclock-tests.XXXXXX")" || exit 1
trap 'rm -rf "$TMP"' EXIT

declare -a SUMMARY=()
FAIL=0
note() { SUMMARY+=("$1"); }

# ---------------------------------------------------------------- compilers
ZIGBIN="${ZIG:-}"
if [ -z "$ZIGBIN" ]; then
  ZIGBIN="$(command -v zig 2>/dev/null || true)"
fi
if [ -z "$ZIGBIN" ]; then
  ZIGBIN="$(ls -d "$HOME"/.cache/uv/archive-v0/*/ziglang/zig 2>/dev/null | head -n 1 || true)"
fi
[ -n "$ZIGBIN" ] && [ ! -x "$ZIGBIN" ] && ZIGBIN=""

CXX_KIND=""
declare -a CXX=() CC=()
if command -v g++ >/dev/null 2>&1; then
  CXX=(g++); CC=(gcc); CXX_KIND=gcc
elif command -v clang++ >/dev/null 2>&1; then
  CXX=(clang++); CC=(clang); CXX_KIND=clang
elif [ -n "$ZIGBIN" ]; then
  CXX=("$ZIGBIN" c++); CC=("$ZIGBIN" cc); CXX_KIND=zig
fi

# UBSan where the native build supports it (probe once)
SAN=()
if [ -n "$CXX_KIND" ]; then
  printf 'int main(int c, char **) { return c - 1; }\n' > "$TMP/probe.cpp"
  if "${CXX[@]}" -fsanitize=undefined "$TMP/probe.cpp" -o "$TMP/probe" >/dev/null 2>&1 && "$TMP/probe"; then
    SAN=(-fsanitize=undefined)
    # g++'s null sanitizers stop it folding `&obj == nullptr` in static_asserts
    [ "$CXX_KIND" = gcc ] && SAN+=("-fno-sanitize=null,nonnull-attribute,returns-nonnull-attribute")
  fi
fi

# 32-bit build command: zig's x86-linux-musl target when zig exists, else the
# native compiler with -m32
m32_cmd() {
  if [ -n "$ZIGBIN" ]; then
    M32=("$ZIGBIN" c++ -target x86-linux-musl -static); M32CC=("$ZIGBIN" cc -target x86-linux-musl); M32_KIND=zig
  else
    M32=("${CXX[@]}" -m32); M32CC=("${CC[@]}" -m32); M32_KIND=$CXX_KIND
  fi
}

constexpr_flag() {
  case "$1" in
    gcc) echo "-fconstexpr-ops-limit=4294967296" ;;
    *) echo "-fconstexpr-steps=100000000" ;;
  esac
}

# ---------------------------------------------------------------- Python
echo "== Python tests (pytest)"
UVBIN="$(command -v uv 2>/dev/null || echo "$HOME/.local/bin/uv")"
if [ -x "$UVBIN" ]; then
  PYOUT="$TMP/pytest.log"
  PYTHONDONTWRITEBYTECODE=1 "$UVBIN" run -q --with pytest pytest -p no:cacheprovider tests -q 2>&1 | tee "$PYOUT"
  rc=${PIPESTATUS[0]}
  line="$(grep -E '[0-9]+ (passed|failed|error)' "$PYOUT" | tail -n 1)"
  if [ "$rc" -eq 0 ]; then note "PASS  python (pytest): ${line:-ok}"; else note "FAIL  python (pytest): ${line:-exit $rc}"; FAIL=1; fi
else
  note "FAIL  python: uv not found (install uv or put it on PATH)"
  FAIL=1
fi

# ---------------------------------------------------------------- C++
# run_cpp name label  (uses: cmd, ccmd, cflags, csrcs, libs; flags in "$@")
run_cpp() {
  local name="$1" label="$2"
  shift 2
  local exe="$TMP/${name%.cpp}-$label"
  echo "== $name [$label: ${cmd[*]}]"
  local -a objs=()
  local c o
  for c in "${csrcs[@]}"; do
    o="$exe-$(basename "${c%.c}").o"
    if ! "${ccmd[@]}" -c -O1 "$c" -o "$o" > "$o.log" 2>&1; then
      cat "$o.log"
      note "FAIL  $name [$label]: building $c failed"
      FAIL=1
      return
    fi
    objs+=("$o")
  done
  if ! "${cmd[@]}" -std=gnu++20 -Wall -Wextra "$@" "tests/$name" "${objs[@]}" "${libs[@]}" -o "$exe" \
      > "$exe.build.log" 2>&1; then
    cat "$exe.build.log"
    note "FAIL  $name [$label]: build failed"
    FAIL=1
    return
  fi
  [ -s "$exe.build.log" ] && cat "$exe.build.log"
  local out rc
  out="$("$exe" 2>&1)"
  rc=$?
  echo "$out"
  local line
  line="$(printf '%s\n' "$out" | grep -iE 'checks? passed|passed|failed' | tail -n 1)"
  if [ "$rc" -eq 0 ]; then note "PASS  $name [$label]: ${line:-ok}"; else note "FAIL  $name [$label]: ${line:-exit $rc}"; FAIL=1; fi
}

shopt -s nullglob
CPP_TESTS=(tests/test_*.cpp)
if [ ${#CPP_TESTS[@]} -gt 0 ] && [ -z "$CXX_KIND" ]; then
  note "FAIL  C++: no compiler (g++, clang++ or zig) found; set ZIG=<path to zig>"
  FAIL=1
  CPP_TESTS=()
fi
for path in "${CPP_TESTS[@]}"; do
  name="$(basename "$path")"
  # markers: "KEY: value" from the table and from the file's // comment lines
  markers="$(table_entry "$name"; sed -n 's|^[[:space:]]*//.*\(RUN_TESTS_[A-Z0-9_]*:.*\)$|\1|p' "$path")"
  extra=(-I.) libs=() csrcs=() bits=native cexpr=0
  while IFS= read -r m; do
    [ -n "$m" ] || continue
    key="${m%%:*}"
    val="${m#*:}"
    val="${val%%(*}"  # drop a parenthesised comment
    read -r -a words <<< "$val"
    case "$key" in
      RUN_TESTS_FLAGS)
        for w in "${words[@]}"; do
          case "$w" in -l*) libs+=("$w") ;; *) extra+=("$w") ;; esac
        done ;;
      RUN_TESTS_C_SOURCES) csrcs+=("${words[@]}") ;;
      RUN_TESTS_32BIT) bits="${words[0]:-}" ;;
      RUN_TESTS_CONSTEXPR) cexpr=1 ;;
      *) echo "run_tests: $name: unknown marker '$key'" >&2 ;;
    esac
  done <<< "$markers"
  case "$bits" in native | only | also) ;; *) echo "run_tests: $name: RUN_TESTS_32BIT: '$bits'?" >&2; bits=native ;; esac
  if [ "$bits" != only ]; then
    cmd=("${CXX[@]}") ccmd=("${CC[@]}")
    flags=("${extra[@]}" "${SAN[@]}")
    [ "$cexpr" -eq 1 ] && flags+=("$(constexpr_flag "$CXX_KIND")")
    run_cpp "$name" native "${flags[@]}"
  fi
  if [ "$bits" = only ] || { [ "$bits" = also ] && [ -n "$ZIGBIN" ]; }; then
    m32_cmd
    cmd=("${M32[@]}") ccmd=("${M32CC[@]}")
    flags=("${extra[@]}")
    [ "$cexpr" -eq 1 ] && flags+=("$(constexpr_flag "$M32_KIND")")
    run_cpp "$name" 32bit "${flags[@]}"
  fi
done

# ---------------------------------------------------------------- summary
echo
echo "== Summary (C++ compiler: ${CXX[*]:-none}${SAN:+, UBSan on native builds})"
for s in "${SUMMARY[@]}"; do echo "  $s"; done
if [ "$FAIL" -ne 0 ]; then
  echo "SOME TESTS FAILED"
  exit 1
fi
echo "ALL TESTS PASSED"
