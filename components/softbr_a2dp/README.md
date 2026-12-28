# softbr_a2dp

The ESP-IDF component of [BareTooth](../../README.md).

Bluetooth Classic A2DP audio source and sink (SBC) as an ESP-IDF component (and a PlatformIO library for the C3/S3) for ESP32 chips whose radio is BLE-only: ESP32-C6, ESP32-C3, and ESP32-S3.

The Basic Rate link layer runs in software ("Soft-BR", `third_party/softbr/br_ll`) on top of the chip's 1 Msym/s BLE radio. The Classic host stack (`third_party/softbr/p4_bt_classic`: LMP, L2CAP, SDP, AVDTP, AVRCP, and an integer SBC encoder) runs on the same chip.

Full API reference: [docs/api.md](docs/api.md).

## Scope

What it is:
- Bluetooth Classic A2DP 1.3 audio source using SBC (44.1 kHz or 48 kHz, or 32 kHz when asked for with `softbr_a2dp_set_sample_rate` and the sink offers it) with AVRCP volume, media keys and track information.
- Single-chip implementation: link layer, host stack, and application share one ESP32.
- A source connects outbound to Classic speakers or headphones (the central of the link).
- Or an A2DP 1.3 sink (`softbr_a2dp_sink.h`; runs between two of these boards, not yet tested with a phone): a phone, a computer or another board streams to the board, which plays the audio on an I2S DAC, hands the PCM to a callback or sends it over USB. It supports AVRCP keys, track information, repeat and shuffle, battery and absolute volume, delay reporting, and SCMS-T when asked for. See [Sink](#sink).

Limits:
- It is either a source or a sink until the board restarts. Calls work with both ([Music and calls](#music-and-calls)).
- It has one link at a time.
- A2DP encodes SBC only. AAC files can be sent as they are to headphones that take AAC ([AAC](#aac)); no aptX or LDAC. Voice uses CVSD and mSBC.
- No LE Audio (no CIS or BIS).
- The chips differ when others connect to the board. That has run on the ESP32-C6 and ESP32-C3 and is only built for the ESP32-S3, and an ESP32-C3 or S3 sends no voice then ([docs/peripheral-role.md](../../docs/peripheral-role.md) has the state of each). A sink can also page its source itself.
- It is not a Bluetooth-qualified controller or host.

## Status per chip

Tested 2026-12-05 and 2026-12-09 on real boards with one pair of commercial Classic headphones, on earlier versions of
this code. What has been tried with version 0.2.0 and later is in the main README, under "Tested devices".

- **ESP32-C6**: streams. Paired with the headphones, played the example tone at 44.1 kHz SBC (bitpool
  adapting 17..34, 76 000+ packets in one run, no drops after the first seconds), and after a reboot reconnected from
  the bond saved in NVS without scanning. Pipelines up to 4 TX/RX pairs (about 640 page IDs/s sent, 0 baseband errors).
  Builds with ESP-IDF v5.5.5, 0 warnings, the controller hook verifies on the linked ELF.
- **ESP32-C3**: streams (2026-12-09). It paged and paired the same headphones, reconnected from the
  saved bond after reboots, and played a 30 s 44.1 kHz file from `tools/play_wav.py` in real time (bitpool adapting
  35 to 20, 30 media packets dropped in the first 10 s and none after, 0 underruns). Radio items run through the
  controller's arbiter with `CONFIG_SOFTBR_RW_POOL_PAIRS=2`, 0 baseband errors. Its pages went unanswered until
  2026-12-09 because the controller's DTM TX format sends a hardware pattern instead of the packet; TX items now use
  the BLE connection format, which sends the buffer ([docs/c3-baseband-re.md](../../docs/c3-baseband-re.md) section 8).
- **ESP32-S3**: same controller and the same adapter as the C3 (all constants identical,
  [docs/s3-rwbt-map.md](../../docs/s3-rwbt-map.md)). Streams (2026-12-09): with the C3's TX fix an ESP32-S3 board paired with the headphones and played the same 30 s
  file in real time (bitpool 23, 3 of 1512 media packets dropped, 4 PCM underruns), `CONFIG_SOFTBR_RW_POOL_PAIRS=2`.

Between two boards (2026-12-16 to 2026-12-19, [docs/peripheral-role.md](../../docs/peripheral-role.md)), the ESP32-C3
as the central and the ESP32-C6 as the peripheral (the C6 answers inquiry and page):

- C3 source to C6 sink: 10 minutes, 35 627 media packets, none dropped or lost, no buffer underrun, bitpool 34
  (231 kbit/s at L2CAP in 3-slot packets).
- C6 source to C3 sink: 5 minutes, none dropped or lost, no underrun, bitpool 28; the C3 sends the PCM over USB and
  the test tone had no break.
- Both again with a central address that is not one of ours (300 s each, no packet lost): the C6 takes 3-slot packets
  from about 95 % of all addresses; it holds the rest to 1-slot packets.
- C6 source (central) to C3 sink (peripheral, since 2026-12-22; the S3 shares the port: built, not run): 10 minutes
  in 3-slot packets at bitpool 34 from a clean start, no packet lost and no underrun. Later runs still saw occasional
  early link loss or drops in the first minute ([docs/peripheral-role.md](../../docs/peripheral-role.md)).
- Voice: HFP calls with CVSD and mSBC, either chip as the gateway, 5 minutes each
  ([docs/voice.md](../../docs/voice.md)). As the peripheral, the C3 (and the S3, which shares its port) sends no voice.

Built and host-tested, but not yet run on hardware in this version:

- The adaptive hop map (channels a Wi-Fi network blocks leave the hop sequence; `btc_afh.h`, host test in `test/`).
- The fast slot pick (local change M3: a pair goes at the earliest slot its build allows) was on in the board runs above,
  but has not been measured on its own.
- Stored SBC played at a lower bitpool than it was made with, which re-encodes it (`softbr_a2dp_write_sbc`), and the SBC
  encoder API (built only; the encoder behind it is host-tested).
- The A2DP sink with a phone or computer as the source. Its I2S output has run on the C6, but the sound has only been
  checked from the PCM sent over USB.
- The ESP32-S3: its run above used an earlier version.
- Role switch (`-DSOFTBR_ROLE_SWITCH=1`, off by default) with a device of another make: so far in the simulator and between
  a C3 and a C6, both ways ([docs/peripheral-role.md](../../docs/peripheral-role.md), "Role switch").

## Requirements

- **ESP-IDF v5.5.5** exactly. The ESP32-C6 link-time hook and HP-SRAM offsets are validated against that version's `libble_app.a`, and the ESP32-C3/ESP32-S3 port references ROM and baseband tables from that version's controller libraries.
- Required and example `sdkconfig` options (from `examples/a2dp_tone/sdkconfig.defaults*`):
  - Common:
    - `CONFIG_BT_ENABLED=y`: enables the Bluetooth subsystem.
    - `CONFIG_BT_CONTROLLER_ONLY=y`: enables the controller without Bluedroid or NimBLE, because `softbr_a2dp` supplies its own Classic host.
    - `CONFIG_FREERTOS_HZ=1000`: sets a 1 ms FreeRTOS tick. The ESP32-C3 and ESP32-S3 port requires this because its task polling and radio waits are in milliseconds.
    - `CONFIG_COMPILER_OPTIMIZATION_PERF=y`: recommended for SBC encoding and link-layer timing.
    - `CONFIG_ESP_MAIN_TASK_STACK_SIZE=6144`: stack for the example application task.
  - ESP32-C3 (`sdkconfig.defaults.esp32c3`):
    - `CONFIG_BT_CONTROLLER_ENABLED=y`: enables the C3 Bluetooth controller.
    - `CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ_160=y`: runs the CPU at 160 MHz for SBC encoding and radio scheduling.
    - `CONFIG_GPTIMER_CTRL_FUNC_IN_IRAM=y`, `CONFIG_GPTIMER_ISR_IRAM_SAFE=y`: the radio's end timer runs from IRAM;
      `br_c3_radio.c` stops the build with `#error` without them.
    - Kconfig `CONFIG_SOFTBR_RW_POOL_PAIRS` (C3 and S3, default `2`, the value run on hardware): radio TX/RX pairs in
      flight at once.
  - ESP32-C6 (`sdkconfig.defaults.esp32c6`):
    - `CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ_160=y`: runs the CPU at 160 MHz.
    - `CONFIG_BT_LE_HCI_INTERFACE_USE_RAM=y`: uses the in-RAM VHCI interface.
    - `CONFIG_BT_LE_SLEEP_ENABLE=y`: matches the tested C6 controller configuration.
    - `CONFIG_BT_LE_MAX_CONNECTIONS=6`: sizes the controller's global HP-SRAM block pool that Soft-BR allocates from.
    - `CONFIG_BT_LE_CONTROLLER_TASK_STACK_SIZE=8192`: gives the controller LL task stack room for the Soft-BR engine running inside it.
    - `CONFIG_GPTIMER_CTRL_FUNC_IN_IRAM=y`, `CONFIG_GPTIMER_ISR_IRAM_SAFE=y`: needed for 3-slot reception from a central (`br_c6_radio.c` disables it if `CONFIG_GPTIMER_ISR_IRAM_SAFE` is off).
    - Kconfig `CONFIG_ESP_DEFAULT_TASK_PRIO` (default `22`, defined in `components/softbr_a2dp/Kconfig`) sets the priority of the C6 port's `br_host` task.
  - ESP32-S3 (`sdkconfig.defaults.esp32s3`):
    - `CONFIG_BT_CONTROLLER_ENABLED=y`: enables the S3 Bluetooth controller.
    - `CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ_240=y`: runs the CPU at 240 MHz.
    - `CONFIG_GPTIMER_CTRL_FUNC_IN_IRAM=y`, `CONFIG_GPTIMER_ISR_IRAM_SAFE=y`: required, as on the C3.
    - `CONFIG_SPIRAM=y`, `CONFIG_SPIRAM_MODE_OCT=y`: the S3 board used for testing has octal PSRAM. The library keeps
      its buffers in internal RAM, so drop these two lines on a board without octal PSRAM (it stops at boot otherwise).
- **Example app images** (`examples/a2dp_tone`, ESP-IDF v5.5.5): ESP32-C3 489 KB, ESP32-S3 479 KB, ESP32-C6 594 KB.

## Quick start

1. Add the component to your project.

   ESP-IDF: copy or link this folder into your project's `components/softbr_a2dp`, or point `EXTRA_COMPONENT_DIRS` at the
   repository's `components` folder:

```cmake
cmake_minimum_required(VERSION 3.16)
set(EXTRA_COMPONENT_DIRS "/path/to/baretooth/components")
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(my_app)
```

   PlatformIO (ESP32-C3/S3, Arduino or ESP-IDF framework): add the repository to `lib_deps`; its root `library.json`
   builds this folder. The library's flags set `BTC_SINGLE_CHIP=1` and `SBC_ENC_FIXED=1`; without Kconfig
   the pool-pair default above applies. The `sdkconfig` options above still apply (`CONFIG_GPTIMER_CTRL_FUNC_IN_IRAM=y`
   and `CONFIG_GPTIMER_ISR_IRAM_SAFE=y` are checked at compile time): `sdkconfig.defaults` with `framework = espidf`,
   `custom_sdkconfig` with the Arduino framework.

2. Minimal usage (from `include/softbr_a2dp.h`):

```c
#include "softbr_a2dp.h"

softbr_a2dp_config_t cfg = SOFTBR_A2DP_CONFIG_DEFAULT();
cfg.device_name = "my speaker box";
ESP_ERROR_CHECK(softbr_a2dp_init(&cfg));
if (softbr_a2dp_connect_last() != ESP_OK) {
    softbr_a2dp_device_t found[8];
    int n = softbr_a2dp_scan(found, 8, 6000, true);
    for (int i = 0; i < n; i++) {
        if (found[i].is_audio_sink && softbr_a2dp_connect(&found[i]) == ESP_OK) {
            break;
        }
    }
}
softbr_a2dp_start();
for (;;) {
    softbr_a2dp_write(pcm, frames, 44100, 2, 100);
}
```

3. Build the included 440 Hz tone example from the repository root:

```sh
examples/a2dp_tone/build.sh esp32c6
# or:
examples/a2dp_tone/build.sh esp32c3
examples/a2dp_tone/build.sh esp32s3
```

Output goes to `examples/a2dp_tone/build-<target>/`.

## Sink

`softbr_a2dp_sink_init` starts the library as a sink (`softbr_a2dp_sink.h`, with the full API in its comments; the
example is [`examples/a2dp_sink`](../../examples/a2dp_sink)). The audio goes from the media packets through the SBC
decoder (`src/sbc_dec.c`), a jitter buffer and a drift correction (`src/sink_jbuf.c`), and the volume to:

- a PCM callback, always when one is set: 256 stereo frames at a time;
- an I2S DAC or amplifier (`SOFTBR_A2DP_SINK_OUT_I2S`): BCLK, WS and DOUT pins, an optional MCLK, and an optional
  enable pin with either polarity, switched on before I2S starts and off before it stops;
- the board's USB serial port (`SOFTBR_A2DP_SINK_OUT_USB`), for `tools/sink_capture.py`, which writes a WAV file.

The output has the clock: the I2S DAC's, or the callback's if it blocks (`pcm_cb_paces`), or the system timer's. The
source's clock differs from it by up to a few hundred ppm, so a buffer without a correction would run dry or fill up
within minutes to hours. The buffer is held at its target (`buffer_ms`, 150 ms) by taking out or adding one sample at a
time, spread over 64 samples by linear interpolation, at most `max_correction_ppm` (1000). In the host test a source
300 ppm fast or slow, with packets late by up to 80 ms, streams for an hour without an underrun, with the average
within 9 ms of the target.

The delay reported to the source (AVDTP delay reporting, for lip sync) is the buffer's target, the I2S buffers and
`output_delay_ms` for what the application buffers after the callback.

RAM beyond what both roles share, at the defaults: 47 KB for the jitter buffer, 4.2 KB for the decoder, the packet
parser and the state, 4 KB for the output task's stack, 3.8 KB for the I2S buffers (8 KB for the USB port's). A source
has a 32 KB PCM ring, a 16 KB media queue and a 12 KB encoder task stack instead.

An application that is only a source can leave the sink out with `CONFIG_SOFTBR_A2DP_SINK=n`. That saves about 5 KB of
flash: the sink's side of the protocol layer. The linker drops the runtime, the decoder and the I2S driver (together
about 36 KB) by itself when nothing calls them.

## Music and calls

Music and calls can share the one link. Call `softbr_voice_init` (`softbr_voice.h`) after `softbr_a2dp_sink_init` to make
the board a headset or a car kit, or after `softbr_a2dp_init` to have it take the place of the phone. Start the music's
side first, and both before `set_scan` and before connecting.

- A call interrupts the music. A source's stream is suspended when the call's audio is asked for and starts again by itself
  a second after it ended. Meanwhile `softbr_a2dp_write` with a timeout waits it out and takes nothing, so a file goes on
  where it stopped.
- A sink with an I2S output lends it to the call: `outputs = SOFTBR_VOICE_OUT_I2S` in the voice configuration, without pins
  of its own. The speaker callback gets the call's sound as always.
- Connecting returns when the music is there; the calls follow within a few seconds (`SOFTBR_VOICE_EVT_CONNECTED`).
- An ESP32-C3 or S3 sends no voice on a link that the other side opened: there the board has to connect
  ([Limitations](#limitations-and-coexistence)).

[`docs/voice.md`](../../docs/voice.md#music-on-the-same-connection) has the details.

## Usage notes

- **Blocking calls**: `softbr_a2dp_scan`, `softbr_a2dp_connect*`, `softbr_a2dp_start`, `softbr_a2dp_disconnect`, and `softbr_a2dp_forget*` block. Connection attempts can take up to about 30 s; `softbr_a2dp_cancel` from another task ends one early. Public calls are thread-safe (serialized by the host).
- **Event callback**: The callback registered with `softbr_a2dp_set_event_cb` runs in the library's own FreeRTOS task (`softbr_a2dp`, polling at 50 ms), never from an interrupt. Keep the callback short and do not run long blocking calls in it.
- **PCM write pacing**: `softbr_a2dp_write` takes 16-bit signed PCM (mono or interleaved stereo) at any input sample rate and resamples it to the negotiated A2DP rate (44.1, 48 or 32 kHz). Down to 32 kHz, the input first passes a 31-tap low-pass (`softbr_a2dp_lowpass`, also exported for file converters) cut at 15 kHz for 44.1 kHz input. 48 kHz input sees the cutoff about 9 % higher, so a little of its top octave aliases, and faster input (88.2, 96 kHz) aliases on every link, as linear resampling alone does. With `timeout_ms > 0`, it waits until the internal PCM ring drops to its target level (about 50 ms), which paces producers that can run ahead (such as file decoders). With `timeout_ms <= 0`, it never waits and drops frames that do not fit (for producers with their own clock).
- **Volume**: Values are in `0..127` (AVRCP absolute volume scale). Volume changes are sent over AVRCP when the peer supports it; otherwise a software gain curve (40 dB range, muted at 0) is applied to the PCM stream.
- **Bond storage**: When `store_bonds` is `true`, up to four paired devices (most recently used first) are stored in NVS under namespace `softbr_a2dp`. Writes are cached in RAM and flushed by a low-priority task (`sbr_store`) that runs only while there is something to write. `softbr_a2dp_init` calls `nvs_flash_init()` if NVS has not been initialized yet.
- **Stored SBC and 32 kHz**: `softbr_a2dp_write_sbc` streams `.sbc` files (8 subbands, at the stream's rate) and re-encodes each frame at the link's bitpool and the volume, so files stored at bitpool 53 (`tools/to_sbc.sh`) play on any link. `softbr_a2dp_sbc_encoder_new` and `softbr_a2dp_sbc_encode` make such files on the device. `softbr_a2dp_set_sample_rate(32000)` asks for a 32 kHz stream from the next connect when the sink offers it: more bitpool on the same air time, sound up to about 15 kHz.
- **Diagnostics**: `softbr_a2dp_diag_text` formats port counters, link and media counters, a 79-channel response map, and the last link's LMP and L2CAP traces as text for logs and bug reports.

## How it works

The component combines four layers inside one firmware image:

- **Soft-BR engine (`third_party/softbr/br_ll`)**: A portable C Basic Rate link layer. It builds every air packet in software (access code, header with HEC, payload with CRC, whitening, E0 or AES-CCM encryption, AFH, ARQ, and 1-slot or 3-slot packets) and hands raw 1 Msym/s GFSK transmit and receive items to the chip's radio port.
- **Classic host (`third_party/softbr/p4_bt_classic`)**: Implements LMP (Secure Simple Pairing with P-192, or P-256 as an option, legacy PIN fallback, link-key authentication, E0 or AES-CCM setup, AFH, SCO and eSCO), L2CAP, SDP, AVDTP 1.3 source and sink, AVRCP, adaptive SBC bitpool control, and a fixed-point integer SBC encoder (`SBC_ENC_FIXED=1`, `BTC_SINGLE_CHIP=1`).
- **In-process HCI (`port/common/esp_hosted_cyberdeck.h`)**: The Classic host speaks standard HCI H4 (plus vendor command/event `0xFC31` for LMP, encryption, AFH, and diagnostics). Each chip port implements this transport in-process rather than over SDIO.
- **Radio ports (`port/<chip>`, `port/common/softbr_port.h`)**: Selected at CMake configure time based on `IDF_TARGET`.

**ESP32-C6 (`port/esp32c6`)**: Runs on top of the stock ESP-IDF v5.5.5 BLE controller (`libble_app.a`). At configure time, `project_include.cmake` produces a copy of `libble_app.a` with one symbol (`r_ble_lll_sched_pop_executed_sch` in `ble_lll_sched.c.o`) weakened and aliased to `orig_r_ble_lll_sched_pop_executed_sch`; run `verify_hooks.py` after a build to check the linked ELF (`port/esp32c6/PORT.md`). The Soft-BR engine runs inside the BLE controller's LL task and inserts raw radio items into the controller's scheduler; non-Soft-BR HCI packets pass through VHCI. See `port/esp32c6/PORT.md` for build and hook details.

**ESP32-C3 and ESP32-S3 (`port/rwbt`)**: Targets the RivieraWaves BLE controller (`libbtdm_app.a` and ROM). `br_c3_radio.c` submits Soft-BR TX items (BLE connection format 2) and RX items (DTM RX test format 29) through the controller's own arbiter using Exchange Memory control structures and ROM function tables, counting baseband errors instead of asserting. `softbr_port_rw.c` runs the Soft-BR engine in a dedicated FreeRTOS task (`softbr_rw`) that drains an H2C queue and calls `br_c3_radio_poll(1)` every millisecond. The ESP32-S3 has the same controller and shares this port; [docs/s3-rwbt-map.md](../../docs/s3-rwbt-map.md) maps every constant it uses.

## Features

Everything but browsing, pictures, the role switch and AAC is built in unless you turn it off, in `idf.py menuconfig` under "BareTooth" > "Features" or, with PlatformIO, with `-DSOFTBR_WITH_...=0` in `build_flags`. The functions of a feature that is off do not exist, so an application that calls one fails to link instead of failing at run time.

The savings are flash on an ESP32-C3 with ESP-IDF v5.5.5 at the examples' settings, one feature at a time; on other chips and in other combinations they differ somewhat.

| Kconfig option | PlatformIO macro | What goes when it is off | Saves about |
|---|---|---|---|
| `SOFTBR_A2DP_SOURCE` | `SOFTBR_WITH_SOURCE` | playing to headphones and speakers | not measured alone |
| `SOFTBR_A2DP_SINK` | `SOFTBR_WITH_SINK` | being a speaker | 5.7 KB in an application that does not use it (the linker drops the rest) |
| `SOFTBR_VOICE` | `SOFTBR_WITH_VOICE` | calls | 20.0 KB in an application that does not use it |
| `SOFTBR_VOICE_HANDS_FREE` | `SOFTBR_WITH_HANDS_FREE` | the hands-free unit and headset | 5.5 KB |
| `SOFTBR_VOICE_GATEWAY` | `SOFTBR_WITH_GATEWAY` | the audio gateway | 4.9 KB |
| `SOFTBR_VOICE_MSBC` | `SOFTBR_WITH_MSBC` | wideband speech; calls use CVSD | 23.5 KB |
| `SOFTBR_VOICE_CALL_OPTIONS` | `SOFTBR_WITH_CALL_OPTIONS` | a second call, a call on hold instead of answered, touch tones, voice recognition and what it hears and says, battery levels, the network's name | 18.9 KB |
| `SOFTBR_INCOMING` | `SOFTBR_WITH_INCOMING` | being found and connected to: headphones that connect back by themselves do not get through | 24.9 KB |
| `SOFTBR_SCAN` | `SOFTBR_WITH_SCAN` | searching: connect by address or to the device used last | 6.6 KB |
| `SOFTBR_EIR` | `SOFTBR_WITH_EIR` | names and services while searching: `softbr_a2dp_scan` then asks each audio device for its name, about a second each | 4.0 KB |
| `SOFTBR_PAIRING_CONFIRM` | `SOFTBR_WITH_PAIRING_CONFIRM` | asking a person before a new device pairs (`softbr_a2dp_set_pairing`) | 4.8 KB |
| `SOFTBR_SNIFF` | `SOFTBR_WITH_SNIFF` | Sniff mode, in which an idle link rests between short meetings (`softbr_a2dp_set_sniff`): a device that asks for it is refused | 11.5 KB |
| `SOFTBR_BONDS` | `SOFTBR_WITH_BONDS` | pairings kept over a restart | 4.5 KB, and 2.5 KB of RAM |
| `SOFTBR_PIN` | `SOFTBR_WITH_PIN` | devices from before Bluetooth 2.1 | 1.1 KB |
| `SOFTBR_HOP_MAP` | `SOFTBR_WITH_HOP_MAP` | leaving out channels a Wi-Fi network blocks | 1.2 KB |
| `SOFTBR_AVRCP` | `SOFTBR_WITH_AVRCP` | buttons, shared volume, track information | 13.2 KB as a source, 13.8 KB as a sink |
| `SOFTBR_TRACK_INFO` | `SOFTBR_WITH_TRACK_INFO` | titles, position, repeat and shuffle, battery | 7.1 KB as a source, 6.6 KB as a sink |
| `SOFTBR_SBC_INPUT` | `SOFTBR_WITH_SBC_INPUT` | `softbr_a2dp_write_sbc` | 4.1 KB |
| `SOFTBR_32K` | `SOFTBR_WITH_32K` | 32 kHz streams | 0.7 KB |
| `SOFTBR_I2S` | `SOFTBR_WITH_I2S` | I2S output of the sink and voice | 31.9 KB (ESP-IDF's driver) |
| `SOFTBR_USB_PCM` | `SOFTBR_WITH_USB_PCM` | received sound over USB | 10.2 KB |
| `SOFTBR_DIAG` | `SOFTBR_WITH_DIAG` | `softbr_a2dp_diag_text` | 5.0 KB |
| `SOFTBR_AAC` (off) | `SOFTBR_WITH_AAC` | on: `softbr_a2dp_write_aac` | costs 11.3 KB |
| `SOFTBR_BROWSING` (off) | `SOFTBR_WITH_BROWSING` | on: folders and tracks, shown by a source (`softbr_a2dp_set_library`) or browsed by a sink (`softbr_a2dp_sink_browse_open`); needs `SOFTBR_TRACK_INFO` | costs 18.4 KB as a source or as a sink, and 2.0 KB of RAM |
| `SOFTBR_COVER_ART` (off) | `SOFTBR_WITH_COVER_ART` | on: the picture of the track that plays, given by a source (`softbr_a2dp_set_cover`) or received by a sink (`softbr_a2dp_sink_set_cover_cb`), and with `SOFTBR_BROWSING` the pictures of a library's tracks (`softbr_a2dp_sink_browse_picture`); needs `SOFTBR_TRACK_INFO` | costs 12.3 KB as a source, 12.2 KB as a sink, and 1.4 KB of RAM; 8.8 KB on top of browsing, which uses the same kind of channel |
| `SOFTBR_ROLE_SWITCH` (off) | `SOFTBR_WITH_ROLE_SWITCH` | on: swapping central and peripheral | costs 7.6 KB |
| `SOFTBR_OOB` (off) | `SOFTBR_WITH_OOB` | on: pairing with a block of data that goes over NFC, a cable or another radio (`softbr_a2dp_oob_create`, `softbr_a2dp_oob_accept`) | costs 3.0 KB |
| `SOFTBR_SECURE_CONNECTIONS` (off) | `SOFTBR_WITH_SECURE_CONNECTIONS` | on: pairing with P-256 and encryption with AES-CCM, with devices that have them too (`secure` in the status); switching this on or off changes the board's Classic address, so devices paired before must pair again | costs 13.1 KB |

A program that uses every feature that is on by default takes 734,096 bytes on the C3, one with the least 499,520. `test/features` is that program; it must link with any selection.

### AAC

This library has no AAC encoder. With `SOFTBR_AAC` on, AAC-LC from a file goes to headphones that take AAC as it is, without being decoded and encoded again (`softbr_a2dp_use_aac`, `softbr_a2dp_write_aac`; `examples/a2dp_aac` plays `.m4a`, `.m4b` and `.aac`).

- The file's bitrate is what the link has to carry. SBC gets smaller when the link is weak; an AAC file cannot, and frames that do not get through in time are left out. `softbr_a2dp_aac_link_load` says how many packets a second a file needs: about 73 at 64 kbit/s, 99 at 96 and 121 at 128 (44.1 kHz).
- Use 96 kbit/s or less. A C3 played 96 kbit/s to a pair of headphones without losing a frame, with little to spare.
- Not every pair of headphones takes AAC: `softbr_a2dp_use_aac` then returns `ESP_ERR_NOT_SUPPORTED` and the stream stays SBC.

## Memory

"BareTooth" > "Memory" has three settings: standard, low and custom (each size by itself). With PlatformIO, `-DSOFTBR_MEMORY_LOW=1`, or the macros below one by one.

| Macro | Standard | Low | What a smaller one costs |
|---|---|---|---|
| `BTC_PCM_RING_FRAMES` | `8192` (186 ms) | `1024` (23 ms), or `3328` with AAC | the application may be away for a shorter time between two writes, unless `BTC_MEDIA_AHEAD_MS` makes up for it |
| `BTC_MEDIA_QUEUE_DEPTH` | `32` | `16` | a shorter silence of the headphones is covered before sound is lost: at least 139 ms instead of 279 |
| `BTC_MEDIA_AHEAD_MS` | `0` | `100` | sound that waits in the media queue already encoded, at a sixth of the memory. It is on in the low setting, so that the small PCM ring is enough; a pause drops up to this much |
| `BTC_RX_RING_BYTES` | `16384` | `2048`, or `10240` with the sink or voice | a sink can lose packets while the host is busy |
| `BR_ACL_TX_CREDITS` | `12` | `8` | packets (680 bytes each) that the radio part holds: 4 are for signalling, the rest for music. With 8 the host's task has at least 35 ms to hand over the next one |
| `BR_HOT_IN_IRAM` | `1` | `0` | 5.5 KB of the radio part's code run from flash. On a C3 or S3 each packet then goes out up to 1.25 ms later, which can cost a step of the bitrate on a busy chip; a C6 needs 5 to 6 points more of its processor |
| `BR_E0_START_IN_IRAM` | `1` | `0` | 1.3 KB of the encryption run from flash, so the interrupt cannot make a key stream that the task was too late for. The packet comes again |
| `BTC_LMP_TRACE`, `BTC_UPPER_TRACE` | `64` | `4` | `softbr_a2dp_diag_text` shows less of what went before |
| `BTC_MAX_SCAN_DEVICES` | `24` | `8` | a search keeps fewer devices |
| `SOFTBR_C3_EVT_Q_LEN` | `16` | `10` | nothing with the two TX/RX pairs in use, which have at most 4 events in flight (C3/S3) |
| `BTC_EVT_STACK`, `BTC_SBC_STACK` | `12288` | `8192` | less room for your callbacks, which run on these tasks |

Static RAM with every feature on: 11.0 KB on a C3 and 12.6 KB on a C6, with either setting. Low also gives about 7 KB of instruction RAM back. The ring, the queues and the stacks are on the heap and come on top of that. The low setting has streamed for a minute each way between a C3 and a C6 without losing a packet; it has not been tried with headphones or on an S3. The line "stack never used" of `softbr_a2dp_diag_text` shows what the tasks need in your application; the other stacks can be set as well (`SOFTBR_RW_ENG_STACK` 6144, `SOFTBR_A2DP_EVT_STACK` 3072, `SBR_STORE_STACK` 3072 while writing pairings, `SOFTBR_A2DP_SINK_OUT_STACK` 4096).

On a C3 or S3, code of Espressif's Bluetooth controller that only BLE needs runs from flash instead of RAM (`SOFTBR_BLE_CODE_IN_FLASH`, on by default): 17 KB more heap. Turn it off for an application that also uses BLE at another time. PlatformIO does not read the component's linker rules, so there it takes a line in `platformio.ini`: `extra_scripts = post:<path of this library>/tools/pio_ble_to_flash.py`.

## Limitations and coexistence

- **Wi-Fi coexistence**: Wi-Fi shares the 2.4 GHz radio. Both chip ports schedule Soft-BR items through the controller's scheduler or arbiter so Wi-Fi keeps air turns, and the host adapts SBC bitpool to link load. While a stream runs, the host also drops channels blocked by a nearby Wi-Fi network from the hop map (adaptive frequency hopping, `p4_bt_classic/src/btc_afh.h`). Every ten seconds it reads per-channel answer counts from the controller. It drops a channel that, along with a neighbouring channel, answered less than half as often as the good ones in two readings in a row (Wi-Fi blocks a band of neighbouring channels; chance misses are scattered). It keeps at least 20 channels and tries a dropped channel again after a minute, waiting twice as long each time it fails again (up to 8 minutes). Heavy Wi-Fi traffic still reduces available A2DP bandwidth and can lower bitpool or cause packet drops.
- **BLE coexistence**: Concurrent BLE use by the application is not supported. `softbr_a2dp` initializes and owns the BLE controller in `ESP_BT_MODE_BLE` for Soft-BR operation.
- **Radio and protocol scope**: one link at a time, as an A2DP source (SBC, or AAC files as they are) or sink (SBC), with or without voice (HFP or HSP, CVSD and mSBC); no LE Audio.
- **Voice on the ESP32-C3 and S3** goes only over links that the board opened itself: as the peripheral their radio is not in time for it.
- **ESP-IDF coupling**: Tied to ESP-IDF v5.5.5 because of the C6 binary hook and the C3/S3 ROM/register offsets.

## Credits and licences

- This component's own code, and the larger changes and new files in `third_party/softbr`: GNU Affero General Public License, version 3 or later ([LICENSE](LICENSE), [NOTICE](NOTICE)), with an additional permission for Espressif's binary libraries ([ADDITIONAL-PERMISSION.md](ADDITIONAL-PERMISSION.md)). Whoever passes on a firmware that contains it also provides the complete source (application and build scripts included) under the AGPL, and with a consumer product what its owner needs to install a changed version. People who use the firmware over a network are offered that source too.
- Upstream Soft-BR engine, Classic host, and C6 adapter: `ernimen7/esp32-p4-c6-le-audio` (MIT License, tag v0.2.1). See [third_party/softbr/LICENSE](third_party/softbr/LICENSE) and [third_party/softbr/UPSTREAM.txt](third_party/softbr/UPSTREAM.txt).
- Packet coding, hopping, encryption and saved pairings have been written anew here from the Bluetooth specification; the function names and the format of saved pairings are upstream's. This and the other local changes (single-chip build, paging and more) are listed in [third_party/softbr/UPSTREAM.txt](third_party/softbr/UPSTREAM.txt).
- SBC decoder (`third_party/oi_sbc`, except the headers in its `shim/`, which are ours): Open Interface North America, from ESP-IDF v5.5.5 ([Apache License 2.0](third_party/oi_sbc/LICENSE)).
- Upstream's own list of third-party parts: [third_party/softbr/NOTICE](third_party/softbr/NOTICE).
- `port/esp32c6/cmake/`: adapted from the upstream project's `c6_firmware/cmake` (MIT License, as above; the changes under the AGPL); `ble_hooks.cmake` also contains a copy of ESP-IDF v5.5.5's `add_prebuilt_library` (Espressif Systems, Apache License 2.0) with one substitution.
- The `esp_hosted_cyberdeck_*` receive functions in `port/`: adapted from esp_hosted 1.4.0 (Espressif Systems, Apache License 2.0); [NOTICE](NOTICE) names the files.
