# ESP32-C6 radio port (`softbr_a2dp`)

## What this port does

This port runs Bluetooth Classic Basic Rate ("Soft-BR") on a single ESP32-C6 using the stock ESP-IDF v5.5.5 BLE controller (`libble_app.a`) and the Soft-BR C6 adapter (`third_party/softbr/c6/main/br_c6_core.c`, `br_c6_radio.c`, `br_c6_crash.c`).

- `softbr_port_c6.c` implements the `softbr_port.h` entry points (`softbr_port_start`, `softbr_port_name`, `softbr_port_get_stats`, `softbr_port_set_fast_pick`) and the in-process HCI transport declared in `port/common/esp_hosted_cyberdeck.h` and `port/common/esp_hosted.h`.
  - `softbr_port_start()` initializes the BLE controller in `ESP_BT_MODE_BLE`, registers the VHCI callback, and calls `br_c6_init()`.
  - Host-to-controller H4 packets (`esp_hosted_cyberdeck_hci_tx`) go to `br_c6_h2c()` first; packets not taken by Soft-BR are forwarded to the BLE controller over VHCI (`esp_vhci_host_send_packet`).
  - Controller-to-host H4 packets from VHCI pass through `br_c6_c2h()`, then through `slave_bt_send_to_host()` (also called by Soft-BR's `br_host` task) directly into registered host callbacks.
  - `softbr_port_get_stats()` reports atomic H2C/C2H counters and maps `br_c6_radio_get_stats()` onto `radio_tx` (`tx_done`), `radio_rx` (`rx_done`), `radio_skip` (`skipped + insert_fail + insert_late`), and `radio_err` (`rx_overrun + retired`).
- `shim/cis_c6.h` and `shim/cis_c6_shim.c` provide `cis_trace_t` and a 32-entry RAM ring implementation of `cis_c6_trace()` so `br_c6_core.c` compiles unmodified without the upstream LE Audio CIS link layer.
- `cmake/` (`ble_hooks.cmake`, `patch_ble_lib.cmake`, `ble_hooks.txt`, `verify_hooks.py`) and `project_include.cmake` substitute a patched copy of `libble_app.a` (`<build>/ble_hooked/libble_app.a`) with the single Soft-BR symbol `r_ble_lll_sched_pop_executed_sch` in `ble_lll_sched.c.o` weakened and aliased to `orig_r_ble_lll_sched_pop_executed_sch`. The file in ESP-IDF is never changed.
- `port.cmake` registers the C6 port, shim, and adapter sources, include paths and requirements, and defines `softbr_port_link()` with `-Wl,--wrap=esp_panic_handler` for `br_c6_core.c`'s panic black box.

Compared with the upstream C6 firmware (`third_party/softbr/c6/cmake` keeps upstream's copy of the hook files), this port leaves out the LE Audio CIS link layer and its eight hooks, the LE host receive queue and task (`esp_hosted_cyberdeck_set_hci_rx_cb` stores a direct callback), and upstream's bench CLI wrappers.

- Peripheral role (local change): `br_c6_schedule_rx_reply` in `br_c6_radio.c` with a hook at the start of the
  controller's radio interrupt (`ble_phy_module_env_p + 64`) for the END interrupt of its items. How it works and what
  was measured: `docs/peripheral-role.md`, `docs/re/c6-slave-timing.md` section 12, `docs/hardware-hacks.md` 65 to 73.
- Bench builds: `-DSOFTBR_C6_PROBE=<phases>` runs the timing probes of `br_c6_probe.c` instead of the example;
  `-DSOFTBR_C6_QCHECK=1` checks the controller's scheduler queue after every insert and stops at the first loop.

## Checking the hook

The build prints `softbr hooks: libble_app -> .../ble_hooked/libble_app.a` and writes `patch_ble_lib.log` beside the copy. To check the linked image, run `verify_hooks.py` after a build, from the repository root (an ESP-IDF v5.5.5 environment, with the RISC-V tools on `PATH`), for example after `examples/a2dp_tone/build.sh esp32c6`:

```
python components/softbr_a2dp/port/esp32c6/cmake/verify_hooks.py \
  --elf examples/a2dp_tone/build-esp32c6/a2dp_tone.elf --map examples/a2dp_tone/build-esp32c6/a2dp_tone.map \
  --hooks components/softbr_a2dp/port/esp32c6/cmake/ble_hooks.txt \
  --orig-lib $IDF_PATH/components/bt/controller/lib_esp32c6/esp32c6-bt-lib/esp32c6/libble_app.a
```

Expected:

```
hook verification: 1 hooks
OK   r_ble_lll_sched_pop_executed_sch: X=0x... [libsoftbr_a2dp.a(br_c6_radio.c.obj)] orig=0x... [libble_app.a(ble_lll_sched.c.o)]; linked referrers 1/1 -> <X>: r_ble_lll_recycle_sch_in_task [ble_lll.c.o]
RESULT: PASS
```

## Notes

- ESP-IDF version coupling: the `libble_app.a` symbol hook and the raw HP-SRAM descriptor and scheduler offsets in `br_c6_radio.c` are validated only against ESP-IDF v5.5.5's `esp32c6-bt-lib`.
- Controller pool sizing: `examples/*/sdkconfig.defaults.esp32c6` keep `CONFIG_BT_LE_MAX_CONNECTIONS=6` because Soft-BR allocates HP-SRAM blocks from the controller's global block pool; whether a smaller value is enough has not been bench-tested.
- Radio stats mapping: `br_c6_radio_stats_t` has no single "baseband error" counter, hence the mapping above.
- Trace shim: `cis_c6_shim.c` keeps the last 32 `cis_trace_t` records in a static ring (`s_ring`) without a reader API; read it with a debugger.
