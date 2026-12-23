# ESP32-C6 controller: slave reply timing, RX length and the sample recorder

Static analysis of the closed-source ESP32-C6 BLE controller and PHY libraries, made for the softbr-a2dp slave role
(page scan, inquiry scan, connected slave) and for receiving long master packets. No hardware was used.

Sources (ESP-IDF v5.5.5):

- `~/.espressif/v5.5.5/esp-idf/components/bt/controller/lib_esp32c6/esp32c6-bt-lib/esp32c6/libble_app.a` (the
  controller, objects `*.c.o`)
- `~/.espressif/v5.5.5/esp-idf/components/esp_phy/lib/esp32c6/{libphy,librftest,libbttestmode,libbtbb}.a`
- `~/.espressif/tools/esp-rom-elfs/20241011/esp32c6_rev0_rom.elf`. It holds PHY and btbb helpers only and no `r_ble_*`
  link-layer code, so everything below comes from the libraries.
- Open headers in the same IDF tree, only where they name a register (`soc/esp32c6`, `ieee802154`,
  `esp_hw_support/modem_clock.c`, `bt/controller/esp32c6/bt.c`).

Evidence is written `object:function+offset`, where the offset is a hex offset into the function as printed by
`riscv32-esp-elf-objdump -dr`. Every claim carries a confidence tag:

- **[code]**: read directly from the disassembly or from an open header.
- **[likely]**: an inference from the code that a probe should still confirm.
- **[probe]**: cannot be settled statically. Section 11 gives the experiment.

Notation:

- Times are in us on the BLE clock `0x600a1924`, which counts 1 us per tick. `r_os_cputime_usecs_to_ticks` and its
  inverse are identities [code].
- **P** is the start of the master's Classic packet, at its first preamble bit.
- **S** is the RX time stamp at RX buffer header +16. `ble_phy.c.o:r_ble_phy_get_actual_tx_time` subtracts rxaddrdelay
  and pkt_start_off from that stamp, so at 1M it is the end of the access address plus 4 [code].
- In the adapter's DIRECT_AA layout the BLE access address is the first 32 bits of the sync word. Then S = P + 40
  (4 preamble bits + 32 address bits + 4) [likely].
- **L** is the byte the baseband takes as the PDU length. In DIRECT_AA it is sync word bits 40..47, which are fixed for
  each LAP.

---

## 0. Summary for the adapter

1. **Scheduler lead.** `ble_lll_sched_env` byte 0 is 41 (ramp-up) + 50 (padding) = **91 us** [code]. It is 111 with
   CCA, or 91 + w with a CCA window w. The adapter's fallback of 192 should be 91.
2. **Insert deadline.** The scheduler refuses an item when `sch[11] - now <= 100` [code].
   - 100 us is `priv_config_opts+44`. It becomes 500 when `CONFIG_BT_CTRL_RUN_IN_FLASH_ONLY` is set.
   - The setter is `r_priv_sdk_config_insert_proc_time_set(uint16_t us)`.
   - `BR_INSERT_MIN_US = 40` is below this limit, so items 40..100 us ahead are refused. Use at least 110, or lower the
     limit with the setter (P1).
3. **Hardware trigger.** The hardware starts an item at word 2 (`sch+8`) = `sch[11] + 50 + sch[52]` [code].
   - It fetches the item 35 us earlier (`0x600a1908` byte 1 = 0x23) [code].
   - The first TX bit goes on air at `sch[11] + 95` [likely].
   - Item words, link-state words and the TX descriptor must be final by **word2 - 41** [likely].
4. **Fast reply path.** `ble_single_tx_rx_transition` shows the fastest path Espressif uses itself:
   `r_ble_phy_disable()`, then `*(0x600a18fc) = next & 0xFFFFF`, then `r_ble_lll_sched_run()`, with at least
   **58 us** before the new item's word 2 [code]. This gives a reply deadline of **P + 518**. The normal insert path
   gives **P + 426** (section 3.6).
5. **Interrupt at packet end.** Call
   `ble_status_check_phy_info_enable(1, word6_default, BIT(3), save_cb, NULL)`, clear bit 3 in the item's `sch[6]`, and
   set bit 3 of `0x600a1304` again after every `r_ble_lll_sched_run()` [code for the API; likely that bit 3 is END for
   timeline items].
6. **RX end time.** A BLE-format reception ends at **P + 80 + 8L** [likely]. A reply driven from the END interrupt works
   for L up to about 40 (normal path) or 52 (fast path). The adapter can move the length byte by picking which 32 bits
   of the 64-bit sync word serve as the access address (section 3.6).
7. **Back-to-back items.** Espressif's own rule is `prev.sch[12] <= next.sch[11]`, which is RX hardware end at least
   95 us before the next TX's first bit [likely]. A TX "silently dropped" after an RX happens when the RX has synced and
   its length byte carries it past the TX trigger: the hardware marks the TX skipped (`sch[10]` bit 30) [likely].
8. **Short sync window.** `sch[7] = 255` means a sync search of about 16 us, not 255 us. The upper half-word is the
   16 MHz divider, so `0x000F0000 | N` means N us [likely]. An 11.25 ms page-scan window fits in one item:
   `0x000F2BF2` [code for the encoding].
9. **Fixed-length receive.** The BT MAC has a second register face, an nRF52840-style RADIO block. Espressif's RF test
   code programs it directly, including PCNF0, PCNF1 (MAXLEN and STATLEN), SHORTS and events [code]. This is the only
   lead found towards a fixed-length receive regardless of the length byte (LFLEN = 0, STATLEN = N), and towards a
   hardware RX-to-TX turnaround (TIFS, DISABLED_TXEN) [probe P9, P10].
10. **Sample recorder.** It is driven by `0x600a9004` (control), `0x600a9008` (source and count) and `0x600a9014`
    (lane fields). It writes 32-bit words (I bits 0..9, Q bits 10..19) to HP SRAM bank 2 at **0x40840000**, which is
    handed over through `0x60095004` bits 8..11 = 4 [code].
    - Its BT source (8) starts a BLE receive itself, so Espressif records I/Q while the BLE receiver runs [code].
    - The controller never touches the recorder's registers [code].
    - Reserve 0x40840000..0x4085FFFF and enable the dump clock (`0x600a9804` bit 31) by hand [likely].
11. **Stopping the radio.** `r_ble_phy_disable()` stops the radio, but leaves INT0 enabled only for bit 15, leaves INT1
    disabled, and does not restart the queue [code]. `collect_rx_slot` must restart the queue (`0x600a18fc` = next item,
    then `r_ble_lll_sched_run()`) or the remaining items and the interrupts stay off.

---

## 1. Hardware map

### 1.1 The BT MAC at 0x600a1000 has an nRF52-style RADIO register face

