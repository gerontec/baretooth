# Integrating softbr_a2dp

This guide adds `softbr_a2dp` (Bluetooth Classic A2DP source and sink, AVRCP, HFP/HSP voice) to an ESP-IDF v5.5.5
project on ESP32-C3, ESP32-S3 or ESP32-C6, or to a PlatformIO project on ESP32-C3 or ESP32-S3.

Complete examples in this repository:
- [`examples/a2dp_tone`](../../../examples/a2dp_tone): A2DP source streaming a 440 Hz tone.
- [`examples/a2dp_wav`](../../../examples/a2dp_wav): A2DP source playing audio sent over USB.
- [`examples/a2dp_sink`](../../../examples/a2dp_sink): A2DP sink playing to an I2S DAC or over USB.
- [`examples/voice_bench`](../../../examples/voice_bench): HFP/HSP voice Audio Gateway and Hands-Free bench.

## 1. Adding the component

**ESP-IDF v5.5.5**: copy `components/softbr_a2dp` into your project's `components/` directory, or point
`EXTRA_COMPONENT_DIRS` at this repository's `components` folder:

```cmake
cmake_minimum_required(VERSION 3.16)
set(EXTRA_COMPONENT_DIRS "/path/to/softbr-a2dp/components")
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(my_app)
```

List `softbr_a2dp` in `REQUIRES` or `PRIV_REQUIRES` of the component that uses it. `CMakeLists.txt` selects
`port/esp32c6` or `port/rwbt` from `IDF_TARGET` and warns if the ESP-IDF version is not `5.5.5`.

**PlatformIO (ESP32-C3 and ESP32-S3 only)**: add this repository (or a local `symlink://` copy) to `lib_deps`; the root
[`library.json`](../../../library.json) builds the C3/S3 port with `BTC_SINGLE_CHIP=1` and `SBC_ENC_FIXED=1` for both
the `espidf` and `arduino` frameworks. The ESP32-C6 port requires ESP-IDF because its `libble_app.a` link-time hook is
set up by CMake (`project_include.cmake`).

## 2. Configuration

Start from [`examples/a2dp_tone/sdkconfig.defaults`](../../../examples/a2dp_tone/sdkconfig.defaults) together with the
matching target file (`sdkconfig.defaults.esp32c3`, `sdkconfig.defaults.esp32s3` or `sdkconfig.defaults.esp32c6`).

Common options:
- `CONFIG_BT_ENABLED=y` and `CONFIG_BT_CONTROLLER_ONLY=y`: enables the BLE controller without Bluedroid or NimBLE.
- `CONFIG_FREERTOS_HZ=1000`: 1 ms tick, required by the C3/S3 port's polling and waits.
- `CONFIG_COMPILER_OPTIMIZATION_PERF=y`: recommended for SBC encoding and link-layer timing.
- `CONFIG_ESP_MAIN_TASK_STACK_SIZE=6144`: stack for the example application task.

Target-specific options:
- **ESP32-C3** (`sdkconfig.defaults.esp32c3`): `CONFIG_BT_CONTROLLER_ENABLED=y`,
  `CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ_160=y`, `CONFIG_GPTIMER_CTRL_FUNC_IN_IRAM=y`, `CONFIG_GPTIMER_ISR_IRAM_SAFE=y`. The
  build stops with `#error` in `br_c3_radio.c` without the two GPTIMER options.
- **ESP32-S3** (`sdkconfig.defaults.esp32s3`): `CONFIG_BT_CONTROLLER_ENABLED=y`,
  `CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ_240=y`, `CONFIG_GPTIMER_CTRL_FUNC_IN_IRAM=y`, `CONFIG_GPTIMER_ISR_IRAM_SAFE=y`. The
  example file also sets `CONFIG_SPIRAM=y` and `CONFIG_SPIRAM_MODE_OCT=y` for its test board; drop those two lines on a
  board without octal PSRAM, because the library keeps its buffers in internal RAM and boot will stop otherwise.
