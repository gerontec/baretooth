# softbr-a2dp

Bluetooth Classic A2DP audio (SBC) on ESP32 chips that only have a Bluetooth LE radio: the **ESP32-C3**, **ESP32-S3**
and **ESP32-C6**. As a source, pair a board with ordinary Bluetooth headphones or a speaker and stream PCM or stored
SBC to it, with AVRCP volume and media keys. As a sink, the board is the speaker: a phone or another board streams to
it, and it plays on an I2S DAC or hands the PCM on. For calls, it is a hands-free unit or a gateway (HFP and HSP, CVSD
and mSBC).

Classic's Basic Rate link layer runs in software ("Soft-BR") on the chip's 1 Msym/s LE radio, and the Classic host
(LMP, L2CAP, SDP, AVDTP, AVRCP, an integer SBC encoder and an SBC decoder) runs on the same chip. No second chip, no
Bluedroid.

The library is the ESP-IDF component in [`components/softbr_a2dp`](components/softbr_a2dp); its
[README](components/softbr_a2dp/README.md) has the details (requirements, `sdkconfig` options, usage notes, build-time
settings, how it works) and [`docs/api.md`](components/softbr_a2dp/docs/api.md) the full API.

## Status

| Chip | Radio path | On hardware |
|---|---|---|
| ESP32-C3 | RivieraWaves controller in ROM, items through its arbiter (`port/rwbt`) | streams both ways with an ESP32-C6; an earlier version also played on commercial headphones (2026-12-09) |
| ESP32-S3 | same controller and port as the C3 | an earlier version played on commercial headphones (2026-12-09); this version is built, not run |
| ESP32-C6 | stock `libble_app.a` with one symbol hooked at link time (`port/esp32c6`) | streams both ways with an ESP32-C3; an earlier version also played on commercial headphones (2026-12-05) |

### Run on hardware

- **Source features**: Secure Simple Pairing, bonds kept in NVS, reconnecting from the bond and the adaptive bitpool
  have run on hardware. The runs with headphones in the table used earlier versions; this version has run between a C3
  and a C6 (below).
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
    lost and no underrun. Before a fix of its listening grid the same row lost links in their first seconds and up to
    258 packets at the start of a stream; with the fix, the start is better but not yet reliable: of two later
    10-minute runs, one lost its first link after 14 s (starting at bitpool 34 and ending at 28) and the other lost 41
    packets in its first minute (bitpool 28 throughout), and neither lost a packet after that.
  - **ESP32-C3 peripheral limit**: the C3 listens to every second central slot (every fourth 625 us slot, 2.5 ms) at
    best; as a peripheral source to a C6 central, which takes 1-slot packets only, that caps it near 86 kbit/s (bitpool
    10 with packets lost, not supported).
- **Role switch**: built in, off by default; it runs both ways in the simulator. On hardware, one switch between a C3
  and a C6 went through, after which the C3 stopped ([`docs/peripheral-role.md`](docs/peripheral-role.md), "Role
  switch").

### Tested devices

None yet with this version. A phone, computer, headset or speaker is named here once it has been tried by hand with this
version or a later one. The runs with headphones in these documents are from earlier versions, so they give no names.

### Not yet tested on hardware

- **Built and host-tested, not yet run on hardware in this version**: 32 kHz streams (the 31-tap low-pass has no host
  test), the adaptive hop map that leaves Wi-Fi-blocked channels, and stored SBC playback with re-encoding. The fast
  slot pick (`fast_pick`) is on by default in the board runs above, but not separately benchmarked on hardware; the
  public SBC encoder API (`softbr_a2dp_sbc_encoder_*`) is built only (its `sbc_enc.c` encoder is host-tested).
- **Phones, computers and headsets**: no phone or computer has been tested as the source of the sink, or as the central
  of either the C6 or the C3 peripheral, and no commercial headset or phone has been in a call with a board yet.
- **ESP32-S3**: shares the C3 port; this version is built, not run.

### Limits

- One link, A2DP is SBC only (voice uses CVSD and mSBC), no LE Audio, not Bluetooth-qualified.
- Tied to **ESP-IDF v5.5.5** (the C6 hook and the C3/S3 ROM offsets are checked against it).
- The library owns the LE controller, so the application cannot use BLE at the same time.

## Use it

ESP-IDF v5.5.5: add `softbr_a2dp` as a `git:` dependency in your project's `main/idf_component.yml`:

```yaml
dependencies:
  softbr_a2dp:
    git: https://github.com/pcider/softbr-a2dp.git
    path: components/softbr_a2dp
```

Or point `EXTRA_COMPONENT_DIRS` at a local checkout's `components` folder in your top-level `CMakeLists.txt` (as
[`examples/a2dp_tone/CMakeLists.txt`](examples/a2dp_tone/CMakeLists.txt) does):