`libbttestmode.a:ble_tx_rx_test.o` runs the radio without the controller. It asserts
`"RADIO->STATE == RADIO_STATE_STATE_Disabled"` (`ble_tx_init+0x5c..0x82`, a name from Nordic's device headers). The
register offsets it uses are those of the nRF52840 RADIO peripheral [code for offsets and values; likely for the nRF
meaning of each field]:

| Offset | nRF52 name | Use in `ble_tx_rx_test.o` |
|---|---|---|
| 0x000 | TASKS_TXEN | `ble_tx_start+0x28` writes 1 |
| 0x004 | TASKS_RXEN | `ble_rx_start+0x1c` writes 1 |
| 0x010 | TASKS_DISABLE | `ble_wait_disable+0x24`, `ble_rx_stop+0x36` |
| 0x100 | EVENTS_READY | `ble_tx_check_status+0x26` |
| 0x10c | EVENTS_END | cleared in `ble_rx_start+0x8`, polled in `ble_tx_check_status+0x14` |
| 0x110 | EVENTS_DISABLED | `ble_rx_check_status+0x4` |
| 0x130 / 0x134 | EVENTS_CRCOK / EVENTS_CRCERROR | `ble_rx_check_status+0xe..0x30`. The controller also clears 0x134 (`ble_phy.c.o:r_ble_phy_monitor_bb_sync+0x22`). |
| 0x200 | SHORTS | RX 0x13 = READY_START, END_DISABLE, ADDRESS_RSSISTART. TX 0x03, or 0x21 = READY_START, END_START for continuous TX (`ble_tx_start+0x16..0x1e`, `ble_rx_start+0x14`). |
| 0x508 | FREQUENCY | 2402 + value MHz, from table `ch_map2` |
| 0x50c | TXPOWER | at most 15 |
| 0x510 | MODE | `RADIO_MODE_DEFINE` = {0, 3, 4, 5, 6}: nRF Ble_1Mbit = 3, Ble_2Mbit = 4, Ble_LR125Kbit = 5, Ble_LR500Kbit = 6 |
| 0x514 | PCNF0 | `PACKAGE_CFG_DEFINE` = {0, 0x00100108, 0x01100108, 0x63900108, 0x63900108}: LFLEN 8, S0LEN 1, S1INCL 1, PLEN 8/16 bit/LongRange, CILEN 2, TERMLEN 3. These are the nRF52840 BLE settings bit for bit. |
| 0x518 | PCNF1 | 0x000300FF: MAXLEN 255, STATLEN 0, BALEN 3, WHITEEN 0 |
| 0x51c / 0x524 | BASE0 / PREFIX0 | 0x76412900 / 0x71, so access address 0x71764129 |
| 0x52c / 0x530 | TXADDRESS / RXADDRESSES | 0 / 1 |
| 0x534 | CRCCNF | 0x103: LEN 3, SKIPADDR |
| 0x538 | CRCPOLY | 0x65B. The controller writes the same value (`r_ble_phy_init_registers+0x94`). |
| 0x53c | CRCINIT | 0x555555 |
| 0x548 | RSSISAMPLE | read in `ble_rx_a_frame+0x5c` |
| 0x550 | STATE | must be 0 (Disabled) before TX/RX. The controller reads bits 8..11 (`r_ble_lll_sched_get_realtime_info+0x70`). |
| 0x554 | DATAWHITEIV | channel \| 0x40, as on nRF |

The packet pointers are not at the nRF offset 0x504. They are at `0x600a1830` (TX) and `0x600a1834` (RX)
(`ble_tx_init+0x44`, `ble_rx_init+0x30`). `ble_rx_init+0x16..0x22` fills the RX buffer with 0x55 before receiving.

nRF52 also has these fields, which matter here: TIFS (0x544), the bit counter BCC (0x560) with EVENTS_BCMATCH (0x128),
EVENTS_ADDRESS (0x104), EVENTS_PAYLOAD (0x108), and the SHORTS DISABLED_TXEN (bit 2) and ADDRESS_BCSTART (bit 6).

- None of the five libraries writes `0x600a1544` or `0x600a1560` [code].
- Whether these fields exist on the C6 is [probe P9, P10].
- In this face the controller uses only CRCPOLY, the 0x134 clear and STATE. It drives the radio through the timeline
  block in 1.2 [code, cross-reference of `libble_app.a`].

### 1.2 Timeline block (what the controller uses)

| Address | Meaning | Evidence |
|---|---|---|
| 0x600a1028 | START task: run the timeline from CUR | `ble_lll_sched.c.o:r_ble_lll_sched_run+0x8c` [code] |
| 0x600a102c | STOP task | `ble_phy.c.o:r_ble_phy_disable+0xec`, `ble_hw_rst.c.o:ble_hw_rst_link_info_get+0x80` [code] |
| 0x600a18fc | item to start (CUR), 20-bit offset from 0x40800000 | `r_ble_lll_sched_insertion_end`, `ble_single_tx_rx_transition+0x148` [code] |
| 0x600a1900 | current item: bits 0..19 offset; bit 31 active; bit 29 executing; bit 30 meaning unknown | `ble_hw_rst_link_info_get+0x4c..0x76`, `update_cur_entry+0x5e` [code] |
| 0x600a1904 | next item, already fetched by the hardware | `ble_hw_rst_link_info_get+0x32` [code] |
| 0x600a1908 | byte 0 = 15, byte 1 = 0x23 (35 us prefetch lead) | `r_ble_phy_init_registers+0x274..0x292` [code value, likely meaning] |
| 0x600a190c | execution lock: bits 0..19 item, bit 31 lock, bit 30 busy | `r_ble_lll_sched_execution_lock+0xa..0x52` [code] |
| 0x600a1924 | BLE clock, 1 us | [code] |
| 0x600a1938 | latched END time of the last packet (TX or RX) | `ble_single.c.o:ble_single_tx_rx_transition+0xba, +0x1ea` [likely] |
| 0x600a1940 | `priv_config_opts+64` (2000) | `r_ble_phy_init_registers+0x16a` [code value] |
| 0x600a194c | low nibble 10 | `r_ble_phy_init_registers+0x266..0x270` [code value] |
| 0x600a1950 / 1954 / 1958 / 195c | rxaddrdelay / rxenddelay / txenddelay / txdelay, one byte per PHY | `r_ble_phy_init_registers+0x16e..0x254` [code] |
| 0x600a1960 / 1964 | live TX / RX buffer-header pointers (bit 20 = ready flag) | `ble_hw_rst_soft_lc_wb+0x1c..0x50, +0xb2..0xd4` [code] |
| 0x600a1650 | byte 0 TX ramp, byte 2 RX ramp, both = opts16 - 1 = 40 | `r_ble_phy_init_registers+0x48..0x70`, `r_ble_phy_ramup_time_set` [code] |
| 0x600a1b00 / 1b04 | diagnostic select / read (0xaf95 = state machine used by phy_disable) | `r_ble_phy_disable`, `r_ble_phy_hw_state_check+0x7e..0x96` [code] |
| 0x600a1b20 / 1b24 | MAC memory window: 0x80000100 / 0xFFFFF (all of HP SRAM) | `r_ble_phy_init_registers+0x2d6..0x2f4` [code value, likely meaning] |

Delay tables in `ble_phy` rodata are indexed 0 = S8, 1 = 1M, 2 = 2M, 3 = S2 [code]:

| Table | S8 | 1M | 2M | S2 |
|---|---:|---:|---:|---:|
| pkt_start_off | 336 | 40 | 24 | 336 |
| rxaddrdelay | 0x44 | 4 | 3 | 0x44 |
| rxenddelay | 10 | 4 | 4 | 15 |
| txdelay | 4 | 4 | 3 | 4 |
| txenddelay | 4 | 4 | 3 | 4 |

### 1.3 Interrupts

Registers [code]:

- INT0: enable `0x600a1304`, clear `0x600a1308`, status `0x600a130c`.
- INT1: enable `0x600a1314`, clear `0x600a1318`, status `0x600a131c`.

INT0 bits [code, named through `ble_random_mode.c.o:ble_random_mode_proc_phy_info_isr` and the `*_isr_happened`
getters]:

| Bit | Name |
|---|---|
| 0 | ready |
| 3 | event END (packet end) |
| 10 | crcerr |
| 15 | error |
| 21 | tlend (item end) |
| 27 | txcnt |
| 28 | rxcnt |

Bits 1 and 2 are enabled nowhere and named nowhere. By the nRF analogy they would be ADDRESS and PAYLOAD, but bit 10
does not follow the nRF layout, so this is only a hint [probe P7].

INT1 bits [code]: 3 = timeline idle, 7 = fatal (assert 632), 8 = memory violation (assert 610).

`r_ble_lll_sched_run` enables INT1 bits 3, 7 and 8 and INT0 bits 15, 21, 27 and 28, plus INT0 bit 3 in single-simulate
mode. It then writes START [code].

### 1.4 Timer and event matrix

The ETM at `0x600a8800` has the same layout as the 802.15.4 ETM in the open `ieee802154_reg.h` [code]:

- CHEN at +0x0, CHENSET at +0x4, CHENCLR at +0x8.
- Channel n event at +0x18+8n and task at +0x1c+8n.
- The open 802.15.4 IDs are events 58/59 (timer overflow) and tasks 64/65/68 (ED/RX/TX start).

The controller sets these channels [code]:

| Channel | Event, task | Where |
|---|---|---|
| 0 | 8, 20 | `r_ble_phy_init_registers+0x350..0x35a` |
| 3 | 50, 15 | `r_ble_phy_init_registers+0x2c0..0x2ca` |
| 8 | 23, 20 | `r_ble_phy_init_registers+0x340..0x348` |
| 7 | 20, 40 | `ble_hw_rst.c.o:ble_hw_rst_init+0x1a..0x24` |
| 9 | 35, 17 | `ble_hw_rst.c.o:ble_hw_rst_init+0x46..0x6c` |

A second BLE timer sits at `0x600a84e0..0x600a8534` [code, `ble_hw_rst_ble_timer_*`]:

- Tasks: stop `0x600a84e4`, clear `0x600a84ec`, capture `0x600a84f4`.
- Prescaler `0x600a8518`, compare `0x600a8520`, compare enable `0x600a851c` bit 17, capture `0x600a8524`, compare event
  `0x600a8534`.

Timeline items do not use this timer. It serves sleep and baseband reset [code]. No event or task ID of the BLE radio is
named anywhere [probe].

---

## 2. Schedule item and link state as used here

Schedule item (`sch`, 72 bytes):

| Word (byte) | Meaning | Confidence |
|---|---|---|
| 0 (+0) | bits 0..19 next item offset (hardware list); bit 20 TX (1) / RX (0); bit 21 set by default; bit 22 open-ended RX (DTM RX, adapter RX), exempt from the late checks in `recycle_sch_in_task+0x9c`, `r_ble_lll_sched_check_remaining_entries+0x64` and `check_overlap` | code |
| 1 (+4) | bits 0..19 link-state offset; bits 20..23 hardware role: 0 single TX or RX, 1 central, 2 peripheral (`ble_lll_conn.c.o:r_ble_lll_conn_alloc_memory+0x16a..0x19e`) | code |
| 2 (+8) | hardware trigger time | code (written), likely (meaning) |
| 3 (+12) | hardware end time = `sch[12]` unless byte +55 bit 3 is set | code |
| 5 (+20) | low byte: priority nibbles [7:4] and [3:0]. The adapter uses 0x7F, connections `prio \| 0x70`, DTM 0x03. | code |
| 6 (+24) | per-item interrupt mask, 1 = masked, INT0 bit numbers. The default comes from `ble_lll_module_env+20`. | likely |
| 7 (+28) | sync window: low u16 = count, high u16 = divider from 16 MHz, (16 << n) - 1 | likely (from `r_ble_lll_conn_slave_new+0x9c..0xba, +0x1aa..0x2d6`) |
| 9 (+36) | copy of `sch[11]` | code |
| 10 (+40) | bit 13 set at insert and cleared when the hardware runs the item; bit 30 skipped by the hardware | code (bit 13), likely (bit 30) |
| 11 (+44) / 12 (+48) | software start / end; overlap is checked on these | code |
| +52 byte | extra offset added to word 2 | code |
| +53 / +55 byte | type (5 = DTM/raw) / flags | code |
| +64 | completion callback `(sch, ls, sm_num)` | code |

Link state (`ls`, 120 bytes):

| Field | Meaning | Confidence |
|---|---|---|
| ls[0] | bits 0..19 TX buffer-header offset, bits 20..27 TX maximum length | code |
| ls[2] | bits 0..19 RX buffer-header offset, bits 20..27 RX maximum length | code |
| ls[5] | bit 26 TX ready, bit 27 RX ready | code |
| ls[9] | CRC init | code |
| ls[12] | access address | code |
| ls+44 | maximum event duration in us (`interval * 1250 - 200` for a peripheral, 0 for DTM RX) | code |
| ls[3] bits 20..23 and 24..27 (ls+12) | both set from `ble_ll_conn_env` byte 69 & 15 (`r_ble_lll_conn_reset_link_state+0x178..0x19a`). These look like packet-count limits for txcnt/rxcnt, not byte counts. | likely |

`ble_hw_rst_soft_lc_wb+0x80..0xd4` is software doing the hardware's end-of-item write-back by hand [code]:

- `ls[0]` low 20 bits come from `0x600a1960`.
- `ls[2]` low 20 bits come from `0x600a1964`.
- `ls[5]` bits 26/27 come from the bit-20 flags of those two registers.

So while an item runs, the hardware works on copies of these link-state words [likely].

---

## 3. Question 1: slave reply timing

### 3.1 The scheduler lead (`ble_lll_sched_env` byte 0)

`ble_lll_sched.c.o:r_ble_lll_sched_update_sched_offset+0x0..0x36` computes
`env[0] = opts16 + opts18 + (ble_ll_env[40] - 1)` and stores it as a byte [code]. The parts:

- `ble_ll_env[40]` is `r_ble_lll_calc_us_convert_tick_unit()` = 1.
- opts16 is 40 in `priv_config_opts_ro`. `r_ble_controller_init+0xa4` raises it to 41.
- opts18 = 50.
- The lead is therefore **91** [code].
- `r_esp_ble_set_cca_enable(1)` sets opts16 = 61, giving 111. `r_esp_ble_set_cca_window(us)` sets opts16 = 41 + us
  (us <= 108) [code].

What the parts mean:

- opts16 is the radio ramp-up, written as opts16 - 1 = 40 into `0x600a1650` [code].
- opts18 (50) is padding between the software start `sch[11]` and the hardware trigger. It matches the 50 us
  write-back estimate of `r_ble_lll_sched_get_write_back_time` (50, or 55 + 5 per further queued item) [likely].

Smallest safe value. The lead is only arithmetic that turns an air time into `sch[11]`; the hardware never reads it. Two
things actually limit the adapter:

- The insert deadline (3.3).
- The ramp-up. The RF test code uses ramps of 50 and 70 (`rftest phy_test.o:phy_check_rssi_1m+0x44..0x66`), and
  `bt_lc_tx_on_delay` can write any value. Going below 40 is [probe P2] and is not needed.

### 3.2 What arms the radio

- Software writes the item to `0x600a18fc` and 1 to START `0x600a1028` (`r_ble_lll_sched_run`) [code].
- The hardware follows the word-0 chain. It compares the BLE clock with word 2 and fetches each item 35 us before its
  word 2 [likely: the constant 0x23 is in `0x600a1908`, and the same 35 is subtracted in
  `r_ble_lll_sched_unlock_safely+0x42` and `recycle_sch_in_task`].
- `r_ble_lll_sched_insert_forcibly+0x2c..0x5a` writes [code]:
  - word 2 = `sch[11] + opts18 (50) + byte sch+52`;
  - word 3 = `sch[12]`;
  - word 9 = `sch[11]`.
- DTM is the exception: it writes word 2 = `sch[11]` directly and leaves word 3 alone (`dtm_hal.c.o:dtm_hal_schedEvent+0x154`)
  [code].
- The radio turns on at word 2. The first TX bit is on air at word 2 + 41 (ramp) + txdelay (4 at 1M) = **`sch[11] + 95`**
  for an item with byte +52 = 0 [likely, P1].
- The adapter puts `sch[11] = air - lead`, so its packets would go out about 4 us after the intended air time [likely,
  P1].
- No timer compare or ETM channel takes part [code].

### 3.3 Deadlines after insertion

Insert. The scheduler refuses an item (-2) when `now + opts44 >= sch[11]` [code]:

- Evidence: `r_ble_lll_sched_check_overlap+0x24..0x40` and `remove_overtime_entries+0x10..0x2e`.
- opts44 is **100** by default. `bt.c` calls `esp_ble_controller_flash_only_param_config()` under
  `CONFIG_BT_CTRL_RUN_IN_FLASH_ONLY`, which sets it to 500.
- `r_priv_sdk_config_insert_proc_time_set(uint16_t us)` stores at opts+44 (`controller_config.c.o`, 4 instructions).
- Behind a running item (`insertion_begin` rc 2) the item also needs `now + write_back_time < sch[11]`.
- Latest insert for a first TX bit at T: **T - 195** with the defaults [likely].

Changing an inserted item. The hardware fetches it at word 2 - 35. `r_ble_lll_sched_unlock_safely` busy-waits when
`word2 - 35 - now` is in (0, 6] and asserts (line 821) once that point has passed [code]. So:

- Item words, `ls` words and the TX buffer header must be final by **word2 - 41 = T - 86** [likely].
- Once the item has started, `ls[0]` and `ls[2]` live in `0x600a1960/1964` and are written back at its end, so a write
  to them during the item can be lost [likely].
- How late the TX payload bytes themselves may change (the DMA reads them on air) is [probe P3].

### 3.4 Removing a queued item, and where the hang comes from

`r_ble_lll_sched_deletion_begin` / `r_ble_lll_sched_deletion_end` [code]:

- The head item is running: deletion_begin calls `r_ble_phy_disable()` and returns 1. `deletion_end(1, next)` writes
  CUR = next and calls `r_ble_lll_sched_run()`.
- The item is the hardware's NEXT (`0x600a1904`): deletion_begin takes the execution lock on CUR and returns 2.
- The item has already run: it returns -1.

The adapter's `r_ble_lll_sched_delete_by_sm_num_and_type` goes through these paths. It is safe while `word2 - now > 41`
plus the time of the call itself, inside a critical section [likely].

Two places in the code wait forever:

- `delete_by_sm_num_and_type+0x5c..0x64` walks word 0 until it is 0. A cyclic list, for example an item linked twice,
  never ends [code].
- `r_ble_lll_sched_execution_lock+0xa..0x52` and `update_cur_entry+0x16..0xfc` poll `0x600a190c` bit 30 with no
  timeout (1502 polls, an ECB dummy, then again) [code].

The adapter saw a hang with a 3-slot TX item inserted 1000 us late. It fits the second path: an item whose word 2 has
passed never lets the lock clear. Which of the two it is, is [probe P4].

### 3.5 How the BLE peripheral gets its 150 us

- A connection uses one item per event, with role 2 in word 1, and schedules no separate TX item for the reply [code].
  So the baseband does RX, T_IFS and TX by itself [likely].
- No code in `libble_app.a` writes 150 to a register [code]. The candidates for the inter-frame time are:
  - `0x600a1908` byte 0 (15);
  - `0x600a194c` low nibble (10);
  - `0x600a1a0c` (0x00C800C8);
  - `0x600a1940` (2000).
  Their meaning is [probe P5].
- The single-step test mode (role 0, one TX or RX per item) does T_IFS in software, from the ISR, in
  `ble_single.c.o:ble_single_tx_rx_transition(sch, next, type)` [code]:
  - type 2, RX to TX: word 2 = `[0x600a1938] + 150 - opts16 - txtable - rxtable` (+0x1ea..0x232);
  - type 1, TX to RX: word 2 = `[0x600a1938] + 140 - opts16 + table` (+0xba..0x102);
  - type 4: word 2 = now + 88 (+0x19e);
  - it requires word 2 - now >= 58, and 58 us between consecutive word 2 values (+0xea, +0x1a8, +0x21e, +0x232);
  - it then calls `r_ble_phy_disable()`, writes `0x600a18fc = sch & 0xFFFFF` and calls `r_ble_lll_sched_run()`
    (+0x110..0x150).
- No hardware mode was found that transmits at a fixed time after the START of a received packet.
- Role 2 answers at END + T_IFS. Because L is fixed per LAP, END is a fixed time after P, so role 2 would give a fixed
  reply time only if T_IFS can be set to several hundred us [probe P5].
- The nRF-style TIFS plus DISABLED_TXEN in direct mode is the other candidate [probe P10].

### 3.6 Reply budget for a Classic slave (1M, DIRECT_AA, normal priority)

A BLE-format reception reads a header byte, the length byte L, L bytes and a 3-byte CRC after the access address. It
therefore ends at **END = P + 36 + 8 (5 + L) + 4 = P + 80 + 8L** [likely].

| Event | Time |
|---|---|
| Master packet start | P |
| Access address matched, stamp written | S = P + 40 |
| Classic access code and header complete (72 + 54 bits) | P + 126 |
| END of the BLE reception | P + 80 + 8L |
| Latest normal insert of the reply (opts44 = 100) | P + 426 = S + 386 |
| Latest start through the fast path (58 us before word 2) | P + 518 = S + 478 |
| Reply item word 2 | P + 576 = S + 536 |
| Reply BLE preamble / Classic preamble on air | P + 621 / P + 625 |
| After a 3-slot master packet | add 1250 to the last four rows |

A reply started from the END interrupt therefore needs `80 + 8L + interrupt latency + insert time <= 426` (normal
path) or `<= 518` (fast path). That is L up to about 40 or 52 [likely].

- An ID packet (68 bits) or a POLL/NULL (126 bits) is complete long before that.
- L is set by the LAP. If the first 32 sync bits give a large L, use bits k..k+31 of the sync word as the access address
  (k = 1..16). This moves the length byte to sync bits 40+k..47+k, still fixed for that LAP. Pick a k that gives
  L >= 7 (so the PDU covers the Classic header) and as small as possible [likely, needs P9-style checking that the
  correlator still locks when the 8 bits before the address are not a BLE preamble].
- Without such a k, use the cap (section 8d) or abort the receive (section 8c).

The other approach is to queue the reply first and pull it back. Queue the 625 us reply TX item before the master's
slot with priority 0x7F. Give the RX item an early `sch[12]`. Delete the TX by about P + 440 when the header says
multi-slot or nothing was received. The rule that a newer item aborts an overrunning one is in 7.2 [likely, P14].

---

## 4. Question 2: the receive interrupt path

- The ISR is `ble_phy.c.o:r_ble_phy_isr`, on interrupt source 4, allocated in `r_ble_phy_init+0x24..0x38` through
  `r_ext_funcs_p[1]` [code].
- It first calls hooks at `ble_phy_module_env + 64, +72, +76` [code].
- It then handles, in this order [code]:
  1. INT0 bit 15;
  2. INT1 bit 8;
  3. INT0 bit 21 through `r_ble_lll_sched_resume_skipped_entry`;
  4. INT1 bit 7;
  5. INT1 bit 3: when `0x600a1900` bit 31 is clear, it clears all status, writes CUR = 0 and calls
     `r_ble_lll_sched_check_remaining_entries`;
  6. bits 21, 28 and 27;
  7. the optional single callback at env+68 (`r_ble_phy_single_proc_cb_set`), whose return >= 0 skips recycling;
  8. `r_ble_lll_recycle_sch_entry`, which posts to the LL task. The task then runs `recycle_sch_in_task`, `pop`,
     `process_dequeued_sch` and finally the callback at `sch+64`.

Why raw type-5 RX items are not reported:

- Nothing in this path filters on type 5 [code].
- An item is held back while it is the software copy of the hardware's current or next item (`env+8` / `env+12`,
  refreshed from `0x600a1900/1904` by `update_cur_entry`; swap branch at
  `r_ble_lll_sched_pop_executed_sch+0x12c..0x16c`) [code].
