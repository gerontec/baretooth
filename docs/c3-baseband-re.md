# ESP32-C3 RivieraWaves BLE Baseband Reverse-Engineering Notes

Derived directly from ESP-IDF v5.5.5 (`esp32c3_rev3_rom.elf` and `libbtdm_app.a` as linked into a C3 probe build).

---

## 1. Global BLE Baseband Registers (`0x60031000` base)

| Address | Name (RW-BLE 5.0) | Verified usage in C3 ROM |
|---|---|---|
| `0x60031000` | `BLE_RWBLECNTL` | Bit 14 (`0x00004000`): **`WHIT_DSB`** (whitening disable: set by `r_lld_test_start`, cleared by `r_lld_test_stop`). Bit 26 (`0x04000000`): **`RFTEST_ABORT`** (set by `r_lld_test_stop` when test is active; setting it while idle aborts the next item). |
| `0x6003101c` | `BLE_CLKNCNTCNT` (`CLKN`) | Bit 31 (`0x80000000`): `SAMP` latch trigger (write 1, spin until bit 31 clears); bits `[27:0]`: half-slot counter `hs` (**312.5 µs** per tick). Verified in `r_rwip_time_get`. |
| `0x60031020` | `BLE_FINECNTCNT` | Down-counter `0..624`; `hus = 624 - reg` (**0.5 µs** per tick, `0..312.0 µs`). Verified in `r_rwip_time_get`. |
| `0x60031078` | `BLE_RADIOPWRUPDN` / `FT_PTR` | Set to `0x0cc00100` by `r_rf_rw_v9_le_init` and `r_rw_rf_init`: low 16 bits = **`0x0100`** (EM byte offset of the RF frequency table). |
| `0x600310d0` | `BLE_RFTESTCNTL` | Bit 11 (`0x00000800`): `INFINITETX`; bit 12 (`0x00001000`): `TXPLDSRC` (0 = EM TX buffer, 1 = HW PRBS); bit 13 (`0x00002000`): `PRBSTYPE`; bit 27 (`0x08000000`): `INFINITERX`. |
| `0x60031100` | `BLE_ACTSCHCNTL` | Write `0x80000000 | (et_idx & 0xF)` to arm Exchange Table entry `et_idx` (`r_sch_prog_ble_push`). |
| `0x60031204..0x600312a0` | `EMI_EM_BASE_REG[i]` | Hardware Exchange Memory scatter-gather LUT (`r_emi_em_base_init`). Translate any EM byte offset to CPU DRAM via `r_plf_funcs_p[0xbc]` (`r_emi_get_mem_addr_by_offset`). |

---

## 2. Exchange Memory (EM) Layout

Resolved via `void *em_ptr(uint16_t em_offset)` = `r_plf_funcs_p[0xbc]` (`r_emi_get_mem_addr_by_offset`):

| EM Offset | Size (B) | Contents |
|---|---:|---|
| `0x0000` | 256 | Exchange Table `ET[0..15]`, 16 entries × 16 bytes (`r_sch_prog_push`). |
| `0x0100` | 40 (72 B tail in block 0) | **Live RF Frequency Table `EM_FT[0..39]`** initialized by `r_rf_em_init` to `[0, 2, 4, ..., 78]` (2402 + byte MHz). Note: `r_rw_v9_init_em_radio_table` in ROM populates even `0..78` at `0..39` and odd `1..77` at `40..78`, but `r_rw_rf_init` calls `r_rf_em_init` instead and sets `FT_PTR = 0x0100`. |
| `0x0400` | 1080 | Control Structures `CS[0..11]`, 12 entries × **90 bytes** (`0x5a`). |
| `0x0800` | 616 | White List / Resolving List. |
| `0x1000` | 200 | `RXDESC[0..9]`, 10 entries × **20 bytes** (`r_lld_rxdesc_check`). |
| `0x1400` | 1260 | `TXDESC` table (`lld_test` uses `TXDESC[0]` at `0x1400`). |
| `0x1c00` | 540 | LLCP TX buffers. |
| `0x2000` | 750 | ADV EXT HDR TX buffers. |
| dynamic | - | RX data buffers (owned by `RXDESC`) and ACL TX buffers (`r_ip_funcs_p[0xc4]` = `r_ble_util_buf_acl_tx_alloc(255)`). |