- **ESP32-C6** (`sdkconfig.defaults.esp32c6`): `CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ_160=y`,
  `CONFIG_BT_LE_HCI_INTERFACE_USE_RAM=y`, `CONFIG_BT_LE_SLEEP_ENABLE=y`, `CONFIG_BT_LE_MAX_CONNECTIONS=6`,
  `CONFIG_BT_LE_CONTROLLER_TASK_STACK_SIZE=8192`, `CONFIG_GPTIMER_CTRL_FUNC_IN_IRAM=y`,
  `CONFIG_GPTIMER_ISR_IRAM_SAFE=y` (if `CONFIG_GPTIMER_ISR_IRAM_SAFE` is off, `br_c6_radio.c` disables 3-slot reception
  from a central). After a C6 build, check the linked ELF with `verify_hooks.py` (see
  [`port/esp32c6/PORT.md`](../port/esp32c6/PORT.md)).

With PlatformIO, put the `sdkconfig` options in `sdkconfig.defaults` (`framework = espidf`) or in `custom_sdkconfig`
(`framework = arduino` with pioarduino).

Component Kconfig options (`components/softbr_a2dp/Kconfig`, menu "Soft-BR A2DP"):
- `CONFIG_SOFTBR_A2DP_SINK` (default `y`): include the A2DP sink (`softbr_a2dp_sink.h`). Set to `n` in a source-only
  application to save about 5 KB of flash in the protocol layer.
- `CONFIG_SOFTBR_VOICE` (default `y`): include HFP/HSP voice (`softbr_voice.h`).
- `CONFIG_SOFTBR_RW_POOL_PAIRS` (C3/S3, range `1..3`, default `2`): radio TX/RX pairs held in flight.
- `CONFIG_SOFTBR_RW_PROG_TRACE` (C3/S3, default `n`): ring trace of the last 192 schedule events, dumped on the first
  controller assert, baseband error or when an item has had to be aborted 6 times.
- `CONFIG_SOFTBR_BLE_CODE_IN_FLASH` (C3/S3, default `y`): keeps the parts of Espressif's Bluetooth controller that Classic
  never runs in flash instead of RAM. Set to `n` for an application that also uses BLE itself, at another
  time than this library.
- `CONFIG_ESP_DEFAULT_TASK_PRIO` (C6, range `1..24`, default `22`): priority of the C6 `br_host` task.