- An open-ended (bit 22) RX that is the last queued item stays the hardware's current item after its window. No tlend
  and no recycle arrive until another item starts [likely, P6].
- The adapter's `sch[6] |= 0x18000000` masks rxcnt and txcnt, so tlend is the only report left anyway [code].

Getting an interrupt for our own items:

- `ble_status_check.c.o:ble_status_check_phy_info_enable(en, word6_default, int0_mask, save_cb, output_cb)` [code]:
  - stores `word6_default` at `ble_lll_module_env+20`;
  - installs `ble_status_check_phy_info_isr` at `ble_phy_module_env+64`, which runs first in `r_ble_phy_isr`;
  - ORs `int0_mask` into `0x600a1304`.
  The installed ISR clears the masked status bits and tail-calls `save_cb(mask)`. `en = 0` sets the default back to -1
  and removes the hook.
- For an END interrupt, pass `BIT(3)` and clear bit 3 in the item's `sch[6]` [likely, P7].
- `r_ble_phy_disable` keeps only bit 15 of `0x600a1304`, and `r_ble_lll_sched_run` sets its own bits. Set bit 3 again
  after each of them [code].
- `r_ble_phy_single_proc_cb_set(cb)` is the other hook: it is called before recycling and can suppress it [code].
- An interrupt at sync: see 8b.

