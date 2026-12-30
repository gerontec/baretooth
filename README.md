# BareTooth

Bluetooth Classic A2DP audio (SBC) on ESP32 chips that only have a Bluetooth LE radio: the ESP32-C3, ESP32-S3
and ESP32-C6. As a source, pair a board with ordinary Bluetooth headphones or a speaker and stream PCM or stored
SBC to it, with AVRCP volume and media keys. As a sink, the board is the speaker: a phone or another board streams to
it, and it plays on an I2S DAC or hands the PCM on. For calls, it is a hands-free unit or a gateway (HFP and HSP, CVSD
and mSBC).

You can hear it on your own headphones in a few minutes: [try it in your browser](#try-it-in-your-browser).

Classic's Basic Rate link layer runs in software ("Soft-BR") on the chip's 1 Msym/s LE radio, and the Classic host
(LMP, L2CAP, SDP, AVDTP, AVRCP, an integer SBC encoder and an SBC decoder) runs on the same chip. It needs no second
chip and does not use Bluedroid.

BareTooth was called softbr-a2dp up to version 0.2.0. The code keeps the old name: the component is `softbr_a2dp`,
functions start with `softbr_` and settings with `SOFTBR_`.

The library is the ESP-IDF component in [`components/softbr_a2dp`](components/softbr_a2dp); its
[README](components/softbr_a2dp/README.md) has the details (requirements, `sdkconfig` options, usage notes, build-time
settings, how it works) and [`docs/api.md`](components/softbr_a2dp/docs/api.md) the full API.

## Try it in your browser

The [web player](web) installs a music player on the board and sends it the music from your computer. You need an
ESP32-C3, S3 or C6 board, a USB cable, Bluetooth headphones or a speaker, and Chrome, Edge or Firefox (151 or later)
on a computer.

1. Download [`baretooth-player.html`](https://github.com/pcider/baretooth/releases/download/player/baretooth-player.html)
   and open it in one of these browsers. The firmware for all three chips is inside.
2. Connect the board, press "Select board" and select "USB JTAG/serial debug unit" in the list.
3. Press "Install player". This takes about ten seconds and replaces the program on the board.
4. Put the headphones in pairing mode, press "Search", and connect them.
5. Press "Try the demo tune", or add your own music files. They stay on your computer.

If the board is not in the list or something else goes wrong, see [the player's README](web/README.md#if-something-doesnt-work).

<img src="docs/web-player.png" width="600" alt="The web player: a board and headphones are connected, and the demo tune plays">

## How is this possible?

Espressif's chip table lists no Bluetooth Classic for the ESP32-C3, S3 and C6 [[1]][idf-table], its audio guide says the
S3 "supports Bluetooth LE only, and does not support Classic Bluetooth" [[2]][adf-audio], and an ESP-IDF maintainer
says the same on the issue tracker [[3]][idf-7783]. The wiki of ESP32-A2DP, a library for the original ESP32, concludes
that on the S3, the C3 and other variants "A2DP is not possible" [[4]][a2dp-wiki].

They are right about what the chips support: there is no Classic controller in them, and Espressif has no software for
one. But the radio is close enough to Classic's. Only the link layer is missing, and that can be written in software:

- **The signal is nearly the same.** Classic's Basic Rate and LE's 1M mode both send one million GFSK symbols a second
  in the 2.4 GHz band. LE shifts the frequency further (about 250 kHz, where Classic asks for 140 to 175 kHz); the
  headphones and speakers tried so far accept that.
- **The radio reaches Classic's channels.** LE uses 40 channels 2 MHz apart and Classic 79 channels 1 MHz apart, but the
  radio also tunes to the ones in between.
- **A Classic packet fits inside an LE packet.** With LE's own whitening switched off, the radio sends the payload bits
  as they are. The library puts a complete Classic packet there and starts early, so that the Classic part begins on
  its time slot. The other device ignores what comes before it. To receive, the library tells the radio to look for a
  piece of Classic's sync word where it would look for an LE address.
- **The CPU does the rest.** Paging, frequency hopping, the 625 us time slots, checksums, retransmission, pairing and
  encryption all run as code on the chip, next to the audio codec.

This has its limits. The faster Classic modes (EDR) use a different modulation that this radio cannot send, so the link
stays at 1 Mbit/s. The library takes over the LE controller, and Espressif supports none of this.

Others have done this too. Researchers at the University of Michigan streamed to ordinary headphones from a BLE-only TI
chip driven by a PC [[5]][bbc] ([comparison](docs/related-work.md)), and the engine used here began as
esp32-p4-c6-le-audio, which did it on an ESP32-C6 [[6]][upstream]. The details are in
[`docs/hardware-hacks.md`](docs/hardware-hacks.md).

Sources (read on 2026-12-23):

1. Espressif, ESP-IDF Programming Guide, [Bluetooth overview, "Chip Bluetooth Capability"][idf-table]
2. Espressif, ESP-ADF guide, [Bluetooth Audio][adf-audio]
3. Espressif, esp-idf issue 7783, ["The ESP32S3 doesn't support Classic Bluetooth"][idf-7783]
4. ESP32-A2DP wiki, [Supported Hardware][a2dp-wiki]
5. H.-W. Cho and K. G. Shin, [BBC: Enabling BLE to Support Bluetooth Classic][bbc], NSDI 2026
6. E. Domaradzki, [esp32-p4-c6-le-audio][upstream]

[idf-table]: https://docs.espressif.com/projects/esp-idf/en/v6.1.1/esp32c3/api-guides/bt-architecture/overview.html
[adf-audio]: https://docs.espressif.com/projects/esp-adf/en/latest/solution-center/bluetooth-audio.html
[idf-7783]: https://github.com/espressif/esp-idf/issues/7783#issuecomment-952838811
[a2dp-wiki]: https://github.com/pschatzmann/ESP32-A2DP/wiki/Supported-Hardware
[bbc]: https://www.usenix.org/conference/nsdi26/presentation/cho
[upstream]: https://github.com/ernimen7/esp32-p4-c6-le-audio

## Status

| Chip | Radio path | On hardware |
|---|---|---|
| ESP32-C3 | RivieraWaves controller in ROM, items through its arbiter (`port/rwbt`) | streams both ways with an ESP32-C6; an earlier version also played on commercial headphones (2026-12-09) |
| ESP32-S3 | same controller and port as the C3 | an earlier version played on commercial headphones (2026-12-09); this version is built, not run |
| ESP32-C6 | stock `libble_app.a` with one symbol hooked at link time (`port/esp32c6`) | streams both ways with an ESP32-C3; an earlier version also played on commercial headphones (2026-12-05) |

### Run on hardware

- **Source features**: Secure Simple Pairing, bonds kept in NVS, reconnecting from the bond and the adaptive bitpool
  have run on hardware. The runs with headphones in the table used earlier versions; this version has run between a C3
  and a C6 (below) and on one pair of headphones ([Tested devices](#tested-devices)).
- **Sink (board to board, decoded PCM checked over USB)**:
  - ESP32-C3 source to ESP32-C6 sink: 10 minutes, 231 kbit/s, bitpool 34, no packet lost.
  - ESP32-C6 source to ESP32-C3 sink: 5 minutes, bitpool 28, no packet lost.
- **Voice (board to board, a C3 and a C6)**: HFP calls with CVSD and mSBC, either chip as the gateway, 5 minutes each,
  with 99.2 % of the voice packets heard by the C3 and 99.99 % by the C6 ([`docs/voice.md`](docs/voice.md)). As the
  peripheral, the C3 (and the S3, which shares its port) sends no voice yet.
- **Peripheral role** (needed for a board to be found and connected to;
  [`docs/peripheral-role.md`](docs/peripheral-role.md)):
  - **ESP32-C6**: takes 3-slot packets from about 95 % of the device addresses a central can have, holding the rest to
    1-slot packets.
  - **ESP32-C3** (since 2026-12-22; the S3 shares the port: built, not run): an ESP32-C6 central paged it and streamed
    to it in 3-slot packets, 10 minutes at bitpool 34 from a clean start with the first page making the link, no packet
    lost and no underrun. Before a fix of its listening grid, the same row lost links in their first seconds and up to
    258 packets at the start of a stream. With the fix, the start is better but not yet reliable. Of two later
    10-minute runs, one lost its first link after 14 s (starting at bitpool 34 and ending at 28) and the other lost 41
    packets in its first minute (bitpool 28 throughout); neither lost a packet after that.
  - **ESP32-C3 as a source that a device connects to**: bitpool 34 with no packet lost to a central that takes 3-slot
    packets, as the C6 does. The C3 listens to every second central slot (every fourth 625 us slot, 2.5 ms) at best, so
    with a central that takes 1-slot packets only it stays near 86 kbit/s (bitpool 10 with gaps, not supported).
- **Role switch**: built in, off by default; it runs both ways in the simulator and between a C3 and a C6, and music goes
  on after it as before, without a lost packet ([`docs/peripheral-role.md`](docs/peripheral-role.md), "Role switch", R8 to
  R13). Not yet run with a device of another make.

### Tested devices

A phone, computer, headset or speaker is named here once it has been tried by hand with this version or a later one.

| Device | Board and role | Version, date | Result |
|---|---|---|---|
| Baseus Bass BH1 Lite (headphones) | ESP32-C3, source | 0.2.0, 2026-12-23 | 44.1 kHz stereo, tracks of 45 s and 24 s, no packet lost, bitpool 28 |
| Baseus Bass BH1 Lite (headphones) | ESP32-C6, source | 0.2.0, 2026-12-23 | 44.1 kHz stereo, tracks of 24 s and 46 s; crackles in the first 15 s (162 packets lost) while the bitpool came down from 35 to 16, clean after that |
| Baseus Bass BH1 Lite (headphones) | ESP32-C3, source, AAC | before 0.3.0, 2026-12-24 | AAC-LC 96 kbit/s, 44.1 kHz stereo, a track of 45 s: no frame lost, one short dropout heard |
| Baseus Bass BH1 Lite (headphones) | ESP32-C3, source, [web player](web) | after 0.3.0, 2026-12-28 | played from Firefox on macOS, sounds good; no figures taken |
| Pioneer X-HM36D (hi-fi system) | ESP32-S3, source, `CONFIG_SOFTBR_PEER_ENCRYPTION` | after 0.3.0, 2026-12-30 | 44.1 kHz stereo, bitpool 31, five runs of about 18 s, no packet lost, a spoken sentence heard; does not connect without the option |

Both boards reconnected from a saved pairing. The other runs with headphones in these documents are from earlier
versions, so they give no names.

### Not yet tested on hardware

- **Built and host-tested, not yet run on hardware in this version**: the adaptive hop map that leaves Wi-Fi-blocked
  channels, and stored SBC played at a lower bitpool than it was made with.
- **Run from an ESP32-C3 to an ESP32-C6, but not to headphones**: 32 kHz streams (the 31-tap low-pass has no host test)
  and stored SBC.
- **Not tested by itself**: the fast slot pick (`fast_pick`) was on in the board runs above, as it is by default, but has
  no hardware benchmark of its own. The public SBC encoder API (`softbr_a2dp_sbc_encoder_*`) has only been built; the
  `sbc_enc.c` encoder behind it is host-tested.
- **Phones, computers and headsets**: no phone or computer has been tested as the source of the sink, or as the central
  of either the C6 or the C3 peripheral, and no commercial headset or phone has been in a call with a board yet.
- **ESP32-S3**: shares the C3 port; this version is built, not run.

### Limits

- One link, no LE Audio, not Bluetooth-qualified. A2DP encodes SBC; AAC-LC files can go out as they are to headphones
  that take AAC (`examples/a2dp_aac`, off by default). Voice uses CVSD and mSBC.
- You can leave out what you do not need to save flash, and make the buffers smaller
  ([Features and Memory](components/softbr_a2dp/README.md#features)).
- Tied to ESP-IDF v5.5.5 (the C6 hook and the C3/S3 ROM offsets are checked against it).
- The library owns the LE controller, so the application cannot use BLE at the same time.

## Use it

ESP-IDF v5.5.5: add `softbr_a2dp` as a `git:` dependency in your project's `main/idf_component.yml`:

```yaml
dependencies:
  softbr_a2dp:
    git: https://github.com/pcider/baretooth.git
    path: components/softbr_a2dp
```

Or point `EXTRA_COMPONENT_DIRS` at a local checkout's `components` folder in your top-level `CMakeLists.txt` (as
[`examples/a2dp_tone/CMakeLists.txt`](examples/a2dp_tone/CMakeLists.txt) does):

```cmake
set(EXTRA_COMPONENT_DIRS "/path/to/baretooth/components")
```

You can also copy `components/softbr_a2dp` into your project's `components/` directory. Take the `sdkconfig` options
from `examples/a2dp_tone/sdkconfig.defaults*` (the S3 file turns on octal PSRAM for the test board: drop those two
lines on a board without it).

```c
#include "softbr_a2dp.h"

softbr_a2dp_config_t cfg = SOFTBR_A2DP_CONFIG_DEFAULT();
ESP_ERROR_CHECK(softbr_a2dp_init(&cfg));
if (softbr_a2dp_connect_last() != ESP_OK) {
    softbr_a2dp_connect_nearest(6000);   /* headphones in pairing mode */
}
softbr_a2dp_start();
for (;;) {
    softbr_a2dp_write(pcm, frames, 44100, 2, 100);   /* 16-bit PCM, any rate, paced by the stream */
}
```

### As a sink

```c
#include "softbr_a2dp_sink.h"

softbr_a2dp_sink_config_t cfg = SOFTBR_A2DP_SINK_CONFIG_DEFAULT();
cfg.device_name = "my speaker";
cfg.outputs  = SOFTBR_A2DP_SINK_OUT_I2S;           /* or _OUT_USB, or only a callback: softbr_a2dp_sink_set_pcm_cb */
cfg.i2s.bclk = 4;
cfg.i2s.ws   = 5;
cfg.i2s.dout = 6;
ESP_ERROR_CHECK(softbr_a2dp_sink_init(&cfg));
softbr_a2dp_sink_set_scan(true, true);             /* a phone can find the board, pair and connect */
softbr_a2dp_sink_connect_last();                   /* or the board pages the source it used last */
```

Any device in range can pair while the board is discoverable, so a product turns that on for a pairing window (a button
press) and then calls `softbr_a2dp_sink_set_scan(false, true)`: known devices still connect, strangers cannot. A board
with a button, a display or keys can ask before each new pairing, using the six digits that the phone shows
(`softbr_a2dp_set_pairing`), or take what an NFC tag says (`softbr_a2dp_oob_accept`). With `softbr_a2dp_set_security`, it
can refuse devices that can do neither. See [SECURITY.md](SECURITY.md).

The library is either a source or a sink until the board restarts. Calls work with both ([below](#for-calls)). A sink:

- plays on an I2S DAC or amplifier (pins of your choice, an optional enable pin for the amplifier), hands every
  block of PCM to a callback, or sends it over the board's USB port, where
  [`tools/sink_capture.py`](tools/sink_capture.py) writes it to a WAV file;
- keeps a jitter buffer of 150 ms (`buffer_ms`) and holds it there with a drift correction of single samples, so it
  neither runs dry nor fills up when the source's clock and the output's differ; the source is told the delay
  (AVDTP delay reporting, for lip sync);
- takes the volume the source sets (AVRCP absolute volume), has a cap for small speakers, reads the track, the play
  position, repeat and shuffle and the source's battery, and sends keys (play, pause, next, fast forward) to the
  source's player;
- goes through the source's folders and tracks, and gets the picture of the track and those of the lists, when
  `SOFTBR_BROWSING` and `SOFTBR_COVER_ART` are on.

It takes about as much internal RAM as a source: a 47 KB jitter buffer at the default 150 ms, in place of the source's
PCM ring, media queue and encoder task. The full API is in
[`softbr_a2dp_sink.h`](components/softbr_a2dp/include/softbr_a2dp_sink.h).

### For calls

[`softbr_voice.h`](components/softbr_a2dp/include/softbr_voice.h) has the API (answer, hang up, dial, volumes, PCM in
and out by callbacks; a second call, touch tones, voice recognition and battery levels).
[`docs/voice.md`](docs/voice.md) describes how it works and what was measured, and
[`examples/voice_bench`](examples/voice_bench) is a complete program for both sides of a call.

For music and calls on the same connection, as on headphones and car kits, start the sink first, then the calls.
A call interrupts the music and comes out of the same DAC; the music goes on after it.

```c
softbr_a2dp_sink_config_t music = SOFTBR_A2DP_SINK_CONFIG_DEFAULT();
music.device_name = "my headset";
music.outputs = SOFTBR_A2DP_SINK_OUT_I2S;
music.i2s.bclk = 4; music.i2s.ws = 5; music.i2s.dout = 6;
ESP_ERROR_CHECK(softbr_a2dp_sink_init(&music));

softbr_voice_config_t calls = SOFTBR_VOICE_CONFIG_DEFAULT();
calls.side = SOFTBR_VOICE_HF;
calls.outputs = SOFTBR_VOICE_OUT_I2S;            /* the sink's DAC: no pins of its own */
softbr_voice_set_mic_cb(fill_from_microphone, NULL);
ESP_ERROR_CHECK(softbr_voice_init(&calls));

softbr_a2dp_sink_set_scan(true, true);           /* a phone finds a headset for music and calls */
```

With `softbr_a2dp_init` and `SOFTBR_VOICE_AG` instead, the board takes the place of the phone: its music stops for a
call and starts again after it.

### PlatformIO

ESP32-C3/S3, Arduino or ESP-IDF framework: add this repository (or a local copy, `symlink://`) to `lib_deps`;
[`library.json`](library.json) builds the component. [`examples/platformio`](examples/platformio) is a minimal
`framework = espidf` project with `esp32c3` and `esp32s3` environments. The C3/S3 port needs these `sdkconfig` options:
`CONFIG_BT_ENABLED=y`, `CONFIG_BT_CONTROLLER_ONLY=y`, `CONFIG_BT_CONTROLLER_ENABLED=y`, `CONFIG_FREERTOS_HZ=1000`,
`CONFIG_GPTIMER_CTRL_FUNC_IN_IRAM=y` and `CONFIG_GPTIMER_ISR_IRAM_SAFE=y` (the build stops with an `#error` without the
GPTIMER ones). With `framework = espidf`, put them in `sdkconfig.defaults`. With the Arduino framework (pioarduino), put
them in `custom_sdkconfig`, which rebuilds the Arduino libraries. The ESP32-C6 port needs the ESP-IDF build (its
link-time hook is CMake).

## Examples

All build with `examples/<name>/build.sh esp32c3|esp32s3|esp32c6 [AA:BB:CC:DD:EE:FF]` (ESP-IDF v5.5.5 installed under
`~/.espressif`; the optional address is a device to page first). Output goes to `examples/<name>/build-<target>/`.

- [`a2dp_tone`](examples/a2dp_tone): streams a 440 Hz tone to the device used last, or the nearest one in pairing mode.
- [`a2dp_aac`](examples/a2dp_aac): plays an AAC-LC file (`.m4a`, `.m4b`, `.aac`) from flash as it is, on headphones
  that take AAC. Its `build.sh` takes the file after the chip: `build.sh esp32c3 track.m4a [AA:BB:CC:DD:EE:FF]`.
- [`a2dp_wav`](examples/a2dp_wav): plays audio sent from a computer over the board's USB port.
  [`tools/play_wav.py`](tools/play_wav.py) converts any file `afconvert` (macOS) or `ffmpeg` reads and sends it
  (`pip install pyserial`; `--port`, or it finds the one Espressif USB board).
- [`web_player`](examples/web_player): a music player in the browser. The [page](web) installs the firmware and plays
  music files from the computer on Bluetooth headphones, through the board.
- [`a2dp_sink`](examples/a2dp_sink): a Bluetooth speaker on an I2S DAC, or with the PCM over USB
  (`build.sh esp32c3 usb`); its [README](examples/a2dp_sink/README.md) has the pins and the recording script.
- [`voice_bench`](examples/voice_bench): HFP and HSP voice, as an Audio Gateway (`build.sh esp32c6 ag`) or a
  Hands-Free unit, sending a test tone and measuring the one it receives; its
  [README](examples/voice_bench/README.md) has the options.

## Tests and simulators

All run on the host with the system C and C++ compiler, ASan and UBSan.

```sh
make -C host test                                            # Soft-BR unit tests, upstream simulator, C3 radio model
components/softbr_a2dp/test/run.sh                           # SBC encoder and re-encoding, adaptive hop map
components/softbr_a2dp/test/sink/run.sh                      # the sink: decoder, jitter buffer, USB PCM, host
components/softbr_a2dp/test/voice/run.sh                     # voice: CVSD, mSBC framing, RFCOMM, HFP/HSP, SDP
components/softbr_a2dp/third_party/softbr/br_ll/test/run.sh  # Soft-BR engine unit tests
components/softbr_a2dp/third_party/softbr/br_ll/sim/run.sh   # upstream link simulator
components/softbr_a2dp/third_party/softbr/p4_bt_classic/test/host/run.sh   # Classic host
components/softbr_a2dp/third_party/softbr/c6/test/run.sh    # ESP32-C6 adapter crash guard
examples/web_player/test/run.sh                              # the messages between the web page and the board
```

Everything that reads a peer's packets has a libFuzzer target (clang on Linux; the number is seconds per target):
[`test/fuzz/host`](components/softbr_a2dp/test/fuzz/host) for LMP, L2CAP, SDP, AVDTP, AVRCP and received media,
[`test/fuzz/stream`](components/softbr_a2dp/test/fuzz/stream) for RFCOMM, HFP, the voice codecs, the bits off the air and
the link layer (two engines over simulated air).

```sh
components/softbr_a2dp/test/fuzz/host/run.sh 60
components/softbr_a2dp/test/fuzz/stream/run.sh 60
```

`make -C host sweep` and `make -C host paging` print the first tables of [`docs/stage3-sweep.md`](docs/stage3-sweep.md)
and [`docs/stage3-paging.md`](docs/stage3-paging.md) again from the C3 radio model (into `host/build/`).

### Profiling a board

A build with `CONFIG_SOFTBR_PROFILER=y` ("BareTooth" > "Features" > "Profiler" in `idf.py menuconfig`) finds out where the
processor's time goes on an ESP32-C3 or C6. From 40 seconds after the start it notes 2000 times a second which
instruction and which task the processor is at, three times until its memory is full, and prints the samples.
[`tools/profile.py`](tools/profile.py) turns the printed log into shares of the time by part of the library, by task and
by function:

```sh
idf.py build flash monitor | tee log.txt
tools/profile.py build/a2dp_sink.elf log.txt --json before.json   # and later, with another build:
tools/profile.py build/a2dp_sink.elf log.txt --compare before.json
```

`--callers` shows who calls a function and `--lines` which of its source lines take the time. The same build measured
twice differed by 0.1 points.

## Notes

- [`docs/c3-baseband-re.md`](docs/c3-baseband-re.md): the ESP32-C3 LE baseband as this port drives it (registers,
  Exchange Memory, the arbiter, why TX items use the connection format).
- [`docs/s3-rwbt-map.md`](docs/s3-rwbt-map.md): every chip-specific constant of the C3 port, mapped to the ESP32-S3.
- [`components/softbr_a2dp/port/esp32c6/PORT.md`](components/softbr_a2dp/port/esp32c6/PORT.md): the ESP32-C6 port and
  its controller hook.
- [`docs/spec-coverage.md`](docs/spec-coverage.md): Bluetooth Classic specification coverage per layer.
- [`docs/hardware-hacks.md`](docs/hardware-hacks.md) and [`docs/optimisations.md`](docs/optimisations.md): what the
  chips had to be talked into, and what made it fast enough.

## Legal notes

This project is not affiliated with or endorsed by the Bluetooth SIG or Espressif Systems. "Bluetooth" is a trademark
of Bluetooth SIG, Inc., and other product and company names belong to their owners.

This library is not a qualified Bluetooth product. Anyone who ships a product with it is responsible for Bluetooth
qualification and radio regulations. It drives the radio in ways the chip vendor does not document or support.

## Licence and credits

Copyright 2026 cider. GNU Affero General Public License, version 3 or later ([LICENSE](LICENSE)), with
an additional permission for Espressif's binary libraries ([ADDITIONAL-PERMISSION.md](ADDITIONAL-PERMISSION.md)).

In short (the licence text is what counts): use it for anything, and what you only use yourself you need not share. A
firmware that includes this library forms one work with it. Whoever passes that firmware on, on a device or as a file,
also provides the complete source of all of it (application and build scripts included) under the AGPL. With a consumer
product comes what its owner needs to install a changed version. If other people use the firmware over a network, for
example through a web page it serves, it has to offer them that source too, even when nobody receives a copy. The binary
libraries in ESP-IDF and the chips' ROM code are excepted. If you publish your project's source with this library in it,
keep the licence files and notices, and give your own files the same
[permission](ADDITIONAL-PERMISSION.md#what-it-is-for), so that others may pass on what they build from it.

Parts from elsewhere keep their own licences ([NOTICE](NOTICE)), and the SPDX line at the top of a source file names the
one that applies: MIT for the files kept from upstream, both for upstream files with larger changes of ours. The SBC
decoder is Apache-2.0.

The Soft-BR engine, the Classic host and the C6 adapter come from
[esp32-p4-c6-le-audio](https://github.com/ernimen7/esp32-p4-c6-le-audio) v0.2.1 by Ernest Domaradzki (MIT License);
[`UPSTREAM.txt`](components/softbr_a2dp/third_party/softbr/UPSTREAM.txt) lists what changed here.
