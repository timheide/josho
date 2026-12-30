#!/bin/bash
# Render the display simulation (boot animation + menu) to docs/demo.gif.
# Host build, no hardware or ESP-IDF needed — just a C compiler and Python/PIL.
set -e
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
SIM="$ROOT/tools/sim"
BUILD="$SIM/.build"
mkdir -p "$BUILD/frames"

cc -O2 -I "$SIM" -I "$SIM/fake" \
   -I "$ROOT/components/tft_display/include" -I "$ROOT/main" \
   "$SIM/driver.c" "$SIM/sim_tft.c" "$SIM/esp_stub.c" "$ROOT/main/boot_anim.c" \
   -lm -o "$BUILD/sim"

OUTDIR="$BUILD/frames" "$BUILD/sim"
python3 "$SIM/build_gif.py" "$BUILD/frames" "$ROOT/docs/demo.gif" plug