---

## 5. Question 3: long receive windows (11.25 ms page scan)

- The sync window is item word 7: `0x000F0000 | N` = N us, N <= 65535. Longer windows use a divider of (16 << n) - 1
  [code for the encoding in `r_ble_lll_conn_slave_new+0x1aa..0x2d6`, likely for its meaning].
- **11.25 ms in one item: `sch[7] = 0x000F2BF2`**, with `sch[12] = sch[11] + 11250 + margin` [likely, P8].
- The adapter's `sch[7] = 255` (high half 0) is a search of 255 cycles at 16 MHz, about 16 us, not 255 us [likely]. This
  fits the adapter's own runs, where only the full-window recipe heard packets.
- The hardware end is word 3 = `sch[12]`. Bit 22 makes the receive open-ended, and `ls+44` is 0 in DTM RX [code].
- Chaining windows: `check_overlap` needs `next.sch[11] >= prev.sch[12]` [code]. The receiver of the next window is on
  at `next.sch[11] + 91`, so the smallest listening gap between two chained windows is about **91 us** [likely].
- If the hardware goes idle while entries are still pending, `r_ble_lll_sched_check_remaining_entries` asserts (lines
  1714/1726), unless sdkconfig byte 107 is set [code]. A window that overruns past its successor can trigger this.

---

## 6. Question 4: receiving a fixed or longer byte count

- Timeline items: the length comes from PDU byte 1, capped by `ls[2]` bits 20..27 [code]. `libble_app.a` has no other
  length source:
  - DTM RX uses the normal path with maximum 0xFF (`dtm_hal.c.o`);
  - ISO PDUs (CIS/BIS) use the same 8-bit length;
  - the coded PHYs only change the coding [code, for the absence in these objects].