```cmake
set(EXTRA_COMPONENT_DIRS "/path/to/softbr-a2dp/components")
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
press) and then calls `softbr_a2dp_sink_set_scan(false, true)`: known devices still connect, strangers cannot. See
[SECURITY.md](SECURITY.md).

The library is a source, a sink or a voice device for a boot, one of the three. A sink:

- plays on an **I2S** DAC or amplifier (pins of your choice, an optional enable pin for the amplifier), hands every
  block of PCM to a **callback**, or sends it over the board's **USB** port, where
  [`tools/sink_capture.py`](tools/sink_capture.py) writes it to a WAV file;
- keeps a jitter buffer of 150 ms (`buffer_ms`) and holds it there with a drift correction of single samples, so it
  neither runs dry nor fills up when the source's clock and the output's differ; the source is told the delay
  (AVDTP delay reporting, for lip sync);
- takes the volume the source sets (AVRCP absolute volume), has a cap for small speakers, reads the track and the
  play position, and sends keys (play, pause, next) to the source's player.

It takes about as much internal RAM as a source: a 47 KB jitter buffer at the default 150 ms, in place of the source's
PCM ring, media queue and encoder task. The full API is in
[`softbr_a2dp_sink.h`](components/softbr_a2dp/include/softbr_a2dp_sink.h).

### For calls

[`softbr_voice.h`](components/softbr_a2dp/include/softbr_voice.h) has the API (answer, hang up, dial, volumes, PCM in
and out by callbacks), [`docs/voice.md`](docs/voice.md) how it works and what was measured, and
[`examples/voice_bench`](examples/voice_bench) is a complete program for both sides of a call.

### PlatformIO

ESP32-C3/S3, Arduino or ESP-IDF framework: add this repository (or a local copy, `symlink://`) to `lib_deps`;
[`library.json`](library.json) builds the component. [`examples/platformio`](examples/platformio) is a minimal
`framework = espidf` project with `esp32c3` and `esp32s3` environments. The C3/S3 port needs these `sdkconfig` options:
`CONFIG_BT_ENABLED=y`, `CONFIG_BT_CONTROLLER_ONLY=y`, `CONFIG_BT_CONTROLLER_ENABLED=y`, `CONFIG_FREERTOS_HZ=1000`,
`CONFIG_GPTIMER_CTRL_FUNC_IN_IRAM=y` and `CONFIG_GPTIMER_ISR_IRAM_SAFE=y` (the build stops with an `#error` without the
GPTIMER ones). With
`framework = espidf` put them in `sdkconfig.defaults`; with the Arduino framework (pioarduino) in `custom_sdkconfig`,
which rebuilds the Arduino libraries. The ESP32-C6 port needs the ESP-IDF build (its link-time hook is CMake).

## Examples

All build with `examples/<name>/build.sh esp32c3|esp32s3|esp32c6 [AA:BB:CC:DD:EE:FF]` (ESP-IDF v5.5.5 installed under
`~/.espressif`; the optional address is a device to page first). Output goes to `examples/<name>/build-<target>/`.

- [`a2dp_tone`](examples/a2dp_tone): streams a 440 Hz tone to the device used last, or the nearest one in pairing mode.
- [`a2dp_wav`](examples/a2dp_wav): plays audio sent from a computer over the board's USB port.
  [`tools/play_wav.py`](tools/play_wav.py) converts any file `afconvert` (macOS) or `ffmpeg` reads and sends it
  (`pip install pyserial`; `--port`, or it finds the one Espressif USB board).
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

Copyright 2026 the softbr-a2dp authors. GNU Affero General Public License, version 3 or later ([LICENSE](LICENSE)), with
an additional permission for Espressif's binary libraries ([ADDITIONAL-PERMISSION.md](ADDITIONAL-PERMISSION.md)).

In short (the licence text is what counts): use it for anything, and what you only use yourself you need not share. A
firmware with this library in it is one work with it, so whoever passes that firmware on, on a device or as a file, also
provides the complete source of all of it, the application and build scripts included, under the AGPL. With a consumer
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
