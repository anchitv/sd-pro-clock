#!/usr/bin/env bash
# Off-device frame-cost bench for the clock faces (ESP32-C2, RV32IMC, no FPU).
#
#   tools/bench/run.sh [emu.py options]
#     e.g. tools/bench/run.sh --filter analog --frames 2
#          tools/bench/run.sh --chrono-strips 0xF      # full chronograph frame (slow)
#          tools/bench/run.sh --ppm tools/bench/build/ppm   # also dump each frame as PPM
#
# Every run rebuilds from the current project files:
#   1. gen_sources.py: page lambdas from sd-pro-clock.yaml -> build/gen_pages.inc,
#      glyph tables + colours from .esphome/build/sd-pro-clock/src/main.cpp -> build/gen_fonts.inc
#   2. compiles src/*.cpp + the project headers (components/sd_pro_clock/: sky.h, icons.h,
#      analog.h, clockface.h, ...)
#      with the firmware's flags (ESP-IDF esp32c2: -march=rv32imc_zicsr_zifencei -Os ...)
#      soft-float/libgcc resolve to the mask ROM like the firmware's (ESP-IDF's
#      esp32c2.rom.rvfp.ld), the rest of libc/libgcc to a far "ROM" window (link.ld)
#   3. emu.py runs build/bench.elf under unicorn per config (with the ESP32-C2
#      mask ROM image from esp-rom-elfs mapped) and prints the table.
#
# Limits: instruction counts at 1 instruction per cycle (120 MHz), no
# flash-cache misses, multi-cycle mul/div not modelled, and the SPI transfer
# (~23 ms per frame at 40 MHz) NOT included; see emu.py.
#
# Environment: TC = toolchain bin dir (default: the newest riscv32-esp-elf under
# ~/.cache/esphome/idf/tools), IDF = ESP-IDF dir (default: the newest under
# ~/.cache/esphome/idf/frameworks), ROM_ELF = mask ROM ELF (default:
# esp32c2_rev100_rom.elf, the firmware's minimum chip revision, from the newest
# esp-rom-elfs), UV = uv binary.
#
# BENCH_ANALOG_REF=1 builds the float reference instead: ref/analog.h (the
# per-pixel float renderer the integer analog.h replaced) replaces the project's
# analog.h in a staging copy of the project headers (build-ref/proj), in
# build-ref/ (used by compare_analog.py as the accuracy reference).
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJ="$(cd "$HERE/../.." && pwd)"
TOOLS="$HOME/.cache/esphome/idf/tools"

# newest entry (version sort) of a glob, or empty
newest() { ls -d "$@" 2>/dev/null | sort -V | tail -n 1; }
die() { echo "run.sh: $*" >&2; exit 1; }

if [ -z "${TC:-}" ]; then
  TC="$(newest "$TOOLS"/riscv32-esp-elf/*/riscv32-esp-elf/bin)"
  [ -n "$TC" ] || die "no riscv32-esp-elf toolchain under $TOOLS/riscv32-esp-elf (run one esphome compile, or set TC=<toolchain bin dir>)"
fi
[ -x "$TC/riscv32-esp-elf-g++" ] || die "TC=$TC has no riscv32-esp-elf-g++"
if [ -z "${IDF:-}" ]; then
  IDF="$(newest "$HOME"/.cache/esphome/idf/frameworks/*)"
fi
ROMLD="${IDF:-}/components/esp_rom/esp32c2/ld/esp32c2.rom.rvfp.ld"
[ -f "$ROMLD" ] || die "esp32c2.rom.rvfp.ld not found under IDF=${IDF:-<none>} (set IDF=<esp-idf dir>)"
if [ -z "${ROM_ELF:-}" ]; then
  ROM_ELF="$(newest "$TOOLS"/esp-rom-elfs/*)/esp32c2_rev100_rom.elf"
fi
[ -f "$ROM_ELF" ] || die "ESP32-C2 ROM ELF not found ($ROM_ELF; set ROM_ELF=<esp32c2_rev*_rom.elf>)"
UV="${UV:-$(command -v uv || echo "$HOME/.local/bin/uv")}"
B="$HERE/build"
SRC="$PROJ/components/sd_pro_clock"
if [ "${BENCH_ANALOG_REF:-0}" = "1" ]; then
  B="$HERE/build-ref"
  # clockface.h includes "analog.h" from its own directory first, so an -I
  # cannot shadow it: build from a copy of the project headers in which
  # ref/analog.h is analog.h.
  SRC="$B/proj"
  rm -rf "$SRC"
  mkdir -p "$SRC"
  cp "$PROJ"/components/sd_pro_clock/*.h "$SRC"/
  cp "$HERE/ref/analog.h" "$SRC/analog.h"
fi
mkdir -p "$B"

python3 "$HERE/gen_sources.py" "$PROJ" "$B"

# Flags from .esphome/build/sd-pro-clock/build/compile_commands.json (main.cpp) and
# build/toolchain/cxxflags; warnings/defines/debug-prefix maps dropped.
COMMON="-march=rv32imc_zicsr_zifencei -mabi=ilp32 -Os -freorder-blocks -ffunction-sections -fdata-sections
        -fstrict-volatile-bitfields -fno-jump-tables -fno-tree-switch-conversion -g"
CXX="$COMMON -std=gnu++20 -fno-exceptions -fno-rtti -fuse-cxa-atexit -Wno-volatile"
INC="-I$HERE/src/stub -I$HERE/src -I$B -I$SRC"

"$TC/riscv32-esp-elf-g++" $CXX $INC -c "$HERE/src/bench_main.cpp" -o "$B/bench_main.o"
"$TC/riscv32-esp-elf-g++" $CXX $INC -c "$HERE/src/esphome_copy.cpp" -o "$B/esphome_copy.o"
"$TC/riscv32-esp-elf-gcc" $COMMON -c "$HERE/src/syscalls.c" -o "$B/syscalls.o"
"$TC/riscv32-esp-elf-gcc" $COMMON -c "$HERE/src/crt0.S" -o "$B/crt0.o"
"$TC/riscv32-esp-elf-g++" $COMMON -nostartfiles --specs=nano.specs -u _printf_float -T "$ROMLD" -T "$HERE/src/link.ld" \
  -Wl,--gc-sections -Wl,--no-warn-rwx-segments -Wl,-Map="$B/bench.map" \
  "$B/crt0.o" "$B/bench_main.o" "$B/esphome_copy.o" "$B/syscalls.o" -lm -o "$B/bench.elf"

# The RAM window in link.ld is 1 MB; the ESP32-C2 has 272 KB of SRAM in all
# (shared with the ROM's, Wi-Fi's and ESP-IDF's own data and the heap), so a
# bench that only runs thanks to the larger window would not fit the device.
STATIC=$("$TC/riscv32-esp-elf-size" -A "$B/bench.elf" | awk '$1 == ".data" || $1 == ".bss" { s += $2 } END { print s + 0 }')
echo "run.sh: bench .data + .bss = $STATIC bytes (incl. the 28,800 B strip buffer)"
if [ "$STATIC" -gt $((272 * 1024)) ]; then
  echo "run.sh: WARNING: the bench's static RAM exceeds the ESP32-C2's 272 KB SRAM; the firmware cannot hold this" >&2
fi

exec "$UV" run -q --with unicorn==2.1.4 --with pyelftools==0.33 python "$HERE/emu.py" "$B/bench.elf" \
  --rom-elf "$ROM_ELF" --addr2line "$TC/riscv32-esp-elf-addr2line" "$@"