- The direct-mode face (1.1) has PCNF0 and PCNF1 with LFLEN, S0LEN, S1LEN, MAXLEN and STATLEN, and Espressif programs
  them with the nRF52840 BLE values [code].
  - On nRF52, LFLEN = 0 with STATLEN = N receives exactly N bytes whatever the air bits say, and MAXLEN truncates
    rather than aborts.
  - If the C6 follows this, a fixed-length receive of up to 255 bytes is possible in direct mode, with the controller
    idle [probe P9].
  - The controller never writes PCNF, so schedule items cannot do it [code].
- More than 255 bytes (a DH5 lasts about 2.87 ms, about 359 bytes): no register path found in any of the five
  libraries [code]. The sample recorder (section 9) is the only route.

---

## 7. Question 5: the smallest gap from an RX window to a TX item

### 7.1 What the code says

- `check_overlap` lets a TX item follow an RX item when `rx.sch[12] <= tx.sch[11]` [code]. In air time this means the
  RX hardware end is at least 95 us before the first TX bit: 50 us padding + 41 ramp + 4 [likely]. Espressif's own
  roles queue items this way, so the 50 us padding (opts18) is the write-back allowance.
- An RX that has synced does not stop at word 3. It keeps receiving until its END, up to 255 bytes = 2040 us after the
  length byte. A full-window recipe synced near the end of its window therefore runs far past word 3 [likely; matches
  the adapter's overrun counters].
- If the current item still runs when the next item is due, the hardware marks the next one skipped (`sch[10]` bit 30)
  [likely].
  - `r_ble_lll_sched_resume_skipped_entry`, called on tlend, restarts the skipped item only when the finished item had
    bit 22 and `now + 45 < next.word2` [code].
  - Otherwise the TX never goes on air and no error is raised. This is the "silently dropped TX".
- So the minimum is: RX hardware end (word 3, or the packet END once synced) at least 95 us before the TX's first bit.
  For a synced RX, cap L with `ls[2]` so that END also meets that bound [likely, P13 for the cap].
  `BR_RX_MIN_US = 500` can then drop to the slot need.

### 7.2 Hardware preemption

`ble_random_mode.c.o:ble_random_nxt_tl_abort_cur_tl_check` is Espressif's software model of the hardware rule [code for
the model; likely that the hardware does this, P14]: when `now >= cur.word3` and `now + ramp > next.word2`, the next
item aborts the running one if `next.word5[7:4] < next.word5[3:0]`. The adapter's 0x7F (7 < 15) qualifies.

---

## 8. The extra questions

### 8a. Are received bytes written while the packet is still on air?

- No FIFO depth, DMA burst or "bytes received" counter is configured or read anywhere in `libble_app.a` [code].
- `r_ble_lll_get_rxed_buffer+0x94..0xb8` checks software-written sentinels in the RX buffer: 0xFFFFFF at +12 and 0xFFFF
  at +24. The hardware therefore overwrites those status fields itself [code], probably at the end [likely].
- The RF test code fills the RX buffer with 0x55 before each receive (`ble_rx_init+0x16`) [code].
- Whether payload bytes land one by one during reception, and with what delay, is [probe P11]. The CPU can read the
  buffer at any time, since it is ordinary HP SRAM [code].

### 8b. An interrupt or a time stamp at access-address sync

- No register holding the sync time is read anywhere in `libble_app.a` [code]. The sync time reaches software only
  through the RX buffer stamp at +16, written by the hardware.
- `0x600a1938` is the END time (`ble_single` adds T_IFS to it), not the sync time [likely].
- Candidates for an earlier signal:
  - INT0 bits 1 and 2 [probe P7];
  - nRF EVENTS_ADDRESS `0x600a1104` and EVENTS_PAYLOAD `0x600a1108`, latched in direct mode and perhaps also in timeline
    mode [probe P7];
  - live baseband state in `0x600a1550` bits 8..11 (read by `r_ble_lll_sched_get_realtime_info+0x70`) [code read,
    meaning probe];
  - whether the stamp at +16 is written at sync or at END [probe P11].
- `r_ble_phy_monitor_bb_sync` sets `0x600a1654` byte 2 = 0xB2, that is enable plus 50, clears `0x600a1134` and writes
  `0x600a8810` = bit 17. It looks like a stuck-sync watchdog, not a sync interrupt [likely].

### 8c. Ending a receive mid-packet, and how soon a TX can follow

`r_ble_phy_disable` does the following [code]:

1. Clears ETM channel 3.
2. If the radio is idle, it only clears the interrupt status.
3. Otherwise it keeps only bit 15 in the INT0 enable and sets the INT1 enable to 0.
4. Inside a critical section it selects diagnostic 0xaf95 and polls `0x600a1b04` up to 99 times for a state where
   stopping is safe. On failure it calls `try_restore_state(5)`.
5. It writes STOP (`0x600a102c = 1`).
6. It polls `0x600a1900` bit 31 until clear (up to 65536 polls, then assert 1709).
7. It clears all interrupt status.

It does not re-enable interrupts and does not restart the queue [code]. Restart with `0x600a18fc = next & 0xFFFFF` and
`r_ble_lll_sched_run()`, as `deletion_end` and `ble_single_tx_rx_transition` do [code].

- Cost: a few register polls in the normal case. The exact time is [probe P12].
- A lighter abort, STOP alone and then a poll of `0x600a1900` bit 31, is used only in `ble_hw_rst_link_info_get+0x7a..0x94`.
  There it is followed by a full baseband reset when the stop does not complete within 4097 polls [code]. Use
  `r_ble_phy_disable`.
- After the restart the first TX bit can be on air about 58 + 45 = **103 us** later. The 58 us is Espressif's own
  minimum in `ble_single` [likely, P12].
- Without software in the loop, the preemption rule in 7.2 does the same.

### 8d. Changing the maximum length in ls[2] during a receive

The hardware keeps working copies of `ls[0]` and `ls[2]` while an item runs and writes the pointer fields back at its
end (section 2). A change to bits 20..27 during the receive therefore probably has no effect [likely, P13]. The emulated
write-back keeps bits 20..31, so the change would at least survive the end of the item [code for the emulation].

---

## 9. Question 6: the sample recorder ("adctrig")

Callers [code]:

- `librftest.a:wifi.o:run_rftest_case+0x800..0x828` (command string "adctrig");
- `phy_test.o:loop_dump_test+0xc2..0xdc` (count 300).

`bt_adctrig` is an empty stub [code].

Signature, from `mac_common.o:adctrig` [code]:

```
adctrig(count, source, src7_byte, -, -, trig_mode, trig_a, trig_b, delay_us /* stack */, print /* stack byte, non-zero prints the result (+0x2f4) */)
```

Registers [code]:

| Register | Use in `adctrig` | Meaning |
|---|---|---|
| `0x600a9004` | `+0x10..0x3a`: bits 0..14 = count + 1. `+0x3c..0x44`, `+0xe0..0xf6`: bit 17 cleared, bit 31 set (run). `+0x216..0x232`: bit 19 pulsed (source 0 only). `+0x262..0x2ce`: polls bit 18 (done). `+0x2d6..0x2e2`: bit 31 cleared. | control |
| `0x600a9008` | `+0x1d2..0x41c`: bits 15..18 = source code. `+0x2d4`: bits 0..13 read after done and printed as the captured length. | source select, length |
| `0x600a9014` | `+0x46..0x9e`: four 6-bit fields. Values {14, 15, 16, 17} for source 8 and {0, 1, 2, 3} for the others. Bit 24 cleared. | lane or bit select [probe P15] |
| `0x60095004` | `+0xa0..0xb2`: bits 8..11 = 4 before the capture. `+0x2e4..0x2f2`: back to 0 after it. | `HP_SYSTEM_SRAM_USAGE`: 1 per bank = the dump engine owns it. Bit 16 `MAC_DUMP_ALLOC` adds 64 KB (open `hp_system_reg.h`). |
| `0x600a702c` | top byte = trig_a / trig_b, bit 23 set (trigger modes 1..4) | PHY gain or trigger force |

Values written to `0x600a9008` bits 15..18 for each source [code]:

| Source | 0 | 1 | 2 | 3 | 4 | 5 | 6 | 7 | 8 |
|---|---|---|---|---|---|---|---|---|---|
| Bits 15..18 | 0xF | 1 | 0 | 1 | 2 | 3 | 4 | 5 (plus `0x600a4e30` low byte = src7_byte, bit 8) | 0 |

