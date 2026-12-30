# Display simulator

Renders the Josho display — the boot animation and the menu — on a PC and
writes an animated GIF (`docs/demo.gif`), without hardware or ESP-IDF.

```sh
./tools/sim/make_gif.sh
```

Needs a C compiler and Python with Pillow (`pip install pillow`).

## How it works

- The real boot animation (`main/boot_anim.c`) is compiled unchanged against
  small host stubs (`fake/`, `esp_stub.c`); it renders into a framebuffer that
  the simulator captures frame by frame.
- `sim_tft.c` reimplements the `tft_display` drawing primitives against that
  framebuffer, using the real fonts (`components/tft_display/include/font5x8.h`,
  `font5x5.h`) and theme colors, so text and screens look pixel-identical.
- `driver.c` plays the sequence (boot → menu click-through → long press on
  *USB Drive* → its screen → long press on *Exit*) and writes one PPM per frame plus `manifest.txt` (frame + duration).
- `build_gif.py` scales the frames 2x (crisp pixels), places them on the
  display of the dongle photo (`dongle.png`) and assembles the GIF. With
  `plug` (as `make_gif.sh` calls it) the GIF starts with the cap being pulled
  off and the stick being plugged into a computer.

The menu layout and the USB Drive screen in `driver.c` mirror `main/main.c`; if
they change, update them there too and re-run the script.

Build output goes to `tools/sim/.build/` (git-ignored).