### Channel Index Mapping (`CS.HOPCNTL` → `EM_FT`)
- `r_lld_test_start` converts BLE RF channel `0..39` via `r_lld_test_freq2chnl()` into BLE logical channel (`0 -> 37`, `12 -> 38`, `39 -> 39`, `1..11 -> 0..10`, `13..38 -> 11..36`) and writes that 6-bit value into `CS + 0x16` (`HOPCNTL.CH_IDX`).
- Hardware reverses that mapping before indexing `EM_FT[rf_idx]`:
  - `CH_IDX = 37` → `EM_FT[0]` (2402 MHz)
  - `CH_IDX = 0..10` → `EM_FT[1..11]`
  - `CH_IDX = 38` → `EM_FT[12]` (2426 MHz)
  - `CH_IDX = 11..36` → `EM_FT[13..38]`
  - `CH_IDX = 39` → `EM_FT[39]` (2480 MHz)
- Therefore, reserving `CH_IDX = k` (`k ∈ {0..10}`) and writing any 1 MHz offset `0..78` into `EM_FT[k + 1]` addresses all 79 Classic channels. Updated 2026-12-05 (previously unproven): odd-MHz PLL tuning is now confirmed on the C3 for both TX (2403 MHz, seen on an S3 SDR) and RX (10 odd inquiry frequencies from C6 Soft-BR; see Section 7).

---

## 3. Control Structure (`CS`, 90 bytes at `EM + 0x0400 + cs_idx * 90`)

Verified from `r_lld_test_start`, `r_lld_test_set_tx_power`, and `r_lld_adv_start_set_cs`:

| Offset | Width | Field | Verified values |
|---:|---|---|---|
| `+0x00` | u16 | `CNTL` | Bits `[4:0]`: `FORMAT` (`28` = `TX_TEST`, `29` = `RX_TEST`, `5` = `ADV`); bits `6..7`: antenna selection. |
| `+0x04` | u16 | `THRC` / `RATE` | `0x1000 | (rx_phy << 2) | tx_phy` (`0x1000` for 1M uncoded). |
| `+0x0c` | u16 | `SYNCWL` | Low 16 bits of 32-bit Access Address (e.g., `0x4129` for DTM `0x71764129`). |
| `+0x0e` | u16 | `SYNCWH` | High 16 bits of 32-bit Access Address (e.g., `0x7176`). |
| `+0x10` | u16 | `CRCINIT0` | Low 16 bits of 24-bit CRC preset. |
| `+0x12` | u16 | `CRCINIT1` | High 8 bits of 24-bit CRC preset. |
| `+0x16` | u16 | `HOPCNTL` | Bits `[5:0]`: `CH_IDX` (`0..39`). |
| `+0x18` | u16 | `TXPWR` | Low byte: TX power table index (set via `r_lld_test_set_tx_power(cs_idx, fmt)`). |
| `+0x1a` | u16 | `RXWINSZDEF` | Bit 15 = 0: RX sync search window in **µs** (`1..16383`); bit 15 = 1: window in **half-slots** (`0x8026` in DTM). |
| `+0x1c` | u16 | `TXDESCPTR` | EM byte offset of TX descriptor (e.g. `0x1400`, **not** shifted). |
| `+0x28` | u16 | `RXMAXBUF` | Maximum RX payload bytes (`255`). |
| `+0x2a` | u16 | `RXMAXTIME` | Maximum RX duration (`0` = disabled). |
| `+0x44..0x4e` | u16 | Counters | Cleared to 0 (`+68,+70,+72` for TX; `+74,+76,+78` for RX; `+74` = `RXCCMPKTCNT` / DTM packet counter). |

---

## 4. TX Descriptor (`EM + 0x1400`) & RX Descriptor (`EM + 0x1000 + idx * 20`)

### TX Descriptor (`TXDESC[0]` at `0x1400`)
- `+0x00` (`u16`): `TXCNTL`: bit 15 = `TXDONE` (clear before TX), bits `[14:0]` = `TXNEXTPTR` (`0` = single packet).
- `+0x02` (`u16`): `TXPH`: `(tx_len << 8) | (tx_hdr & 0xff)`.
- `+0x04` (`u16`): `TXDATAPTR`: EM byte offset of payload buffer (allocated via `r_ble_util_buf_acl_tx_alloc(255)`).