Buffer and sample format [code]:

- `phy_test.o:print_dump_data+0x36..0x76` reads 32-bit words from **0x40840000**: I in bits 0..9 and Q in bits 10..19,
  both 10-bit two's complement.
- `dactrig` writes test words to the same address.
- Bank 2 of HP SRAM is 0x40840000..0x4085FFFF (128 KB). The 15-bit count of 4-byte words fills exactly 128 KB [likely].

Source 8 is the Bluetooth path (`adctrig+0x41e..0x4ac`) [code]. It:

1. clears `0x600a210c` bit 7;
2. sets `0x600a20b4` bit 0;
3. clears `0x600a210c` bits 14..15 and 8..11 and sets its bits 28..31 = 4;
4. sets the source field to 0;
5. clears `0x600a9004` bit 17;
6. calls **`ble_rx_start()`** (direct-mode RXEN with SHORTS 0x13);
7. waits 200 us;
8. sets `0x600a210c` bit 7.

The capture is already armed by then (bit 31 was set at `+0xe0..0xf6`). Espressif therefore records I/Q while the BLE
receiver runs [code].

Clocks:

- The data-dump clock is `0x600a9804` (`MODEM_SYSCON_CLK_CONF`) bit 31 `CLK_DATA_DUMP_EN` and bit 21
  `CLK_DATA_DUMP_MUX` [code, open `modem_syscon_reg.h`].
- `MODEM_CLOCK_DATADUMP` is in none of the dependency lists in `modem_clock.c`, so enabling BLE does not turn it on
  [code].
- `libphy.a:phy_feature.o:phy_get_adc_rand+0x68..0x74` sets bit 31 itself, and the RF test init writes `0x600a9804` and
  `0x600a9814` [code].
- The adapter has to set bits 31 and 21 by hand [likely].

Conflicts with a BLE receive running at the same time:

- Registers: the controller and libbtbb never write `0x600a9004..0x600a9014`, `0x600a20b4` or `0x600a210c` [code,
  cross-reference]. The controller writes only `0x600a9018` (`gpio_diag.c.o`) and `0x600a9400`
  (`r_ble_phy_init_registers+0x122..0x142`) in that area.
- Receiver: Espressif's own source 8 records during a direct-mode BLE receive [code]. That a timeline RX item works the
  same way is [likely, P15].
- Memory: while bank 2 belongs to the dump engine, the CPU must not use it [likely].
  - Reserve 0x40840000..0x4085FFFF from the heap.
  - Make sure no `sch`, `ls` or buffer of the controller lies there. They are all addressed as 0x40800000 + a 20-bit
    offset.
  - The MAC memory window (`0x600a1b20/1b24`) covers all of HP SRAM. If the MAC touches the bank, the result is the
    memory-violation interrupt (INT1 bit 8, assert 610) [likely].
- Sample rate and the meaning of the `0x600a9014` fields for source 8 are not in the code [probe P15].

---

## 10. Issues found in the current adapter

1. `starts_too_soon()` compares `sch[11] - now` with 40, while the controller refuses below 100, or 500 in flash-only
   builds [code]. Raise `BR_INSERT_MIN_US` to at least 110, or call `r_priv_sdk_config_insert_proc_time_set()`.
2. `collect_rx_slot()` calls `r_ble_phy_disable()` and never restarts the timeline. Queued items do not run and INT0/INT1
   stay mostly disabled until something calls `r_ble_lll_sched_run()` [code]. Follow it with `0x600a18fc = next` and
   `r_ble_lll_sched_run()`, or delete through `r_ble_lll_sched_deletion_begin/end`.
3. `sch[7] = 255` in the non-stock recipes is about a 16 us sync search [likely].
4. The `sched_lead_us()` fallback of 192 should be 91 [code].
5. TX air time is `sch[11] + 95`, while the adapter assumes `sch[11] + lead` (91) [likely, P1].

---

## 11. Probes to run on hardware

Each probe uses the existing C6 adapter build plus a second board running the existing master role (or any BLE sender
with a known access address) as the peer. Read times from `0x600a1924`.

1. **P1, TX air time and insert limit.**
   - Insert a TX item with `sch[11] = now + d` for d = 90, 100, 105, 120, 200, and a payload of N = 20 bytes.
   - Record the insert return code and, after the item, `0x600a1938`.
   - Expected: inserts with d <= 100 fail (-2). `[0x600a1938] - (sch[11] + 95) = 8 (1 + 4 + 2 + N + 3) + txenddelay`
     within 1 us; any other offset is the correction to apply.
   - Repeat after `r_priv_sdk_config_insert_proc_time_set(40)` to find the lowest working limit.
2. **P2, ramp-up.** Set `0x600a1650` byte 0 (TX ramp) to 39, 34, 29 and 24 between items, and keep opts16 consistent.
   - Expected: the P1 offset shrinks one-for-one.
   - The lowest value at which the peer still receives 100 of 100 packets is the floor.
3. **P3, late TX payload change.**
   - Insert a TX item at T. From a high-priority timer interrupt at T - k (k = 120, 86, 60, 40, 0, -40), overwrite
     payload byte 10 with a new value.
   - Expected: the peer sees the new byte for k >= 86. At smaller k, if it still sees it, the DMA reads bytes on air.
4. **P4, the hang.**
   - Insert a 3-slot TX item whose `sch[11]` is 1000 us in the past (as in hardware run 20).
   - From a high-priority watchdog timer, read `0x600a190c`, `0x600a1900` and `0x600a1904`, and walk word 0 of the queue
     from `ble_lll_sched_env+4` with a bound of 32.
   - Expected: either `0x600a190c` bit 30 stays set (execution-lock spin) or the walk revisits an item (cyclic list).
