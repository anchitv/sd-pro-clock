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
#   2. compiles src/*.cpp + the project headers (sky.h, icons.h, analog.h, clockface.h, ...)
#      with the firmware's flags (ESP-IDF esp32c2: -march=rv32imc_zicsr_zifencei -Os ...)
#   3. emu.py runs build/bench.elf under unicorn per config and prints the table.
#
# BENCH_ANALOG_REF=1 builds the float reference instead: ref/analog.h (the
# per-pixel float renderer the integer analog.h replaced) shadows the project's
# analog.h, in build-ref/ (used by compare_analog.py as the accuracy reference).
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJ="$(cd "$HERE/../.." && pwd)"
TC="${TC:-/home/dev/.cache/esphome/idf/tools/riscv32-esp-elf/esp-14.2.0_20260121/riscv32-esp-elf/bin}"
UV="${UV:-$HOME/.local/bin/uv}"
B="$HERE/build"
REFINC=""
if [ "${BENCH_ANALOG_REF:-0}" = "1" ]; then
  B="$HERE/build-ref"
  REFINC="-I$HERE/ref"
fi
mkdir -p "$B"

python3 "$HERE/gen_sources.py" "$PROJ" "$B"

# Flags from .esphome/build/sd-pro-clock/build/compile_commands.json (main.cpp) and
# build/toolchain/cxxflags; warnings/defines/debug-prefix maps dropped.
COMMON="-march=rv32imc_zicsr_zifencei -mabi=ilp32 -Os -freorder-blocks -ffunction-sections -fdata-sections
        -fstrict-volatile-bitfields -fno-jump-tables -fno-tree-switch-conversion -g"
CXX="$COMMON -std=gnu++20 -fno-exceptions -fno-rtti -fuse-cxa-atexit -Wno-volatile"
INC="$REFINC -I$HERE/src/stub -I$HERE/src -I$B -I$PROJ"

"$TC/riscv32-esp-elf-g++" $CXX $INC -c "$HERE/src/bench_main.cpp" -o "$B/bench_main.o"
"$TC/riscv32-esp-elf-g++" $CXX $INC -c "$HERE/src/esphome_copy.cpp" -o "$B/esphome_copy.o"
"$TC/riscv32-esp-elf-gcc" $COMMON -c "$HERE/src/syscalls.c" -o "$B/syscalls.o"
"$TC/riscv32-esp-elf-gcc" $COMMON -c "$HERE/src/crt0.S" -o "$B/crt0.o"
"$TC/riscv32-esp-elf-g++" $COMMON -nostartfiles --specs=nano.specs -u _printf_float -T "$HERE/src/link.ld" \
  -Wl,--gc-sections -Wl,--no-warn-rwx-segments -Wl,-Map="$B/bench.map" \
  "$B/crt0.o" "$B/bench_main.o" "$B/esphome_copy.o" "$B/syscalls.o" -lm -o "$B/bench.elf"

exec "$UV" run -q --with unicorn --with pyelftools python "$HERE/emu.py" "$B/bench.elf" \
  --addr2line "$TC/riscv32-esp-elf-addr2line" "$@"