### RX Descriptor (`RXDESC[0..9]`, 20 bytes each at `0x1000`)
Current index is `((uint8_t *)p_lld_env)[216]` (`p_lld_env` at `0x3fcdff9c`). Managed via `r_lld_rxdesc_check(cs_idx)` (`r_ip_funcs_p[0x2a4]`) and `r_lld_rxdesc_free()` (`r_ip_funcs_p[0x2a8]`).
- `+0x00` (`u16`): `RXCNTL`: bit 15 = `RXDONE`.
- `+0x02` (`u16`): `RXSTAT`: bit 0 (`0x01`) = `SYNCERR`, bit 3 (`0x08`) = `CRCERR`, bit 15 = `RXDESC` invalid/empty flag checked by `r_lld_rxdesc_check`.
- `+0x04` (`u16`): `RXPH`: low byte = `rx_hdr`, high byte = `rx_len`.
- `+0x06` (`u16`): `RXCHASS`: low byte = signed RSSI in dBm (`r_rf_rssi_convert` is `(int8_t)`).
- `+0x08` (`u16`): `RXCLKNSYNC0`: low 16 bits of sync `hs`.
- `+0x0a` (`u16`): `RXCLKNSYNC1`: high 12 bits of sync `hs`.
- `+0x0c` (`u16`): `RXFCNTSYNC`: bits `[9:0]` = fine counter (`hus = 624 - (val & 0x3ff)`), bits `[15:11]` = `RXLINKLBL` (`cs_idx`).
- `+0x12` (`u16`): `RXDATAPTR`: EM byte offset of raw RX payload buffer.

---

## 5. Direct Hardware Scheduling via `r_sch_prog_push` (`r_ip_funcs_p[0x6c8]`)

`r_sch_prog_push(const sch_prog_params_t *p)` writes an Exchange Table entry (`ET[0..15]`, up to 14 entries in flight) and triggers `BLE_ACTSCHCNTL` (`0x60031100`). When the hardware finishes, `r_sch_prog_{end,rx,tx,skip}_isr` invokes `p->frm_cbk(timestamp_hs, p->dummy, irq_type)` directly in IRAM ISR context:

- `irq_type = 0`: `EOF` (normal frame end)
- `irq_type = 1`: `EOF_ABORT` (aborted under priority)
- `irq_type = 2`: `RX` (packet received)
- `irq_type = 3`: `TX` (packet transmitted)
- `irq_type = 4`: `SKIP` (preempted / missed start time)

`sch_prog_params_t` (32 bytes, verified against `r_lld_test_evt_start_cbk` and `r_sch_prog_ble_push`):
- `+0x00`: `frm_cbk` (`void (*)(uint32_t, uint32_t, uint8_t)`)
- `+0x04`: `time_hs` (`uint32_t`, 28-bit half-slots, 312.5 µs)
- `+0x08`: `time_hus` (`uint32_t`, `0..624` half-microseconds, 0.5 µs)
- `+0x0c`: `bandwidth` (`uint32_t`, half-microseconds)
- `+0x10`: `dummy` (`uint32_t`, user cookie)
- `+0x14..0x17`: `prio_1`, `prio_2`, `prio_3`, `pti_prio` (`uint8_t` each)
- `+0x18..0x1f`: `cs_idx`, `mode` (0 = BLE), `add_asap`, `add_ae_nps`, `is_ext`, `add_pti_mode`, `add_rsv`, `pad` (`uint8_t` each)

---

## 6. Driving the radio through the arbiter (`sch_arb`), as the ROM's DTM does (2026-12-05)

The ROM never pushes ET entries from a task. `r_lld_test_start` fills a 44-byte arbiter element (`lld_test_env`) and
calls `r_sch_arb_insert` (ip slot `0x6b0`); just before the event the arbiter calls the element's start callback
(`r_lld_test_evt_start_cbk`, ip slot `0x1fc`), which programs the CS and calls `r_sch_prog_push`; at the end of the
event the frame callback hands the element back with `r_sch_arb_remove(elt, true)` (ip slot `0x6b8`) from
`r_lld_test_frm_isr`.

### Element layout (from `r_lld_test_start` / `r_lld_test_evt_start_cbk` / `r_sch_arb_insert`)

