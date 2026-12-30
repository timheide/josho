# Josho

Josho turns a **LILYGO T-Dongle-S3** (ESP32-S3 USB stick with a display,
microSD slot and one button) into a small multi-tool: USB drive, WiFi file
manager, WiFi repeater and a keystroke injection tool.

![Josho: plugging in, boot animation, menu and USB Drive](docs/demo.gif)

Significant parts of this firmware were written with the help of LLMs,
mainly Claude Opus 5.5 and Claude Fable 5.2.

## Installing

Download the firmware from the [latest release](../../releases/latest). No
build tools are needed. Hold the button while plugging the stick in, flash,
then plug it in again.

**In the browser** (Chrome or Edge): open the
[ESP web flasher](https://espressif.github.io/esptool-js/), connect, and
program `josho-full.bin` at address `0x0`.

**On the command line** with [esptool](https://docs.espressif.com/projects/esptool/)
(`pip install esptool`):

```sh
esptool.py --chip esp32s3 write_flash 0x0 josho-full.bin
```

This resets all settings. Later versions are installed by the stick itself
with *Update* in the menu, which keeps them. A stick with version 1.0 needs
this install once more to get there.

## Using it

**Click** = next menu item. **Long press** = start it; hold until the bar
under the title is full. Inside a mode, a long press runs the action in the
bottom row (*Exit* or *Back*).

| Menu item | What it does |
|---|---|
| **USB Drive** | The SD card becomes a USB drive. |
| **USB Drive (MTP)** | The SD card is shared as an MTP device; the host cannot format it. |
| **WiFi Files** | File manager in the browser for the SD card. |
| **WiFi Repeater** | Extends your saved WiFi through Josho's hotspot. |
| **Rubber Ducky** | USB keyboard that types scripts, see [below](#rubber-ducky). |
| **WiFi Setup** | Saves the WiFi network Josho should join. |
| **Clear WiFi** | Forgets the saved network. |
| **New Password** | Creates a new password for the hotspot and the web login. |
| **Boot to App** | Chooses the app that starts by itself when the stick is plugged in. |
| **Update** | Looks for a newer version and installs it, see [below](#update). |
| **Info** | Version, saved network, hotspot name and password. |

The display switches off after a minute; the press that wakes it does
nothing else.

## WiFi

- **Setup.** *WiFi Setup* opens the hotspot `Josho-XXXX` and shows its
  password. Connect to it, pick your network on the page that opens (or go
  to `http://192.168.4.1`) and enter its password. Josho saves the network
  only if the connection works.
- **Hotspot.** Without a saved network, or when it is out of reach, the web
  modes use the hotspot instead. The repeater needs a saved network.
- **Address.** `http://josho.local` or the IP address on the display; on the
  hotspot `http://192.168.4.1`.
- **Login.** User `josho`, password = the hotspot password.

The web pages use plain HTTP. In a shared network others can read the login
and your files, so use them in networks you trust or on the hotspot.

## Update

*Update* connects to the saved WiFi and asks GitHub for the latest release.
It does that only when you start it. A newer version is offered; choose
*Install* and the stick downloads it, checks it and restarts.

Only a firmware signed with the project's key is accepted. If the new
version does not start, the stick returns to the old one by itself. A
firmware you built yourself is flashed by USB as before; its *Update* then
follows the key and the address you built in (see
[Releasing](#releasing)).

## SD card

Josho mounts the first volume it supports (MBR or GPT), read and write:
FAT12/16/32, exFAT, ext2/3/4 and NTFS. *USB Drive* hands the raw card to the
host, so any file system works there.

NTFS: compressed and encrypted files are not supported, and a volume that
Windows left in hibernation or fast startup is read-only. The driver is
Josho's own; keep a backup of data you care about. Details in
[components/ntfs](components/ntfs/README.md).

USB is limited to about 1 MB/s; for large files *WiFi Files* is faster.

## Rubber Ducky

> Use it only on machines you own or are authorised to test.

| Entry | What it does |
|---|---|
| **WiFi Ducky** | Web UI: type text, run commands, manage scripts. |
| **Run from SD** | Pick a `.txt` / `.dd` script from the SD-card root. |
| **Run from stick** | Same, from the stick's own 4 MB storage (filled through the web UI). |
| **Standby** | Do nothing. |

A picked script offers *Run now* or *Run on every start*. The app repeats
your last choice (web UI, a script on every start, or standby) whenever it
starts. Together with *Boot to App* a script is typed three seconds after
the stick is plugged in; a button press during the countdown cancels, a
press while typing stops the script.

### DuckyScript

Josho has its own small command set. Scripts for other devices (`STRING`,
`ENTER`, `REM`, …) do not work: unknown lines are skipped silently.

| Command | What it does |
|---|---|
| `PRINT <text>` | Types the text. |
| `PRINTLN <text>` | Types the text, then Enter. |
| `GUI <key>` / `GUI` | GUI (Windows / Command) key with a key, or alone. |
| `HOLD <key>` / `RELEASE` | Holds one key down / lets it go. |
| `DELAY <ms>` | Waits. |

Keys: `a`–`z`, `0`–`9`, `SPACE`, `BACKSPACE`, `TAB`, `ENTER`, `CTRL`, `ALT`,
`SHIFT`, `DEL`, `F1`–`F12`, `UP`, `DOWN`, `LEFT`, `RIGHT`. Text is typed in
the US layout; other characters (e.g. umlauts) are skipped.

```
GUI r
DELAY 500
PRINTLN notepad
DELAY 1000
PRINT Hello from Josho
```

## Troubleshooting

| Problem | What to do |
|---|---|
| No serial port for flashing | Hold the button while plugging the stick in. |
| `josho.local` does not open | Use the IP address on the display. |
| *WiFi Setup* does not save | Check the password; only 2.4 GHz networks work. |
| Forgot the password | *Info* shows it. |
| SD card is read-only | See [SD card](#sd-card). |
| Menu instead of the *Boot to App* app | The last run crashed. Plug the stick in again. |
| *Update* says "Check failed" | The saved WiFi has no internet access, or GitHub cannot be reached. |

## Building

Requires ESP-IDF v6.0, in `~/esp/esp-idf` or `IDF_PATH`.

```sh
./build_flash.sh           # build, flash, serial monitor
./build_flash.sh release   # build the release files
```

Coming from another firmware, run `idf.py erase-flash` once first. Other
steps: see the script. The display demo above is rendered by
[tools/sim](tools/sim/).

## Releasing

The update file of a release is signed, with a key that stays with the
maintainer and is not on GitHub. Its public half is
`components/ota_update/ota_pubkey.h`.

1. Set the version in `version.txt` and commit.
2. `./build_flash.sh release` builds `josho-full.bin`, `josho-update.bin`
   and, with the key in `~/.config/josho/ota_signing_key.pem` (or
   `JOSHO_SIGNING_KEY`), `josho-update.bin.sig`.
3. Create a GitHub release for the tag and attach the three files.

For a fork with its own releases: create a key with
`tools/sign_update.py keygen <file>` and change the address in
`components/ota_update/ota_update.c`.

## License

Copyright (C) 2025-2026 Tim Heide. GPL-2.0-or-later, see [LICENSE](LICENSE).

Third-party code keeps its own license: ESP-IDF (Apache-2.0), FatFs
(BSD-style), TinyUSB / esp_tinyusb / mDNS (MIT / Apache-2.0), lwext4
(GPL-2.0-or-later, parts BSD-3-Clause).