5. **P5, inter-frame time.**
   - Run a stock NimBLE peripheral connection to a phone.
   - Measure T_IFS with the peer (TX start minus the master packet's END).
   - Between connection events, change one at a time: `0x600a194c` low nibble 10 to 15; `0x600a1908` byte 0 15 to 30;
     `0x600a1a0c` low half 200 to 400; `0x600a1940` 2000 to 4000.
   - Expected: one of them moves T_IFS. If none does, T_IFS is fixed and role 2 cannot time a Classic reply.
6. **P6, missing type-5 report.**
   - Insert an RX item of type 5, then a dummy TX item 1 ms after its end.
   - Expected: the RX callback (`sch+64`) arrives only when the dummy starts. Without the dummy it never arrives.
7. **P7, interrupt at sync.**
   - Call `ble_status_check_phy_info_enable(1, 0, 0x0000000E, save_cb, NULL)` and set `sch[6] = 0` on an RX item.
   - In `save_cb`, log the mask and `0x600a1924`, and read `0x600a1104/1108/110c`.
   - Have the peer send a 255-byte packet.
   - Expected: bit 1 near S, bit 2 shortly after, bit 3 at END ≈ S + 8 × 258. Note whether the `0x600a1104` events latch
     in timeline mode.
8. **P8, 11.25 ms window.**
   - One RX item with `sch[7] = 0x000F2BF2` and `sch[12] = sch[11] + 11300`, word 0 bit 22 clear.
   - The peer sends one ID-like packet at random offsets 0..11 ms.
   - Expected: every packet is received, and the item ends at word 3 when nothing arrives.
   - Repeat with bit 22 set.
9. **P9, fixed-length receive in direct mode.**
   - Queue nothing, call `r_ble_phy_disable()`, and check `0x600a1550 == 0`.
   - Write: `0x600a1510 = 3`, `0x600a1514 = 0`, `0x600a1518 = 0x00030000 | (N << 8) | N` (N = 20), `0x600a151c` and
     `0x600a1524` = access address, `0x600a1530 = 1`, `0x600a1534 = 0`, `0x600a1508` = channel, `0x600a1554` = 0x40,
     `0x600a1834` = buffer filled with 0xA5, `0x600a1200 = 0x03`, then `0x600a1004 = 1`.
   - The peer sends a packet whose length byte is not N.
   - Expected, if the nRF semantics hold: exactly N bytes after the access address in the buffer, and EVENTS_END
     (`0x600a110c`) about 8N + 4 us after the address.
   - Repeat with the access address taken from a Classic sync word and a real Classic packet.
10. **P10, hardware turnaround in direct mode.**
    - After P9, write `0x600a1544 = 500` and read it back.
    - Set `0x600a1200 = 0x07` (READY_START, END_DISABLE, DISABLED_TXEN) with a TX pointer at `0x600a1830`.
    - Expected, if present: TX on air at END + 500 us, measured by the peer.
    - Also try `0x600a1560` (BCC) with SHORTS bit 6 and watch `0x600a1128` for a mid-packet event.
11. **P11, bytes during reception.**
    - Fill the RX buffer with 0xA5.
    - From the sync signal (P7) or from S estimated by the peer's schedule, poll buffer bytes 0..63 in a tight loop and
      log `0x600a1924` when each changes. Log when the +16 stamp changes too.
    - The peer sends 255 bytes.
    - Expected: either byte j changes at about S + 8j + c (progressive, and c is the latency), or everything changes at
      END.
12. **P12, abort cost and the next TX.**
    - During a 255-byte reception, call `r_ble_phy_disable()` at S + 100 and log `0x600a1924` before and after.
    - Then write `0x600a18fc` = a TX item with word 2 = now + m, for m = 40, 58, 80 and 120, and call
      `r_ble_lll_sched_run()`.
    - Expected: the disable takes a few us, and the TX goes on air for m >= 58 at word 2 + 45.
13. **P13, cap and change of ls[2].**
    - (a) RX item with `ls[2]` maximum 4, against a peer packet with length 200. Check whether a stamp and the first
      bytes are written and when END fires.
    - (b) Maximum 255, then at S + 20 write maximum 4.
    - Expected: (a) END right after the length byte; (b) no effect.
14. **P14, preemption.**
    - RX item with `sch[12] = P + 200` and word 0 bit 22 clear. TX item at P + 625 with priority byte 0x7F.
    - The peer sends a 255-byte packet at P.
    - Expected: the TX goes on air on time, and the RX's END stamp shows it was cut at the TX's word 2.
15. **P15, recorder during a timeline receive.**
    - Reserve 0x40840000..0x4085FFFF.
    - Set `0x600a9804` bits 31 and 21.
    - Set `0x600a210c`/`0x600a20b4` as for source 8, `0x600a9014` fields {14, 15, 16, 17}, `0x600a9008` bits 15..18 = 0,
      `0x600a9004` = count 8191 + bit 31, and `0x60095004` bits 8..11 = 4.
    - Run a normal timeline RX item while the peer sends a known 255-byte packet.
    - Release the bank (`0x60095004` bits 8..11 = 0) after `0x600a9004` bit 18 is set.
    - Expected: the RX item still reports a good CRC, and the I/Q words show the packet.
    - Measure the sample rate from the packet's known 1 Mbit/s bit length. Try the other `0x600a9014` values to learn
      what the fields select.

---

## 12. Probe results (hardware, 2026-12-16)

Measured on an ESP32-C6 board (chip revision v0.2, ESP-IDF v5.5.5) with the probe build
`-DSOFTBR_C6_PROBE=<phases>` of `examples/a2dp_tone` (`c6/main/br_c6_probe.c`). An ESP32-C3 board in inquiry sent the
packets: ID packets on the GIAC access code, one every 10 ms on each frequency in use. A third board with the ESP-SDR
firmware and `tools/br_sniff.py` showed what went on the air. Times are in us on the C6's BLE clock. P is the start of
the packet and S the RX time stamp, as in the notes above. "In time" for a TX item means that its END latch
(`0x600a1938`) is `sch[12] + 1`, as for every item queued far ahead.

### P1, insert limit and TX time

- Default limit (100): 0 of 24 items taken with `sch[11]` 20 to 80 us ahead (return code -2), 24 of 24 taken and sent
  in time from 120 us on.
- `r_priv_sdk_config_insert_proc_time_set(40)`: refused up to 40 us ahead, 3 of 4 taken at 50, all from 60 on.
- `r_priv_sdk_config_insert_proc_time_set(10)`: 48 of 48 taken and sent in time, down to 20 us ahead.
- The insert call takes 11 us (18 at most); a refusal 1 to 3.
- The END latch is `sch[11] + 91 + 8 (10 + N) + 1` for N payload bytes, for N = 6 and N = 39.
- `ble_lll_sched_env` byte 0 reads 91.

### P6 and P7, the END interrupt

- INT0 bit 3 comes for type-5 items, RX and TX, whose `sch[6]` bit 3 is clear, and not for the others. The hook at
  `ble_phy_module_env_p + 64` sees it 1 to 2 us after the END latch.
- It also comes at the end of an RX window in which nothing was received, so every RX item reports its end. The stamp
  is 0 then.
- `0x600a1900` still points at the item that ended.
- `ble_status_check_phy_info_isr` clears the bit before it calls its callback and never looks at the status, so the
  adapter installs its own function at `+64` instead.

### P8 and the start of an RX item

- With word 0 bit 22 set (the adapter's items until now) the item listens as soon as it is loaded, whatever word 2
  says: an item inserted 3 ms early received an ID 875 us before its word 2, and the search of `sch[7]` us ends 112 us
  + search after the insert.
- With bit 22 clear it starts in time: an empty window ends at `sch[11] + 139 + search` for leads of 200, 800 and
  2800 us and searches of 1.2 and 5.2 ms (18 of 18). Nothing sent before the window was received.
- `0x000F0000 | N` in `sch[7]` is N us.

### P11, when received bytes land

- The bytes are written while the packet is on the air, each about 5 us after its last bit: the first byte after the
  access address at P + 49, the 10th payload byte at P + 136, the 40th at P + 376.
- The time stamp and the status word are written at the end, 4 us before the END latch.

### P12, restart of the timeline from the END interrupt

- `r_ble_phy_disable()` takes 2 to 3 us there, the write of `0x600a18fc` and `r_ble_lll_sched_run()` 1 to 2.
- A queued TX item with new times (`sch[2]`, `[3]`, `[9]`, `[11]`, `[12]`) that the timeline is restarted at goes out
  in time: 120 of 120, restarted 79 us or more before its word 2. Shorter leads were not tried.
- A TX item that is in no queue goes out the same way (40 of 40), but the controller never reports it.
- `r_ble_lll_sched_insert()` from the interrupt also worked (40 of 40, 11 us). It is not used: nothing keeps the link
  layer task out of the queue at that moment.

### P13, the RX end and the length limit

- With the limit in `ls[2]` at or above the length byte L, END = S + 41 + 8 L = P + 81 + 8 L, as predicted (S + 393 for
  L = 44, S + 219 for L = 22, S + 593 for L = 69). About a third of the ends come 4 to 5 us later.
- With a limit below L the modem **gives up** at the length byte: END = S + 17 = P + 57, the first byte is in the
  buffer, the length reads 0 and the status word ends in 4 instead of 10. The limit does not cut a packet off. It was
  the same for limits of 1, 2, 4, 8, 20 and 40.
- So a limit of 1 makes an ID packet known at P + 57, and no limit can shorten the reception of a packet whose bytes
  are needed.

### P3, late changes of a queued TX item

Changes made k us before the first bit of the BLE frame (`sch[11] + 91`), judged by the sniffer:

| Change | k = 200 to 40 | 20 | 0 | -40 |
|---|---|---|---|---|
| Header bytes (ARQN) | sent as changed | sent as changed | sent as changed | sent as changed |
| Another packet (length and bytes) | sent as changed | sent as changed | sent as changed | sent as changed |
| Turned into an RX item (`ls[5]` bit 26, the TX-ready bit, cleared with it) | nothing sent | sent | sent | sent |

The baseband reads the length and the bytes while it sends. The TX-ready bit counts at word 2, 41 us before the frame.

### P14 and P-e, an answer queued behind the reception

An RX item on the next ID of a frequency (L = 44, END = P + 433) and a TX item 625 us after the ID, 60 runs each with
and without a received packet:

| What the END interrupt does | Result |
|---|---|
| Nothing | sent in time, 240 of 240 |
| Writes other bytes into it | sent in time, 220 of 220 |
| Clears the TX-ready bit | nothing sent, the queue goes on, 220 of 220 |
| Queued without the TX-ready bit, left alone | nothing sent, the queue goes on, 120 of 120 |
| Queued without it, set by the interrupt | sent in time, 119 of 119. In one more run no END interrupt came, and nothing was sent |
| Word 0 changed from RX to TX | no effect: the item's words were read before |
| Times changed, no restart | no effect, or the item is lost |
| Times changed and the timeline restarted | sent in time, 120 of 120 |

- The access address may be another 32 bits of the sync word (bits 4 to 35 tried): the correlator locks, and the length
  byte moves with it (162 instead of 44). The stamp is then 4 us later.
- A reception that is still running when a TX item behind it is due is cut off by the baseband, and the TX goes out in
  time. No END interrupt comes for the reception then.

### A queue loop in the controller

Found while the role ran, not one of the probes. `r_ble_lll_sched_pop_executed_sch` gives an executed item back through
a spare block when the baseband still points at it, and keeps the original block as its next spare. The adapter's hook
holds its own items back, but decided before the original function ran; a radio interrupt in between renews the
scheduler's copies of the current and next item (`env + 8`, `env + 12`), and the original took the swap. Its next swap
then wrote into the item the adapter had built in that block, the queue linked back to itself, and
`r_ble_lll_sched_check_remaining_entries` walked it for ever from the interrupt (interrupt watchdog, 3 of 3 runs within
5 s at 800 windows a second). Decision and call now run with interrupts masked; see `SOFTBR_C6_QCHECK` in
`br_c6_radio.c` for the check that found it.

### The design these lead to, and its result on the air

`br_c6_schedule_rx_reply` (`docs/peripheral-role.md`, "On the ESP32-C6") queues the answer item behind the reception
without its TX-ready bit and sets the bit from the END interrupt, or restarts the timeline at the item when the answer
belongs at another time. In a link with an ESP32-C3 central the answers started 625 + 0.28 us after the central's
packets (sd 0.74 us, 136 exchanges seen by the sniffer, all within 2 us), after the RX stamp was taken as P + 43
instead of P + 40 (which gave +3.10 us).

### The window one byte on (2026-12-16)

With the access address on sync word bits 8..39, the correlator locks as before and the stamp comes 8 us later: answers
timed from stamp - 43 - 8 started 1875 + 0.06 us after a DH3 (20 answers, sd 0.85 us). The length byte is then sync
word bits 48..55 (`docs/peripheral-role.md`, "3-slot packets into the C6").

### Not run

P2 (ramp-up), P4 (the hang with a late item; the queue loop above is another way into the same symptom), P5 (T_IFS),
P15 (sample recorder). P9 and P10: see the next section.

### P9 and P10, the nRF52-style registers (2026-12-19)

The question: can the C6 receive a set number of bytes whatever length byte the sync word implies, through the
registers of section 1.1 (PCNF0 LFLEN = 0, PCNF1 STATLEN = N), and answer by hardware (TIFS, SHORTS DISABLED_TXEN)?
Bench: `-DSOFTBR_C6_PROBE=512` (`br_c6_probe.c` phase 512, `pr_direct` in `br_c6_radio.c`) on the C6, an ESP32-C3 in
inquiry sending ID packets on the GIAC access code. Each try: the timeline stopped (`r_ble_phy_disable()`), INT0/INT1
masked, the registers written as `ble_select_phy_speed` writes them (MODE 3, PCNF0/1, BASE0/PREFIX0 from the access
address, TXADDRESS 0, RXADDRESSES 1, CRCCNF 0, FREQUENCY, DATAWHITEIV 0x40), the RX pointer `0x600A1834`, SHORTS, then
TASKS_RXEN; a wait of 12 ms on one of the 32 inquiry frequencies, the events polled; everything put back.

| Finding | Numbers |
|---|---|
| The face is there | EVENTS_READY 41 to 44 us after TASKS_RXEN in every try; PCNF0/PCNF1 read back as written (`00000000/00030404`, `/00031414`, `/00033c3c`, `/0003c8c8`, the controller's `00100108/000300ff`) |
| No reception | no EVENTS_ADDRESS in three runs of about 7 000 tries of 12 ms each (N = 4, 20, 60, 200, the controller's own format; the last run with `bt_track_pll_cap()` after RXEN and the RX pointer 3 bytes into the buffer as `ble_rx_init` sets it) |
| The transmitter was on the air | the same image with probe phase 1 (timeline RX items, same frequencies): 420 IDs in 45 s, first byte after the access address 0xCE (sync word bits 32..39) |
| TIFS, bit counter | `0x600A1544` and `0x600A1560` read 0 after writing 500 and 64: not there (or not writable) |
| BLE clock | `0x600A1924` stands still while the timeline is stopped (a loop that waited on it ran into the interrupt watchdog) |
| STATE | `0x600A1550` reads 0 before and after |

- What `libbttestmode`'s receive (`ble_rx`) does besides these registers: `xtal_freq_rx_cal`, `phy_set_clk_conf(2)` and
  `rfpll_cal_track_set` (all three in `librftest.a`, linked only with `CONFIG_ESP_PHY_ENABLE_CERT_TEST`), then
  `bt_track_pll_cap()` after RXEN. Without the first three the radio ramps up but matches nothing; the likely missing
  part is the RF synthesizer and clock setup, which timeline items get from the controller per item. [not probed further]
- Two traps for the next try, both met here: the probe's wait keeps the LL task busy, so the probe sequence has to pause
  between tries or the idle task starves (task watchdog); and INT1 bit 3 (timeline idle) stays asserted while nothing
  runs, so its enable must not be put back after `r_ble_phy_disable()` unless an item follows.
- So, as found: no fixed-length receive and no hardware turnaround through this face without the PHY test library.
  Linking `librftest.a` (cert test mode) and switching the PHY's clock configuration while the controller owns the
  radio is a larger step with unknown side effects on the controller.

What the C6 can do with timeline items, for a central of any address (from P13 and the peripheral work):

- The length of a reception is a byte of the central's sync word, chosen by where the access address sits in it (bits
  0..31, or 8..39 as now; the correlator also locked on bits 4..35, and the C3 locks on every offset from 0 to 20,
  `c3-slave-timing.md` 10).
- Unlike the C3, the C6 can end a reception early: restarting the timeline at the answer item ends it (entries 67 and
  76 of `docs/hardware-hacks.md`: the early look does this for 1-slot packets in long windows), and the bytes land in
  the buffer as they arrive (P11). So a window whose length byte is at least a full 3-slot packet (L >= 197) serves both
  1-slot packets (early look) and 3-slot ones, if the reception of a 3-slot packet is also cut at its real end (known
  from its header) when L is larger than 203.

### Offsets of the access address and the cut (hardware, 2026-12-19)

Bench: the C6 as peripheral sink (`examples/a2dp_sink -DSOFTBR_C6_OFFSET_PROBE=8`, USB output), an ESP32-C3 source as
central streaming DH3 packets. Every fourth window for 3-slot packets took its access address at a forced offset k of
the central's sync word, 8 s for each k; then all windows at k = 11 and 12. "In": the early look found the expected
length byte and bytes landing (it runs about 385 us after the packet's start, so receptions that are over before it
are not counted here, they end at the END interrupt instead).

| k | 0 | 4 | 5 | 7 | 8 | 9 | 10 | 11 | 12 | 13 | 14 | 15 | 16 |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| Length byte | 46 | 130 | 65 | 144 | 200 | 100 | 178 | 217 | 236 | 118 | 59 | 157 | 78 |
| Windows / in | 705 / 166 | 803 / 187 | 852 / 165 | 831 / 166 | (all) | 781 / 152 | 794 / 184 | 776 / 176 | 7 681 / 1 875 | 730 / 167 | 729 / 185 | 735 / 180 | 726 / 180 |
| Header decoded (3-slot / 1-slot) | 166 / 0 | 151 / 36 | 123 / 42 | 138 / 28 | | 152 / 0 | 184 / 0 | 176 / 0 | 1 875 / 0 | 167 / 0 | 185 / 0 | 180 / 0 | 180 / 0 |
| Cut and answered | | | | | | | | 176 of 176 | 1 875 of 1 875 | | | | |

- The correlator locks at every offset tried, and the bytes moved back (`br_frame_from_offset`, byte-wise) decode:
  every reception the early look saw had a header that read.
- k = 1, 2, 3, 6 (length 23, 11, 5, 32) end before the early look and are not in the table; 17 to 20 were
  counted against a wrong length (the trailer after the sync word was left out of `br_offset_len`, fixed since).
- **The cut**: with a length byte past 203 the reception still runs when the answer's TX item is due. The early look
  sets the TX-ready bit from the 3-slot header, a timer comes again when the packet is over (P + 1626 + 16 + k), the
  engine picks the packet, and the baseband ends the reception at the TX item (P14). 2 051 of 2 051 3-slot packets
  answered this way, 0 late, at most 81 us of work; with all windows at k = 11 or 12 for 16 s the source dropped nothing.
  The first version restarted the timeline at the answer instead, which comes too late after a 3-slot packet (1 040
  late of about 2 700).