| Offset | Field | Notes |
|---:|---|---|
| +0 | list header | |
| +4 | time hs | 28-bit half-slots |
| +8 | time hus | must be <= 624 (`sch_arb.c` 518 assert) |
| +16 | duration, hus | must be 625 .. ~0x62000 (`sch_arb.c` 517 assert) |
| +20 | asap settings (u16) | bits 15:14 = asap type; DTM uses `0x6000 \| (rwip_priority[13] & 15)`; 0 = fixed time |
| +22 | current priority (u8) | DTM: `rwip_priority[12]` (`rwip_priority` at `0x3ff1ee94` in ROM) |
| +24 | start callback | called by the arbiter shortly before the event |
| +28 | stop callback | DTM: 0 |
| +32 | cancel callback | called when the arbiter drops the element |

`r_sch_prog_push` from the start callback: `prio_1` = element priority, `prio_2` = `prio_3` = 0, `pti_prio` 15,
`time_hs` = element time, `time_hus` 0 (DTM), `bandwidth` = element duration.

### `r_sch_arb_insert` rules (ROM `0x4002fc42`)

- **Earliest start**: `now + rwip_prog_delay half-slots + 1000 hus (500 us)`. A fixed-time element (asap type 0)
  that starts earlier is **refused (returns 1)**; an asap element is moved to the earliest slot.
  `rwip_prog_delay` (`0x3fcdfc00`) is copied at `r_rwip_driver_init` from `sdk_cfg_priv_opts + 0x2c`
  (`0x3fcdf96c + 0x2c`); IDF can set it with `sdk_config_priv_update_prog_delay(uint8_t)`.
- **Already listed**: inserting an element that is still in the list asserts (`sch_arb.c` 602). A cancelled
  element stays listed; `r_sch_arb_remove` has no asserts and walks the list, so remove before every insert.
- **Conflicts**: `r_sch_arb_conflict_check(new, existing)` (ROM `0x4002f94c`, ip slot `0x6a0`) is a plain overlap
  test of `[start, start + duration]` with no margin; returns 0 = new entirely before, 5 = entirely after, 1..4 =
  overlap kinds. On overlap a fixed-time element is refused unless its priority is higher than the existing one's.

### Baseband error interrupt (IDF `rwble.o`, `r_rwble_isr_hack`)

- INTSTAT (`0x60031010`) bit 8 is the error interrupt; it is acked at INTACK (`0x60031018`) and
  ERRORTYPESTAT (`0x60031060`) is passed to `r_ip_funcs_p[0x90c]` = `r_rwble_isr_hw_fixed`.
- `r_rwble_isr_hw_fixed` tolerates exactly `0x00020000` and `0x00400001` (counted); anything else sets the log level
  and returns -1, after which the ISR prints `DIAG0~1` (DIAGSTAT `0x60031054`, read twice around DIAGCNTL
  `0x60031050` writes), `BB DIAG0~5` (`0x6001106c..0x60011080`, modem block) and `FSMERR` (`0x600312cc & 0x3fff`), and
  asserts `rwble.c 513` with the error type as parameter.
- Replacing slot `0x90c` with a function that returns 0 makes the ISR skip the dump and the assert (probe does this
  to count errors).

### ERRORTYPESTAT bits

Offsets of INTSTAT/INTACK/DIAGSTAT/ERRORTYPESTAT match Dialog's RivieraWaves core (DA14531 SVD, `da14531-pac`), whose
ERRORTYPESTAT bits are (bit: name): 17 CONCEVTIRQ, 16 RXDATA_PTR, 15 TXDATA_PTR, 14 RXDESC_EMPTY, 13 TXDESC_EMPTY,
12 CSFORMAT, 11 LLCHMAP, 10 ADV_UNDERRUN, 9 IFS_UNDERRUN, 8 WHITELIST, 7 EVT_CNTL_APFM, 6 EVT_SCHDL_APFM,
5 EVT_SCHDL_ENTRY ("invalid timing on two consecutive ET entries"), 4 EVT_SCHDL_EMACC, 3 RADIO_EMACC, 2 PKTCNTL_EMACC,
1 RXCRYPT, 0 TXCRYPT. The C3's tolerated `0x20000` matches CONCEVTIRQ (also named so in an NXP thread on the same
core). The C3's core is newer (whitening disable is RWBLECNTL bit 14 here, bit 18 on the DA14531; error interrupt is
INTSTAT bit 8 here, bit 5 there), so higher bits differ: bit 22 has no DA14531 counterpart and appears in both the
tolerated `0x00400001` and the fatal `0x00400020` we hit, so it reads as a common flag; **bit 5 (EVT_SCHDL_ENTRY) is
the error the C3 raised** once arbiter items ran back to back.