For low-RAM builds, compile-time macros size queues, rings, task stacks and flash-resident tables (`BR_CONST_TABLES=1`);
see [Build-time settings](../README.md#build-time-settings).

## 3. Bring-up order

Select one role per boot: A2DP source (`softbr_a2dp_init`), A2DP sink (`softbr_a2dp_sink_init`) or voice
(`softbr_voice_init`). Calling a second role's init returns `ESP_ERR_INVALID_STATE`. See [`api.md`](api.md) and
[`include/softbr_voice.h`](../include/softbr_voice.h) for the full API.

### A2DP source

```c
#include "softbr_a2dp.h"

softbr_a2dp_config_t cfg = SOFTBR_A2DP_CONFIG_DEFAULT();
cfg.device_name = "my speaker box";
softbr_a2dp_set_event_cb(my_event_cb, NULL);
ESP_ERROR_CHECK(softbr_a2dp_init(&cfg));

if (softbr_a2dp_connect_last() != ESP_OK) {
    softbr_a2dp_device_t found[8];
    int n = softbr_a2dp_scan(found, 8, 6000, true);
    /* let the user select a device from found[0..n-1], then: */
    softbr_a2dp_connect(&found[picked]);
}
softbr_a2dp_start();

/* 16-bit PCM, mono or interleaved stereo, any input rate. timeout_ms > 0 paces a file decoder; <= 0 never waits. */
softbr_a2dp_write(pcm, frames, 44100, 2, 100);
```

### A2DP sink

```c
#include "softbr_a2dp_sink.h"

softbr_a2dp_sink_config_t cfg = SOFTBR_A2DP_SINK_CONFIG_DEFAULT();
cfg.device_name = "my speaker";
cfg.outputs     = SOFTBR_A2DP_SINK_OUT_I2S;
cfg.i2s.bclk = 4; cfg.i2s.ws = 5; cfg.i2s.dout = 6;
softbr_a2dp_sink_set_event_cb(my_sink_event_cb, NULL);
ESP_ERROR_CHECK(softbr_a2dp_sink_init(&cfg));
softbr_a2dp_sink_set_scan(true, true);   /* a phone can find the board, pair and connect; see "Pairing" below */
softbr_a2dp_sink_connect_last();         /* or page the source used last */
```

### Rules to keep

- **Blocking calls**: `softbr_a2dp_scan`, `*_connect*`, `softbr_a2dp_start`, `*_disconnect` and `softbr_a2dp_forget*`
  block (a connect can take up to about 30 s). Call them from a worker task, never from an ISR or a UI thread. Public
  functions are thread-safe.
- **Callbacks**: event callbacks run in the library's own FreeRTOS task, never from an ISR; keep them short and do not
  call blocking library functions from them. In the sink, `softbr_a2dp_sink_sbc_cb_t` runs in the host task and must
  only copy and return.
- **Bond storage and NVS**: with `store_bonds = true`, up to four paired devices are cached in RAM (`kv_cache.c`) and
  flushed to NVS namespace `"softbr_a2dp"` by a low-priority task (`sbr_store`). Init calls `nvs_flash_init()` when
  needed and never erases NVS: if NVS has no free pages or a newer format, it logs a warning and keeps bonds in RAM
  only.
- **No concurrent BLE**: the library starts and owns the BLE controller in `ESP_BT_MODE_BLE`. The application cannot
  run BLE at the same time.
- **Pairing**: do not pair the first device a scan returns without user confirmation in a product, as it may belong to
  someone else. The other way round, any device in range can pair with the board while it is discoverable (Just Works
  asks nobody), and then play to it or, with voice, open its microphone. Turn discoverable on for a pairing window, for
  example on a button press, and call `*_set_scan(false, true)` afterwards.

## 4. Pitfalls

- **ESP-IDF version**: tied to ESP-IDF v5.5.5 because of the ESP32-C6 binary hook and the ESP32-C3/S3 ROM and Exchange
  Memory offsets.
- **CPU speed and light sleep**: keep the CPU at full speed (160 MHz on C3 and C6, 240 MHz on S3) with
  `CONFIG_COMPILER_OPTIMIZATION_PERF=y` and power management off (`CONFIG_PM_ENABLE` unset).
- **ESP32-S3 PSRAM defaults**: remove `CONFIG_SPIRAM=y` and `CONFIG_SPIRAM_MODE_OCT=y` on S3 boards without octal PSRAM.
- **Peripheral role**: check [`docs/peripheral-role.md`](../../../docs/peripheral-role.md) for what each chip supports.
  In particular, the ESP32-C3 as a peripheral source is not supported against a 1-slot-only central, and the ESP32-S3
  peripheral role is built but not yet run on hardware.

## 5. Troubleshooting and diagnostics

`softbr_a2dp_connect*` and `softbr_a2dp_sink_connect*` distinguish four failure cases:
- `ESP_ERR_TIMEOUT`: no answer to paging, or upper-layer setup did not finish in 12 s.
- `ESP_ERR_NOT_ALLOWED`: the peer answered and refused the audio channel (headphones often do this while another phone
  or computer holds them).
- `ESP_FAIL`: pairing or authentication failed, or the ACL link was lost during setup.
- `ESP_ERR_INVALID_STATE`: library not initialised, or an incoming link connected while connectable.

For further diagnosis, call `softbr_a2dp_diag_text(buf, sizeof(buf))` (works for both source and sink; a 6 KB buffer
fits full output). It formats port statistics, link and media counters, the 79-channel response map, and the last link's
LMP and L2CAP traces (`BTC_LMP_TRACE` and `BTC_UPPER_TRACE`, default 64 records each).

On the ESP32-C6, a crash fuse (`br_c6_crash.c`) disables Soft-BR until the next boot after two panics while Soft-BR is
active (`BR_CRASH_LIMIT = 2`), forgetting the count after 180 s (`BR_CRASH_FORGIVE_SECS`) without a crash.

See [Limitations and coexistence](../README.md#limitations-and-coexistence) and [Architecture](architecture.md) for
radio scope and Wi-Fi coexistence.
