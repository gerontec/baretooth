# Web player

A web page that installs the [`web_player`](../examples/web_player) firmware on an ESP32-C3, S3 or C6 and plays music
files from your computer on Bluetooth headphones, through the board. The browser reads and decodes the files and sends
the sound to the board over USB, so the page needs no server and the files stay on your computer.

Get it as one file: [`baretooth-player.html`](https://github.com/pcider/baretooth/releases/download/player/baretooth-player.html)

![The page with a board and headphones connected, playing the demo tune](../docs/web-player.png)

## Use it

You need a board with the chip's own USB port connected, a cable that carries data, and a browser with
[Web Serial](https://developer.mozilla.org/en-US/docs/Web/API/Web_Serial_API): Chrome, Edge or Opera on a computer, or
Firefox from version 151.

1. Open the file and select the board ("USB JTAG/serial debug unit" in the browser's list). If it doesn't run the player
   yet, install it. That replaces the program on the board, and pairings stay.
2. Put the headphones in pairing mode, search, and connect. Next time the page reconnects them by itself.
3. Add music files, or drop them on the page, and press Play. The buttons on the headphones work too.

It plays MP3, AAC (`.m4a`), FLAC, Ogg, Opus, WAV and WebM files, as far as the browser can decode them. Tracks follow
each other without a gap. Everything is sent to the headphones as SBC at 44.1 kHz.

### If something doesn't work

- The board is not in the list: try another cable, and use the socket marked USB if there is also one marked UART. A
  board that only has a USB-to-serial chip won't work. The player uses the ESP32's own USB port, because it has to carry
  uncompressed sound (176 KB/s).
- Installing doesn't start: hold BOOT, press RESET, let go of BOOT, and select the board again.
- Linux, "The browser lost the board as soon as it opened it": esptool, `idf.py monitor` and other programs that use
  Python's serial library leave the port in a mode that Chromium takes for a pulled plug. Run
  `stty -F /dev/ttyACM0 min 1` (with the name of your port) each time you have used one of them.
- Linux, the port can't be opened at all: your user needs access to it, usually through the group `dialout` or `uucp`.

## Build it

With Node.js 22 or later and [pnpm](https://pnpm.io):

```sh
examples/web_player/build.sh esp32c3      # and esp32s3, esp32c6: the firmware, with ESP-IDF v5.5.5
cd web
pnpm install
pnpm run firmware ../examples/web_player/build-esp32c3 ../examples/web_player/build-esp32s3 ../examples/web_player/build-esp32c6
pnpm run build                            # the page, in dist/
pnpm run build:single                     # the same as one file with the firmware inside, in dist-single/
pnpm run dev                              # while working on it
```

You can open the one-file version straight from a disk. `firmware/manifest.json` has the format of
[ESP Web Tools](https://esphome.github.io/esp-web-tools/), so the firmware can be installed with that too.

## Test it

```sh
pnpm test                                 # messages, resampler and player, with a simulated board
pnpm exec playwright install chromium firefox
pnpm run build && pnpm run e2e            # the built page in both browsers, with the same simulated board
```

Tried with real boards so far: an ESP32-C3 and a C6 in Chromium on Linux, and a C3 in Firefox 163 (Developer Edition)
on macOS.

## Publish it

The [workflow](../.github/workflows/web.yml) builds the firmware for the three chips, tests the page and keeps it as an
artifact on every push. If the repository has the variable `PUBLISH` with the value `on`, each push to the default
branch also updates two copies:

- the one-file page in the release `player` ([`scripts/release.sh`](scripts/release.sh))
- the page on GitHub Pages, once the repository is public and its Pages source is "GitHub Actions"

The page contains the firmware, so if you publish it you pass on this library in binary form and have to offer the
source under the AGPL. The link at the bottom of the page leads to the commit it was built from; in a fork, change `REPO`
in `vite.config.js`. The licences of everything in the page and the firmware are in `licenses.txt`.