On the C3, `0x600310ec` / `0x600310f0` are fine-timer targets (`r_rwip_timer_hus_set`), not the DA14531's
TIMGENCNTL/prefetch register; where the C3 keeps its pre-fetch time is still unknown.

### DTM test-format lifetime, abort timer, and RX windows (2026-12-05)

Findings from an ESP32-C3 board (ESP-IDF v5.5.5; `components/softbr_a2dp/port/rwbt/br_c3_radio.c` and an inquiry probe firmware (not included)):

- **Tick-rate pitfall (`CONFIG_FREERTOS_HZ`) and correction**: the earlier failure where "only the first arbiter item of each stage starts" came from running the probe with `CONFIG_FREERTOS_HZ=100`, so `pdMS_TO_TICKS(2)` and `pdMS_TO_TICKS(4)` evaluated to 0 ticks; the stage loop re-inserted the same reused element before its start time and aborted it at once. The earlier conclusion that the BLE controller was asleep (half-slot clock running slow) was wrong: the "+2 ms" readings were taken without any wait. With `CONFIG_FREERTOS_HZ=1000`, every item starts: 20/20 TX (format 28) and 20/20 RX (format 29), 0 baseband errors, 0 cancelled, 0 refused.
- **Formats 28/29 run until aborted**: DTM TX (format 28) and RX (format 29) do not self-terminate on a short schedule. A live inquiry running TX/RX pairs every few ms with no abort overran the ET ring (`BLE assert sch_prog.c 563` then `560`, interrupt watchdog).
- **One-shot `gptimer` abort**: arm a one-shot `gptimer` per item kind (TX, RX) in the arbiter start callback for `air start + window + 40 us`. Its ISR sets `BLE_RWBLECNTL` bit 26 (`RFTEST_ABORT`) only while that same item is still running (`s_item_running`, cleared on EOF/skip), because setting the abort bit while idle ends the next item. Requires `CONFIG_GPTIMER_CTRL_FUNC_IN_IRAM=y`. With this in place, live GIAC inquiry ran two 10 s rounds: 2731 + 2049 TX/RX pairs, all started and ended, 0 baseband errors, 0 cancelled, 0 late, Inquiry Complete status 0.
- **RX window limit and element reuse**: 1 ms RX-only items work; 2.5 ms windows assert `sch_prog.c` 563/560 at once (limit between 1 and 2.5 ms, not yet bisected). Because the arbiter element is reused, the next insert must wait `lead + window`.

### Lessons from the C6 adapter that carry over

- A TX set up too soon after an RX window is dropped by the modem (public project built on the C6 firmware); the C6
  adapter keeps RX slots >= a floor so pairs run at the inquiry pace (`br_c6_radio.c`, shortest RX slot).
- Never hand the scheduler an item whose start has passed: the C6 controller hung in its queue walk (on the bench);
  the C3 asserts instead (`sch_prog.c` 555/560/563, `sch_arb.c` 602).
- Raw RX items are not reported back by the stock interrupt on the C6; on the C3 the frame callback does report them
  (EOF/RX/SKIP irq types via `frm_cbk`), but an item that never runs leaves bookkeeping behind (ET ring, arbiter list).

---

## 7. Over-the-Air and Library Verification (2026-12-05)

Hardware: an ESP32-C3 board (ESP-IDF v5.5.5), `components/softbr_a2dp/port/rwbt/br_c3_radio.c` and an inquiry probe firmware (not included).

- **TX over the air (an ESP32-S3 used as an SDR, 16 MS/s I/Q)**:
  - **Odd-MHz tuning**: the C3 transmits on 2403 MHz (odd 1 MHz channel, `k = 1`) as requested, confirming odd-MHz TX.
  - **Modulation**: deviation is about +-260 kHz (BLE-like, modulation index about 0.5 vs Classic nominal 0.32). The C6 reference also runs at factory BLE modulation and connected to headphones on the bench, so this is not a blocker by itself.
  - **Carrier offset**: about +80 kHz against the SDR's own crystal (+120 kHz relative to another device seen in the same captures).
  - **SDR capture artifact**: that SDR inserts spikes every 16 us (its 256-sample DMA boundary at 16 MS/s), which must be ignored when measuring deviation.
