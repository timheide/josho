#!/bin/bash
# Josho - build and flash helper
# Usage: ./build_flash.sh [build|flash|monitor|release|clean]
# The serial port is detected automatically; override with PORT=/dev/ttyACM1.

export IDF_PATH="${IDF_PATH:-$HOME/esp/esp-idf}"
if [ ! -d "$IDF_PATH" ]; then
    echo "Error: ESP-IDF not found at $IDF_PATH (set IDF_PATH)"
    exit 1
fi
source "$IDF_PATH/export.sh" > /dev/null

find_port() {
    if [ -n "$PORT" ]; then
        return 0
    fi
    for p in /dev/ttyACM* /dev/ttyUSB* /dev/cu.usbmodem*; do
        if [ -e "$p" ]; then
            PORT="$p"
            return 0
        fi
    done
    echo "Error: no serial port found. Plug in the stick (hold the button while"
    echo "plugging in to force the download mode) or set PORT=..."
    return 1
}

case "$1" in
    build)
        idf.py build
        ;;
    flash)
        find_port || exit 1
        echo "Flashing via $PORT"
        idf.py -p "$PORT" flash
        ;;
    monitor)
        find_port || exit 1
        idf.py -p "$PORT" monitor
        ;;
    release)
        # josho-full.bin: the whole flash from address 0, for a first install.
        # It covers the NVS area, so it resets the settings. josho-update.bin
        # is the app alone: what the "Update" menu item downloads. For that
        # it needs josho-update.bin.sig, made with the private key in
        # JOSHO_SIGNING_KEY (default ~/.config/josho/ota_signing_key.pem).
        idf.py build || { echo "Build failed!"; exit 1; }
        idf.py merge-bin -o josho-full.bin || exit 1
        cp build/josho.bin build/josho-update.bin
        rm -f build/josho-update.bin.sig
        KEY="${JOSHO_SIGNING_KEY:-$HOME/.config/josho/ota_signing_key.pem}"
        echo "Version $(cat version.txt)"
        echo "First install by USB (resets the settings): build/josho-full.bin"
        echo "Update:                                     build/josho-update.bin"
        if [ -f "$KEY" ]; then
            python tools/sign_update.py sign "$KEY" build/josho-update.bin || exit 1
            python tools/sign_update.py verify build/josho-update.bin || exit 1
            echo "A release needs all three files."
        else
            echo "No signing key ($KEY): sticks will not accept this build"
            echo "from the \"Update\" menu item. It can still be flashed by USB."
        fi
        ;;
    clean)
        idf.py fullclean
        ;;
    "")
        idf.py build || { echo "Build failed!"; exit 1; }
        find_port || exit 1
        echo "Flashing via $PORT"
        idf.py -p "$PORT" flash monitor
        ;;
    *)
        echo "Usage: $0 [build|flash|monitor|release|clean]"
        echo "  (no argument) build, flash and monitor"
        echo "  PORT=/dev/ttyACM1 $0 flash   to choose the port"
        exit 1
        ;;
esac
