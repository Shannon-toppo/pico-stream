#!/bin/bash
# Build the firmware on a Mac (build.ps1 does the same on Windows). Usage:
#   ./build.sh                       Pico / RP2040
#   ./build.sh --board pico2         Pico 2 / RP2350
#   ./build.sh --fast-clock          RP2040 at its certified 200 MHz
#   ./build.sh --fast-clock --ram    ... and run from RAM
# More options:
#   --device-test         build the hardware tests instead (test/device_test.c)
#   --build-dir DIR       default: build, or build-<board>
#   --sdk-path DIR        default: $PICO_SDK_PATH or ~/.pico-sdk/sdk/2.2.0
#   --toolchain-bin DIR   default: ~/.pico-sdk/toolchain/14_3_Rel1/bin
#   --picotool-dir DIR    default: ~/.pico-sdk/picotool/2.2.0-a4/picotool; without
#                         it, the SDK downloads and builds picotool itself
set -euo pipefail

usage() { sed -n '2,/^set /p' "$0" | sed '$d; s/^# \{0,1\}//'; }

tools="$HOME/.pico-sdk" # where the Pico extension of VS Code keeps them, too
board=pico
fast_clock=OFF
ram=OFF
target=pico_stream
build_dir=
sdk_path="${PICO_SDK_PATH:-$tools/sdk/2.2.0}"
toolchain_bin="$tools/toolchain/14_3_Rel1/bin"
picotool_dir="$tools/picotool/2.2.0-a4/picotool"

while [ $# -gt 0 ]; do
    case "$1" in
        --fast-clock) fast_clock=ON ;;
        --ram) ram=ON ;;
        --device-test) target=device_test ;;
        --board | --build-dir | --sdk-path | --toolchain-bin | --picotool-dir)
            [ $# -ge 2 ] || { echo "$1 needs a value" >&2; exit 2; }
            case "$1" in
                --board) board=$2 ;;
                --build-dir) build_dir=$2 ;;
                --sdk-path) sdk_path=$2 ;;
                --toolchain-bin) toolchain_bin=$2 ;;
                --picotool-dir) picotool_dir=$2 ;;
            esac
            shift ;;
        -h | --help) usage; exit 0 ;;
        *) echo "unknown option: $1" >&2; usage >&2; exit 2 ;;
    esac
    shift
done
if [ -z "$build_dir" ]; then
    if [ "$board" = pico ]; then build_dir=build; else build_dir="build-$board"; fi
fi

for tool in cmake ninja; do
    command -v $tool > /dev/null || { echo "$tool not found: brew install cmake ninja" >&2; exit 1; }
done
[ -f "$sdk_path/pico_sdk_init.cmake" ] || { echo "no Pico SDK in $sdk_path (see README.md, or use --sdk-path)" >&2; exit 1; }
[ -x "$toolchain_bin/arm-none-eabi-gcc" ] || {
    echo "no arm-none-eabi-gcc in $toolchain_bin (see README.md, or use --toolchain-bin)" >&2; exit 1; }

sdk_path=$(cd "$sdk_path" && pwd)
toolchain_bin=$(cd "$toolchain_bin" && pwd)
if [ -d "$picotool_dir" ]; then picotool_dir=$(cd "$picotool_dir" && pwd); fi
cd "$(dirname "$0")"
set -- -B "$build_dir" -G Ninja "-DPICO_SDK_PATH=$sdk_path" "-DPICO_TOOLCHAIN_PATH=$toolchain_bin" \
    "-DPICO_BOARD=$board" "-DPICO_STREAM_FAST_CLOCK=$fast_clock" "-DPICO_STREAM_RUN_FROM_RAM=$ram"
if [ -f "$picotool_dir/picotoolConfig.cmake" ]; then set -- "$@" "-Dpicotool_DIR=$picotool_dir"; fi
cmake "$@"
cmake --build "$build_dir" --target "$target"
case "$build_dir" in /*) ;; *) build_dir="$PWD/$build_dir" ;; esac
echo "OK: $build_dir/$target.uf2"