- **RX over the air (against C6 Soft-BR)**:
  - With an ESP32-C6 running Soft-BR GIAC inquiry nearby, the C3 listening for the GIAC access address (low 32 bits of the sync word, `0x331a3ae2`) received 251 ID packets in one round over the 32 inquiry frequencies, on 12 of them, mostly odd MHz (2429, 2433, 2435, 2441, 2447, 2453, 2455, 2471, 2473, 2477 MHz), RSSI -33 to -42 dBm.
  - Confirms odd-MHz RX and that the C3 BLE correlator locks onto a Classic sync word's low 32 bits. Caveat: the transmitter was Soft-BR on a C6, not a commercial Classic chip.
- **Full library run**:
  - `components/softbr_a2dp` (`examples/a2dp_tone`) runs on the C3 through init, host ping answered by the engine, and inquiry through the arbiter, with 0 devices found (none were discoverable at the time; the C6 running the same example found 0 too).

## ET programming limits (sch_prog.c 555/560/563), 2026-12-05

Disassembly of `r_sch_prog_push` (C3 ROM `esp32c3_rev3_rom.elf`, 0x40030df6..):

- `sch_prog_env` (0x3fcdfaa0) holds a 16-entry software ring of 16-byte entries; byte 256 = `curr`, byte 257 = `next`.
  Outstanding entries = `(next - curr) & 15`.
- 0x40030e1a..0x40030e5c, **line 555**: the new item's `time_hs` (params +4) equals the previous ring entry's time
  (`entries[(next - 1) & 15]`): two entries in the same half-slot.
- 0x40030e5e..0x40030e96, **line 560**, params (`curr`, `next`): the hardware ET entry about to be reused
  (EM ET base via `r_plf_funcs_p[188/4]` + `next * 16`, status = halfword bits 5:3) still has status 1 (active).
- 0x40030e98..0x40030eea, **line 563**, params (status of ET[next-2], status of ET[next-1]): asserted when
  outstanding >= 14 (`bgeu 13, s7` skips it otherwise), i.e. the ring looks nearly full.

C3 with 2 or 3 pairs in flight (CONFIG_SOFTBR_RW_POOL_PAIRS 2/3) printed 563 (0, 0) twice, then 560 (3, 3): the
entries counted as outstanding had status 0 (already finished), and then `curr == next` while the hardware entry was
still active. Reading: `curr` ran ahead of `next` (wrapping to 14 or 15 "outstanding"), so the ROM processed more
end/skip interrupts than entries were pushed. Likely cause (not yet proven): with two or more entries queued, an
abort of the running test-format item (or an entry whose start passed) makes the baseband report an extra end/skip
for a neighbouring entry. With one pair every entry is alone in the ET and the count stays right (thousands of items,
0 errors). Since then the schedule trace (`CONFIG_SOFTBR_RW_PROG_TRACE`) records the ring state and each callback per
entry and dumps them at the first controller assert, and 2 pairs ran with 0 baseband errors on 2026-12-09 (section 8).

### How curr advances (libbtdm_app.a sch_prog.o, IDF v5.5.5), 2026-12-05

The controller library links its own `sch_prog.o` (`r_sch_prog_end_isr_handler`, `r_sch_prog_skip_isr`, ...; its own
push asserts at lines 503/585, so the 555/560/563 we hit come from the ROM push that `r_ip_funcs_p` slot 0x6c8 calls).
Ring entry (16 bytes): word 0 time, word 4 `frm_cbk`, word 8 `dummy`, byte 12 valid.

- `r_sch_prog_end_isr_handler`: looks only at `entries[curr]` and its ET status (`ET[curr]` bits 5:3). Status 3, 4 or
  5 (ended; 4 = aborted, passed to `frm_cbk` as irq type 1): calls `frm_cbk(time, dummy, status == 4)`, clears
  valid, `nb--`, then moves `curr` forward to the next valid entry, stopping at `next`. Any other status: nothing.
  Asserts 198 (`nb == 0`), 201 (entry not valid), 227 (no callback).
- `r_sch_prog_skip_isr`: walks from `curr` to `next`, and for every valid entry with ET status 6 (skipped) calls
  `frm_cbk(time, dummy, 4)`, clears it, `nb--`, and moves `curr` past it only if it was at `curr`. If it reaches
  `next` with `nb == 1`, it sets `next = curr + 1`.

ET status values (bits 5:3), from the C3 self-test dumps (`dump_et_state`): 1 right after a push (programmed,
waiting to start), 2 while an endless test item is on air, 6 skipped; the end ISR takes 3..5 as ended (4 = aborted).

So `curr` cannot pass `next`; it stops at an entry that never ends or never starts, and every later push adds to
`next - curr` until 563 (outstanding >= 14; params 0, 0: the two newest ET slots read idle), then `next` wraps onto the
stuck entry: 560 (3, 3), i.e. ET[3] still programmed (status 1), never started. Two ways two pairs can get there,
neither possible with one pair (the next pair is pushed only after the previous one reported):

1. The pool's test-format items end only by our abort, and an abort ends whatever is on air at that moment. If an
   item starts late (the one before it ran over), the abort timed from its planned start misses it and it runs on.
2. If an RX item's abort comes late (ISR latency) and it is still on air when the next pair's TX should start, the
   baseband raises EVT_SCHDL_ENTRY_ERROR (0x00400020, "invalid timing on two consecutive ET entries", seen on the
   C3; `err_filter` counts it instead of asserting) and may never start that entry.

Change (br_c3_radio.c `end_tmr_cb`): after an item's deadline the ISR finds its ring entry by `dummy`, reads its ET
status, and aborts again every 150 us while it is on air (2) or still waiting (1) behind something that is; it waits
while the entry has ended with its callback pending (3..6) and gives up after 30 ms. `diag_text` shows the repeat
count (`reabort`) and the baseband error bits (`err N (bits ...)`), so a 2-pair run tells the two cases apart. One pair: the
first abort ends the item as before. 2 pairs later ran on hardware with 0 baseband errors (section 8).

## 8. TX payload: format 28 never sends the EM buffer (2026-12-09)

Section 7's TX check covered frequency, deviation and carrier offset only. Decoding the packets with the S3 SDR (find the access address, read header, length and payload) showed that every TX item in format 28
(the DTM TX format) put a hardware pattern on air instead of the EM TX buffer, so no Classic packet the library
built ever went out: IDs carried the lead and the first 40 sync bits as zeros, and no headset could answer.

- **What the hardware sends in format 28**: the payload pattern follows the low bits of the PDU header byte in the
  TX descriptor, not the buffer it points at. Header 0x00: PRBS9 (`ff c1 fb e8 4c 90 72 8b ...`, the standard DTM
  PRBS9); 0x05: all zeros; 0x08 and 0xAA: 0xAA bytes. `RFTESTCNTL` bit 12 (`TXPLDSRC`) read back as 0 made no
  difference, nor did `INFINITETX`. The header byte, length, access address and CRC are sent as programmed.
- **What the ROM's DTM does**: HCI LE Transmitter Test with pattern 1 (`11110000`) sends `0f 0f ...` correctly: the
  ROM sets header 0x01 (its pattern type) with length 16; CS0 `001c 0000 1000 ... 4129 7176 5555 0055 0000 0011
  000b 0014 1400`; `RFTESTCNTL` 0x800; TXDESC `0000 1001 <buf>`; the buffer holds `f0 f0 ...` (LSB first on air).
  So the ROM gets its pattern from the header byte too; it never needs an arbitrary buffer.
- **Format 2 (BLE master connection event) sends the buffer byte for byte**: a beacon with header 0x02 and payload
  `00 ff 00 ff f0 f0 0f 0f 33 33 cc cc 12 34 56 78` decoded exactly, header and length unchanged. Format 3 put
  nothing decodable on air. Both formats 2 and 3 report an RX phase after the TX (`irq 0x5`); the end abort (TX end
  plus 20 us) stops it before the next item.
- **Change**: `setup_tx_slot_locked` programs TX items as format 2 again (RX items stay format 29). With it the SDR
  decodes the sync word of a pair of commercial headphones (from their LAP) at distance 0 over all 64 bits in the C3's
  page IDs, including the 24 bits carried by the steered CRC; 2 pairs run with 0 baseband errors.
- **Result**: the C3 paged those headphones as soon as they were switched on, paired (bond saved in NVS),
  configured A2DP and reported connected, through the stock arbiter, on 2026-12-09.
