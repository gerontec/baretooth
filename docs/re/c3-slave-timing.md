# ESP32-C3: timing limits for the baseband slave role (static RE)

Static analysis of the C3 BLE controller (RivieraWaves core v9, ROM plus IDF `libbtdm_app.a`) and of the PHY test
libraries, for the slave role of softbr-a2dp (page scan, inquiry scan, connected slave) and for long master
packets. No hardware was used; everything marked "probe" is listed at the end with an experiment.

Sources: ROM ELF `~/.espressif/tools/esp-rom-elfs/20241011/esp32c3_rev3_rom.elf`; controller
`~/.espressif/v5.5.5/esp-idf/components/bt/controller/lib_esp32c3_family/esp32c3/libbtdm_app.a`; PHY test libraries
`~/.espressif/v5.5.5/esp-idf/components/esp_phy/lib/esp32c3/{librftest,libbttestmode}.a`. Evidence is given as ROM
addresses, or as `object.o function +offset` inside the archive (offsets from `objdump -d` of the single object).
Read together with `docs/c3-baseband-re.md` (EM layout, CS fields, sch_prog ring) and `docs/s3-rwbt-map.md`.

Units: hs = half-slot (312.5 us), hus = half-microsecond (0.5 us). "Slot" = 625 us.

Confidence marks: **[proven]** read directly from code; **[likely]** strong inference from code plus RivieraWaves
naming; **[probe]** needs a hardware measurement.

## 0. Short answers

| Question | Answer |
|---|---|
| Hardware prefetch | Yes. `TIMGENCNTL` `0x600310E0`: `[8:0]` PREFETCH_TIME, `[25:16]` PREFETCHABORT_TIME, unit hus. After init `0x0190012C` = prefetch 150 us, prefetch abort 200 us. |
| Smallest push lead | 175 us (350 hus), enforced in software by IDF's `r_sch_prog_ble_push_hack`; the hardware floor is the 150 us prefetch. |
| Lead via `r_sch_arb_insert` | `rwip_prog_delay` hs + 500 us: 1437.5 us (default 3), 812.5 us at 1. Never usable for a 625 us reply. |
| Last change of a pushed entry | ET entry and CS: before T - 150 us (prefetch), safer T - 200 us. TXDESC and payload later (probe). |
| Clean cancel | No hardware "remove". Neutralise the entry before its prefetch (point it at a dummy CS) or let the stack skip it (status 6 + `r_sch_prog_skip_isr`). |
| 2.5 ms RX assert | Software: the slot's single end-abort record was overwritten while the previous endless format-29 item was still on air. Not a window limit. |
| 11.25 ms page scan | One format-29 item, CS `+0x1a` = `0x8012` (18 slots), one abort per activation. |
| Longer RX than the length byte | No CS format or register found that ignores the length byte. `RXMAXBUF` is 8 bits; a longer length gives LEN_ERR (RXSTAT bit 2). |
| Format 3 IFS | Fixed 150 us in hardware, only path-delay compensation is programmable (`0x60031090..0x9c`, 7-bit fields). Format 3 also keeps one channel and one access address, so it cannot serve Classic responses except AFH same-channel links. |
| Sync event | Yes: BT modem interrupt bit 1 (`0x60011084/88/8c/90`), named by its only handler `r_lld_cca_bb_sync_found_handle`. |
| Abort mid-packet | Format 29: `RWBLECNTL` bit 26. Scan formats: bit 24; adv: bit 25. No abort bit for formats 2/3 in the stack. |
| Dump engine | `0x60033d5c` control, `0x60033d90` lanes, `0x600c1020` SRAM owner (block `0x3fcb0000`, 64 KB). Its setup touches no BLE register; the conflicts are the SRAM block and forced-gain modes. |

## 1. Slave reply timing (question 1)

### 1.1 Path from software to air

`sch_arb` (software time arbiter) -> start callback -> `r_sch_prog_push` (ROM, ip slot `0x6c8`) -> ip slot `0x7a8` =
`r_sch_prog_ble_push_hack` (IDF `sch_prog.o`, installed by `ble_base_funcs_reset`, `arch_main.o +0x104..+0x10c`) ->
write `0x60031100` (`ACTSCHCNTL`) = `0x80000000 | et_idx`. The hardware fetches the ET entry and its CS at the
prefetch instant and runs it. **[proven]**

### 1.2 Hardware prefetch: TIMGENCNTL `0x600310E0`

- `r_lld_core_init` (`lld.o +0x13a..+0x1b2`) writes `(opts.u16[+0x2e] << 1) | (opts.u16[+0x30] << 17)` and asserts
  that the values fit `[8:0]` (assert 0x1903) and `[25:16]` (assert 0x1902). Defaults in `sdk_cfg_priv_opts`
  (`0x3fcdf96c`): `+0x2e` = 150, `+0x30` = 200, so the register holds `0x0190012C`. **[proven]**
- `r_rf_rw_v9_le_init` (`bt_rw_v9.o +0xd4..+0xee`) also writes it (`[8:0]` = 250, `[25:16]` = 446), but it runs
  first. `r_rwip_init` calls modules slot `0x22c` = `r_rw_rf_init` (which calls `r_rf_rw_v9_le_init`) before ip slot
  `0x128` = `r_rwble_init` -> `r_lld_init` -> ip slot `0x238` = `r_lld_core_init` (`lld.o r_lld_init +0x176`).
  `r_rwip_reset` reruns only `r_lld_core_init`. Final value `0x0190012C`. **[proven order; read-back: probe P0]**
- Unit: both microsecond settings are shifted left by one before the write, so the fields count hus.
  PREFETCH_TIME = 150 us, PREFETCHABORT_TIME = 200 us. **[likely]** The 150 us matches the ~150 us prefetch seen
  earlier on hardware.
- RivieraWaves semantics (Dialog's public map of the same core): PREFETCH_TIME is the ET pre-fetch instant before the
  entry's start. PREFETCHABORT_TIME is the instant at which a still running activity is told to stop for the next one.
  An activity still running at the next entry's prefetch raises an APFM error in ERRORTYPESTAT. An earlier hardware run
  matches this: an FHS aborted only 104 us before the next RX produced an ERRORTYPESTAT error. **[likely]**
- Radio power-up times, same init: `0x60031080..0x6003108c` = `(v & 0xff00ff00) | 0x00640064` (`[7:0]` = 100,
  `[23:16]` = 100, one register per PHY), i.e. TX and RX power-up 100 us. **[proven values, field names likely]** Prefetch cannot usefully
  go below about 110 us.

### 1.3 Minimum push lead: 175 us, in software

`r_sch_prog_ble_push_hack` (`sch_prog.o +0x172..+0x1b8`) reads the clock, adds 350 hus and compares with the entry's
start. If the entry starts earlier it does not kick: it sets the ET status to 6 (skipped,
`(w0 & ~0x38) | 0x30`), sets `kick_delay = 1` and returns. Otherwise `kick_delay = 0` and it writes `ACTSCHCNTL`.
**[proven]** ROM `r_sch_prog_push` (`0x40030eec..0x40031034`, call to slot `0x7a8` at `0x4003102e..0x4003103c`) has no
lead check of its own. **[proven]**

The skipped entry is only cleaned up by `r_sch_arb_event_start_isr_hack` (`sch_arb.o +0x11a..+0x13a`):
`ble_evt_kick_delay_get()`, `ble_evt_kick_delay_update(0)`, ip slot `0x6d0` = `r_sch_prog_skip_isr(255)`.
**[proven]** So a direct push outside the arbiter must check `start - now >= 350 hus` itself, or, if it pushes too
late, call those three functions (all global in `libbtdm_app.a`) to release the ring slot.

### 1.4 Arbiter lead

- `r_sch_arb_insert` (ROM `0x4002fc42`, check at `0x4002fcca..0x4002fd14`) refuses a fixed-time element that starts
  before `now + rwip_prog_delay hs + 1000 hus`: 1437.5 us at the default 3, 1125 at 2, 812.5 at 1. **[proven]**
- `r_sch_arb_prog_timer` (ROM `0x4002fb70`) arms the hus timer at element start minus `rwip_prog_delay` hs, but not
  earlier than now + 400 hus. The start ISR cancels an element more than 1 hs late. **[proven]**
- `rwip_prog_delay` is the RAM byte `0x3fcdfc00`, loaded in `r_rwip_driver_init` from `opts+0x2c` (= 3) unless NVDS
  tag 24 exists; IDF setter `sdk_config_priv_update_prog_delay(uint8_t)`. 1 is the lowest useful value (0 makes the
  callback fire at the start itself). **[proven]** It also shortens margins in BLE connection timing
  (`r_lld_con_evt_time_update`), which softbr-a2dp does not use.
- Consequence: a reply that depends on the received packet cannot go through `r_sch_arb_insert`. **[proven]**

### 1.5 How to get a 625 us reply

Budget, with the BLE access address on sync-word bits 0..31: master packet start = t0, sync at about t0 + 36 us + RX
path delay, Classic header complete at t0 + 126 us, reply access code at t0 + 625 us (+1875 / +3125 for 3 and 5
slots).

1. Push the reply directly with `r_sch_prog_push` (ip slot `0x6c8`, `sch_prog_params_t` as in `c3-baseband-re.md`)
   from the sync interrupt (section 5.2) or a hus timer, inside the controller critical section (`r_osi_funcs_p`
   `+0x14` disable, `+0x18` restore). Do this no later than T_reply - 175 us (about t0 + 446 us after the 4 us longer
   BLE preamble). That leaves about 300 us after the header for the decision. **[proven limits]**
2. The RX item on air must finish before the reply's prefetch at T_reply - 150 us (t0 + 475 us). Aim to abort it by
   t0 + 400 us at the latest (a 1-slot master packet is over by t0 + 366 us). Abort latency: probe P6.
3. Lowering the 175 us: replace slot `0x7a8` with your own push (same ET write, own lead check) or write the ET entry
   and `ACTSCHCNTL` directly. The hardware limit is PREFETCH_TIME (150 us) plus the kick write; going lower needs a
   smaller TIMGENCNTL `[8:0]`, which eats into the 100 us radio power-up. Probe P2 before relying on less than 175 us.

### 1.6 ET entry layout (16 bytes at EM `0x000 + idx*16`)

From ROM `r_sch_prog_push` / `r_sch_prog_ble_push` and libbttestmode `rw_le_v9_prep_et`. **[proven]**

| Off | Field |
|---|---|
| `+0` | `[2:0]` mode (2), `[5:3]` status, bit 6 is_ext, bit 7 ae_nps, bit 8 asap, bit 9 rsv, bit 10 set when >= 14 outstanding, `[15:11]` prio1 |
| `+2`, `+4[11:0]` | start time, 28-bit hs |
| `+6[9:0]` | 624 - hus offset in the half-slot |
| `+8` | CS pointer in 16-bit words: `(0x400 + cs*90)/2` |
| `+10` | bandwidth: `[14:0]` us, or bit 15 set = 625 us slots |
| `+12` | prio2 `[4:0]`, prio3 `[12:8]` |
| `+14` | PTI mode / PTI prio (coex) |

Status: 0/1 waiting, 2 on air, 3..5 ended (4 aborted), 6 skipped; `r_sch_prog_init` sets all to 3. **[proven]**

### 1.7 Changing a pushed entry before it runs

- ET entry and CS: read by the hardware at the prefetch instant, T - 150 us. Final values must be written before
  that; T - 200 us gives margin. **[likely; probe P3]**
- TX descriptor and data: the stack itself rewrites TX descriptors of a running connection
  (`r_lld_con_tx_prog`, `r_lld_con_tx_prog_new_packet_hack`: fill the words, flip MD on the other descriptor, then
  clear bit 15 to hand it over), so the hardware reads TXDESC per packet, not at prefetch. **[likely]** Expected
  limits: TXDESC (header, length, data pointer) until about TX power-up (T - 100 us); payload bytes until shortly
  before they are sent. **[probe P3]**
- To switch between two prebuilt replies, keep CS `+0x1c` TXDESCPTR fixed and rewrite the TXDESC data pointer
  (`+4`) or header/length (`+2`); do not change CS words after T - 200 us.

### 1.8 Cancelling a pushed entry without upsetting the ring

The sch_prog ring (`curr`..`next`, see `c3-baseband-re.md`) only stays consistent if every pushed entry reaches the end
or skip handler once.

- Software-clean skip (stack's own method): set the ET status to 6 in EM and call ip slot `0x6d0`
  `r_sch_prog_skip_isr(255)` (ROM `0x40030994`). For each valid entry from `curr` with status 6, it calls
  `frm_cbk(time, dummy, 4)`, clears it, `nb--`, advances `curr`. **[proven]** Whether the hardware still runs an
  entry that was already kicked is unknown. **[probe P4]**
- After a core reset `r_sch_prog_et_state_reset` turns status 0/1 into 6 (skip path) and 2 into 4 (end path);
  `r_sch_prog_hw_reset_try` sets `RWBLECNTL` bit 31 (master soft reset) when ERRORTYPESTAT & `0x20001`. **[proven]**
  A soft reset is a cancel of last resort.
- Neutralise instead of cancel (recommended): before T - 150 us rewrite ET `+8` to a dummy CS: format 3 (slave, RX
  first), an access address nobody uses, RXWIN `+0x1a` = 10 (us). With no sync the slave sends nothing and the entry
  ends by itself through the normal END path, so the ring order is untouched. **[likely; probe P4]**
- Retiming an entry (rewrite `+2/+4/+6` before prefetch) depends on whether the hardware latches the time at the
  kick. **[probe P5]**

## 2. Long RX windows (question 2)

- CS `+0x1a` RXWINSZ: bit 15 = 1 means 625 us slots, bit 15 = 0 means us. `r_lld_scan_start` writes the HCI
  scan window (625 us units) unchanged as `min(win, 0x3fff) | 0x8000`, and `r_lld_con_evt_start_cbk` writes
  `((us + 624) / 625) | 0x8000`. DTM RX (`r_lld_test_start`) writes `0x8026` (38 slots, 23.75 ms) while its arbiter
  element lasts only 1.25 ms, and libbttestmode RX tests write `0x7fff | 0x8000`. **[proven]** The earlier note's
  "bit 15 = half-slots" is wrong.
- RXWINSZDEF is a different field: `RWBLECNTL[3:0]`, written by `r_lld_core_init` as `(opts.u8[+0x1a] + 1) >> 1`
  = 15, the default window for a second reception in an event (master RX after its TX). **[proven value; meaning
  likely]**
- Format 29 with INFINITERX (`RFTESTCNTL` `0x600310d0` bit 27, set by `r_lld_test_start` at
  `0x4002a484..0x4002a492`) keeps receiving until `RFTEST_ABORT`; an earlier hardware run saw it outlive its window.
  So for format 29 the window size does not limit or end the item. **[proven setting; behaviour observed]**
- Why 2.5 ms windows asserted (`sch_prog.c` 563/560) while 1 ms worked: in that probe the same arbiter element and
  slot were reinserted about 3 ms later. Because the lead was about 2.19 ms and the window 2.5 ms, the next start
  callback (937.5 us before the next start) ran while the previous endless format-29 item was still on air.
  `end_tmr_arm` then overwrote the slot's only end-abort record. The first item was never aborted, `curr` stalled and
  the ring asserts followed. With 1 ms windows the item ended before the reuse. **[likely: software, not a hardware
  window limit; the ROM uses windows up to 10.24 s]**
- 11.25 ms page scan window: one format-29 item, RXWIN `0x8012` (or `0x2BF2` in us), arbiter element duration
  22500 hus (the arbiter accepts up to about 400000 hus), one abort record per activation (not per slot), no reuse
  of the element before its end. On a hit: abort, push the reply, start a new RX item for the rest. **[likely; probe P7]**
- Chain alternative: consecutive items need the earlier one finished (abort latency included) before the next
  one's prefetch, so the gap is at least 150 us plus abort latency, more safely 200 us. One long item avoids gaps.

## 3. RX length (question 3)

- RX length comes from the PDU length byte (Classic sync-word bits 40..47 when the access address is sync bits
  0..31). With an access address at bit offset k into the sync word (k = 0..20 keeps the length byte inside sync
  word plus trailer), the length byte is bits k+40..k+47, so a given LAP offers up to 21 fixed lengths. It never
  depends on the master's packet.
- `RXMAXBUF` CS `+0x28` is 8 bits (`rw_le_v9_prep_cs` masks `0xff`); connections 251, DTM 255, scans 0. **[proven]**
- `RXMAXTIME` CS `+0x2a` is 13 bits (mask `0x1fff`), 0 in every stack path. **[proven]** It is the BLE maximum RX
  time in us; it can only end a reception earlier, not extend it. **[likely; probe P8]**
- Global `0x600312d4[8:0]`: the "RX MAX LENGTH" printed by `lld.o` (`r_lld_core_init +0x312..+0x31e`,
  `lld_update_rxbuf_handler`) = 255, or 258 with an option flag. **[proven]** A cap, not an override.
- RXSTAT (RX descriptor `+0x02`) bits, from libbttestmode `rw_le_v9_rxstat_unpack_adv` and
  `rw_le_v9_rx_per_syncw_service_polling` (counters `len_ep`, `crc_ep`, `type_ep`) and `r_lld_con_rx_hack`
  (bit 4 ends the link with reason 0x3D, MIC failure): bit 0 SYNC_ERR, bit 1 RXTIME_ERR **[likely]**, bit 2
  LEN_ERR **[proven]**, bit 3 CRC_ERR, bit 4 MIC_ERR **[proven]**, bit 5 type/LLID error **[proven name]**,
  bits 6/7 SN/NESN **[likely]**.
- Length > RXMAXBUF: RXSTAT bit 2. Whether bytes up to RXMAXBUF are written and when the RX ends: **[probe P8]**.
- INFINITERX does not ignore the length; it keeps the RX event open for further packets (libbttestmode PER test
  `rw_le_v9_rx_per_syncw_init` counts many packets in one event with it). **[likely]**
- Other formats (8/9 legacy scan, 10/11 extended scan, coded PHY) take their length from the same header byte.
  No raw or fixed-length RX mode was found in the controller, the DTM code or libbttestmode. **[proven absence in
  these code paths]** The only path to more raw bits is the dump engine (section 6).

## 4. Format 3 and T_IFS (question 4)

- No per-CS IFS field exists: every CS field written by the stack or by `rw_le_v9_prep_cs` is accounted for (format,
  link, rate, AA, CRC init, channel/hop, TXRX control, RXWIN, TXDESCPTR, event times `+0x1e/+0x20`, channel map,
  RXMAXBUF, RXMAXTIME). **[proven for the written fields]**
- Global radio timing, final values from `r_lld_reset_reg` (ROM `0x4002044c..0x4002048a`, ip slot `0x270`, run at
  the end of `r_lld_init`, `lld.o r_lld_init +0x224`): `0x60031090` = `0x00200408` (1M), `0x94` = `0x00020407`
  (2M), `0x98` = `0x0f020407`, `0x9c` = `0x0a020008` (coded). `[14:8]` is the RX path delay: `r_lld_core_init` sets
  `lld_exp_sync_pos_tab` = 40 + `0x90[14:8]` (1M), 24 + `0x94[14:8]` (2M), 336 + `0x98[15:8]` (coded), i.e.
  preamble + AA plus that delay. `[6:0]` is the TX path delay. **[proven values; TX field likely]**
- So T_IFS is the hardware's fixed 150 us, measured from the end of the received packet as derived from the sync
  time, minus the path delays. Raising TXPATHDLY or RXPATHDLY (0..127 us each) makes the reply earlier; the reply can
  be made later only by the current 8 + 4 us. **[likely; probe P12]**
- Geometry: AA_tx - AA_rx = 32 + 16 + 8L + 24 + 150 + 8 = 230 + 8L us. 625 us needs L = 49.4; with the path delay
  knobs about L = 48..80. Only some LAP/offset choices give such an L.
- More decisive: format 3 receives and transmits on one channel with one access address (single AA field `+0x0c`,
  single hop field `+0x16`). Classic replies change channel each slot under basic hopping, and page and inquiry
  responses use other frequencies and other access codes. Format 3 can only serve connected slave replies on an AFH
  link with the same-channel mechanism, 1-slot master packets, and it cannot skip its TX when the master sends a
  multi-slot packet. Earlier hardware runs also saw no decodable TX from format 3 without a received packet.
  **[proven CS structure]** Recommendation: do not build the slave on format 3; use RX item + directly pushed
  format-2 TX item.

## 5. Reading and ending an RX mid-packet (coordinator questions a-d)

### 5.1 (a) RX bytes in exchange memory during the packet

- EM is ordinary internal DRAM: `r_emi_em_base_init` allocates each EM region with the OS malloc and writes
  `0x60031204..0x6003129c` = `(addr >> 2) & 0x3ffff | offset << 16`; `r_emi_get_mem_addr_by_offset` maps back to
  `0x3fc00000 | (reg & 0x3ffff) << 2`. RX data buffers come from `ble_util_buf` (heap). **[proven]** The CPU can read
  them at any time with ordinary loads.
- No per-byte, threshold or FIFO-level interrupt exists in the controller: INTSTAT bit 18 is only the RX descriptor
  pointer update ack (`r_lld_update_rxbuf_isr`). **[proven absence]** Whether bytes land in EM progressively, and with
  which granularity, cannot be read from code. **[probe P9]**
- EM access conflict: ERRORTYPESTAT `0x60031060` bit 3 RADIO_EMACC and bit 2 PKTCNTL_EMACC (bit map in
  `c3-baseband-re.md`) would show it; the core's EM traffic competes with CPU loads only through the SRAM arbiter.
  **[probe P9]**

### 5.2 (b) Event at access-address sync

- BT modem interrupt bit 1: enable `0x60011084` bit 1, status `0x6001108c` (read by the ISR), ack by writing 1 to
  `0x60011090`. `0x60011088` is polled by the test library and looks like the unmasked status **[likely]**.
  `r_bt_bb_isr_hack` (`intc.o +0x126` test, `+0x174` call) calls ip slot `0x9c0`, which `btdm_cca_feature_enable`
  (`arch_main.o +0x0..+0x20`, memcpy of `r_cca_funcs_ro` to ip `+0x944`, 156 bytes) fills with
  `r_lld_cca_bb_sync_found_handle` (table index `0x7c`). That handler timestamps the event and ends the forced
  TX of listen-before-talk. `r_lld_cca_config_init` (`lld_cca.o +0xa0..+0xa6`) sets the enable bit. **[proven]** It
  does not wait for the end of the packet. **[likely; timing probe P10]**
- CPU routing: the BT modem has its own source `ETS_BT_BB_INTR_SOURCE`; `r_intc_init` allocates it only when the
  recorrect or CCA option is set. Otherwise allocate it in the adapter, or poll `0x60011088` bit 1. **[proven]**
- Other modem status bits: 10 and 16 (re-correlation restart), 15/16 (PLL track), 17 (TX done), 18/19 (CCA).
  **[proven from handlers]** RX state machine: `0x6001107c[23:22]` (libbttestmode `rw_rx_st_fsm_print`), pollable.
  **[proven address; meaning probe P10]**
- RW core: INTCNTL `0x6003100c` bit 4 is never enabled nor handled (mask `0x00640166 | 0x1180`). Unknown event.
  **[probe P10]**
- Exact sync time after the fact: RX descriptor `+0x08..+0x0b` = CLKN (hs, 28 bits) at sync, `+0x0c[9:0]` = fine
  count (hus, counting down from 624), `+0x0c[15:11]` = CS index; packet start = sync - 2 x `lld_exp_sync_pos_tab`
  hus (`r_lld_con_rx_sync_time_update`). **[proven]** When these words are written: **[probe P9]**

### 5.3 (c) Ending an RX cleanly

| Activity | Stop used by the stack | Evidence |
|---|---|---|
| Format 28/29 (DTM) | `RWBLECNTL` `0x60031000` bit 26 RFTEST_ABORT | `r_lld_test_stop_hack`, ROM `r_lld_test_stop` `0x4002a8c2..0x4002a8ca` |
| Scan / initiate (8, 9, 10, 11) | CS `+0x20` := 1, then bit 24 | ROM `r_lld_scan_end` `0x40024634..0x4002463c`, `r_lld_init_end`, `coex_lld_scan_stop` |
| Advertising / periodic adv | CS `+0x20` := 1, then bit 25 | ROM `r_lld_adv_stop` `0x40018a2c..0x40018a36`, `r_lld_per_adv_stop` |
| Connection (2, 3) | none; events end by max event time `+0x20`, MD, RX window | `r_lld_con_evt_time_update` |

**[proven]** Writing CS `+0x20` (maximum event time, slots) = 1 during a format 2/3 event may end it after the current
packet, like the scan and adv stop sequences. **[probe P13]** How long an abort takes, and the earliest next TX
start: the next item's prefetch (T - 150 us) must find the aborted item finished. **[probe P6]**

Other usable RX items to test: passive scan format 8 ends at its window or `+0x20` by itself and stops on bit 24,
without INFINITERX. **[probe P15]**

### 5.4 (d) Changing RXMAXBUF or other CS words during RX

No code changes a CS word of a running RX. RivieraWaves compares the length byte with RXMAXBUF when the header
arrives, so a change after the header has no effect and a change before it has to land within about 16 us of sync.
**[likely; probe P11]**

## 6. Dump engine (question 5)

From `librftest` `mac_common.o adctrig` (`+0x0..+0x31a`) and `mac_init` (`+0xc8..+0xd8`). **[proven unless marked]**

| Register | Use in `adctrig(a0..a8)` |
|---|---|
| `0x60033d5c` | Cleared bit 31, then `(a0 + 1) + (a2 << 20) + (a1 << 28) + (!(a3 & 1) << 16) + ((a4 & 1) << 17)`, then bit 31 set (enable). `a1 = 0` (software trigger): bit 19 pulsed (set, then cleared). Done = bit 18. On done bit 31 is cleared. |
| `0x60033d60` | Captured count, `[13:0]` plus bit 14, compared with `a0 + 1`. |
| `0x600c1020` | `SENSITIVE_INTERNAL_SRAM_USAGE_3`: `[2:0]` MAC_DUMP_SRAM = 2 (128 KB block 1), bit 3 ALLOC_MAC_DUMP = 1 during the dump; `[2:0]` cleared before reading. Result printed as `0x3fcb0000`, `0x10000`. |
| `0x60033d90` | Lane select, written by `mac_init` = `0x000c2040` (6-bit fields 0, 1, 2, 3). |
| `0x6001c02c` | Only in modes `a5` = 1, 3, 4: forced RX gain `[31:24]` plus bit 23 (mode 4 toggles between two gains). |

- Capture buffer `0x3fcb0000..0x3fcbffff` (64 KB = 16384 words), so one capture is about 205 us at 80 MS/s. Bit 16
  and bit 17 are mode bits (rate divider or continuous): **[probe P14]**. `librftest get_rx_buffer1` uses
  `adctrig(0x2000, 0, 0, 1, 0, 0, 0, 0, 0)`.
- Hardware trigger: `a1` != 0 selects a source in `[31:28]` (the test code uses 5/6 with Wi-Fi TX frames); no BT
  source is used. **[probe]**
- Conflicts with a BLE RX item: `adctrig` writes no BLE (`0x60031xxx`) or BT modem (`0x60011xxx`) register, so its
  setup does not stop the correlator. **[proven]** There are four real conflicts. (1) The SRAM block: EM regions and
  RX buffers are heap allocations and may land in `0x3fcb0000..0x3fcbffff`, so reserve that range before the controller
  starts. (2) Modes 1/3/4 force a gain that fights the BT AGC, so use mode 0. (3) `adctrig` busy-waits and sleeps 1 ms,
  so the adapter needs its own sequence. (4) The control registers sit in the Wi-Fi MAC block, which may be clock-gated
  in a BT-only build. **[probe P14]**
- Sequence for recording during a BLE RX: reserve the block; `0x60033d90` = `0x000c2040`; `0x600c1020` =
  `(v & ~7) | 2 | 8`; `0x60033d5c` = `0x80000000 | n` (n <= 16383); trigger by pulsing bit 19 from the sync
  interrupt or a hus timer; wait for bit 18; clear `0x600c1020[2:0]` and bit 31; read words (I `[9:0]`, Q `[19:10]`,
  gain above, per the test library's word use). **[likely; probe P14]**

## 7. Suggested slave sequence for the adapter

1. RX item: format 29 (or format 8 after P15), pushed directly, start at the expected master slot minus the jitter
   margin, RXWIN in slots, one end-abort record per activation.
2. Sync: BT modem interrupt bit 1 (or poll `0x60011088` bit 1) gives t_sync; t0 = t_sync - (36 us + RX path delay).
3. Read the Classic header from the RX buffer if P9 shows progressive writes; otherwise decide from the slot schedule.
4. 1-slot master packet: set `RWBLECNTL` bit 26 by t0 + 400 us, push the prebuilt format-2 reply for t0 + 625 us
   with lead >= 175 us (by t0 + 446 us). 3/5-slot: let the RX run, push for t0 + 1875 / 3125 us.
5. Prebuilt replies: two TXDESC/buffer pairs; select by the TXDESC data pointer, not by CS words.
6. Page and inquiry scan: one long RX item, same steps 2..4, then a fresh RX item for the rest of the window.

## 8. Probes to run on hardware

| # | Open point | Experiment | Expected |
|---|---|---|---|
| P0 | TIMGENCNTL and radio timing values | After controller init read `0x600310E0`, `0x60031080..0x6003109c`, `RWBLECNTL[3:0]`. | `0x0190012C`; `0x00640064` x4; `0x00200408`, `0x00020407`, `0x0f020407`, `0x0a020008`; 15. |
| P1 | Prefetch unit | Set `0x600310E0[8:0]` = 200, 300, 400; push a format-2 TX with 175 us lead; watch when ET status leaves 1 (poll EM every 5 us) and the on-air start (peer SDR). | Status change at T - [8:0]/2 us. |
| P2 | Push-lead floor | Own push without the 350 hus check, leads 200, 175, 160, 150, 140, 120, 100 us; log ET status after, INTSTAT bit 6, ERRORTYPESTAT, on-air start. | On time down to about 150 us; skip or APFM error below. |
| P3 | Late changes | Format-2 TX at T with buffer A; from a hus timer at T - d (d = 200, 150, 120, 100, 80, 50, 20 us) change (a) payload bytes, (b) TXDESC `+4` to buffer B, (c) TXDESC `+2`, (d) CS `+0x16` channel, (e) CS `+0x0c` AA; decode on air. | CS only for d > 150; TXDESC to about 100; payload almost to air time. |
| P4 | Cancel | Pushed TX at T; at T - d either (a) ET `+8` := dummy format-3 CS (unused AA, RXWIN 10 us) or (b) status := 6 plus ip `0x6d0` skip ISR. Watch air, END/SKIP interrupts, ring `curr/next`, ERRORTYPESTAT. | (a) silent, normal END, ring fine; (b) ring fine, hardware may still transmit. |
| P5 | Retime | Rewrite ET `+2/+4/+6` (+1 slot) at T - 300 us. | Runs at the new time only if the time is read at prefetch. |
| P6 | Abort latency | Format-29 RX on air, set `RWBLECNTL` bit 26 at t_a (timestamp `0x6003101c`); log END interrupt time, RX off (peer RSSI or modem state `0x6001107c`); then push TX at t_a + x, x = 50..300 us. | END within tens of us; smallest x without APFM about 150 us + latency. |
| P7 | Long window | 100 runs: single format-29 item, RXWIN `0x8012`, abort at +11.3 ms, element 22500 hus; also INFINITERX off. | No assert; without INFINITERX check whether it ends at the window. |
| P8 | Length limits | Peer sends BLE packets with length 40 into format 29 with RXMAXBUF 20 (buffer prefilled `0xA5`); then RXMAXTIME = 100 us with length 200. | RXSTAT bit 2 (then bit 1); count written bytes and RX end time. |
| P9 | Progressive EM writes | Peer sends length 200; prefill buffer `0xA5`; from the sync interrupt poll the buffer in a tight loop, log (time, first unchanged offset); also read RXDESC `+0x08/+0x0c` during the packet; watch ERRORTYPESTAT bits 2/3/16. | Bytes appear a few us after air time, word or byte steps; no EMACC error. |
| P10 | Sync event | Enable `0x60011084` bit 1, own handler on `ETS_BT_BB_INTR_SOURCE`; compare its time with RXDESC sync stamp; also enable INTCNTL bit 4 and log INTSTAT bit 4; log `0x6001107c[23:22]` transitions. | Bit 1 about 40 to 50 us after packet start; bit 4 and FSM states identified. |
| P11 | CS change during RX | Change RXMAXBUF at sync + 5, + 20, + 50 us. | Effect only before the length byte. |
| P12 | Format-3 IFS | Peer sends length L; format-3 item; measure AA_rx to AA_tx; repeat with `0x60031090[6:0]` and `[14:8]` = 0, 8, 64, 127. | 230 + 8L us, shifted earlier by the delays. |
| P13 | Ending formats 2/3 | During a format-2 RX phase set bit 24, 25 or 26, or CS `+0x20` := 1. | Find which (if any) ends the event early. |
| P14 | Dump during RX | Reserve `0x3fcb0000..0x3fcbffff`; set registers as in section 6; trigger from the sync interrupt while format 29 receives; check RXSTAT and payload, bit 18, `0x60033d60`, samples; test bits 16/17. | RX unaffected; non-zero I/Q showing the packet; if the control register reads 0, enable the MAC clock. |
| P15 | Format 8 as RX item | Passive scan CS with the Classic AA, window 2 slots; check self end, bit 24 abort, data written for a non-advertising header. | Ends by itself; usable without INFINITERX if data is stored. |

## 9. Measured on hardware

ESP32-C3 as the central, receiving an ESP32-C6's answers with format-29 items without INFINITERX, 2026-12-17, one run
of 40 s (5 180 windows). Times are from the slot boundary of the answer; the items start 80 us before it.

| Window | RXWINSZ written | Packet in (RX interrupt) | Item over after a packet | Item over without a packet |
|---|---|---|---|---|
| access address on sync word bits 0..31, length 46 | 580 us | 483 us (max 490, n = 147) | 517 us (max 531) | 1 061 us (max 1 139, n = 565) |
| bits 8..39 (one byte on), length 200 (from the difference in time) | 1 880 us | 1 724 us (max 1 736, n = 4 192) | 1 758 us (max 1 780) | 3 737 us (max 3 740, n = 277) |

- **Section 3 (length)**: an access address 8 bits into the sync word works: 4 192 packets of up to 3 slots, length
  byte `LAP[21:14]`, stored whole (RXMAXBUF 255).
- **P6 (abort latency)**: an abort given at the RX interrupt ends the item 34 us later on average (5 us of that is the
  timer that gives it). A format-29 item does not end with its packet: it has to be aborted.
- **P7 (window)**: without INFINITERX an empty item does not end at its window either: the search starts over until an
  abort, and the abort (40 us after the planned end) takes effect only when the running search ends. With 1 880 us
  written, the item was over 1 897 us after the abort; with 119 us written and the same abort time, 285 us after it
  (over at 2 125 us, max 2 128, n = 1 798). So RXWINSZ should be short even when the item is long: a packet once
  matched is received to its end all the same (5 531 packets of up to 3 slots with 119 us).
- Not measured then: P0 to P5, P8 to P15 (P0 to P4 and P8 since: sections 10 and 11).

## 10. Probes of the receive length (hardware, 2026-12-18)

The question: can the C3 receive a packet of a set length whatever length byte the sync word implies (a foreign
central's access code)? Bench: an ESP32-C3 as central (`examples/a2dp_sink`, `-DSOFTBR_C3_PROBE=1` or `2`), an ESP32-C6
peripheral streaming DH3 packets into it. Every fourth window for 3-slot packets (access address on sync word bits
8..39, length byte 200) was changed as below, 120 windows each; the buffer the packet lands in was filled with 0xA5
beforehand. Times are from the slot boundary P of the answer (the window's anchor).

| Setting | Packet in (RX interrupt) | RXSTAT | Bytes in the buffer | Engine (HEC ok / CRC ok of those with a CRC) |
|---|---|---|---|---|
| control (RXMAXBUF 255) | P + 1729 (1729..1732) | 0x0048 | 199..200 | 120 / 115 of 115 |
| RXMAXBUF 20, 46, 120, 199 | P + 117 (106..121) | 0x0044 (bit 2 LEN_ERR) | 0 | 0 / 0 |
| RXMAXBUF 0 | P + 118 | 0x0044 | 0 | 0 / 0 |
| global maximum length `0x600312d4[8:0]` = 100 during the window | P + 118 | 0x0044 | 0 | 0 / 0 |
| RXMAXTIME 300, 700, 1300 | P + 1729 | 0x0048 | 199..200 | 120 / all |
| RXMAXBUF 255, set to 20 at P + 40, 56, 90, 400 | P + 1729 | 0x0048 | 199..200 | 120 / all |
| abort (`RWBLECNTL` bit 26) at P + 300, 700, 1300 | P + 1729 | 0x0048 | 199..200 | 120 / all |

- **P8, a limit below the length byte**: the modem gives up at the length byte (LEN_ERR, nothing stored, the RX
  interrupt 117 us after P), like the C6 (`c6-slave-timing.md`, P13). It does not cut the packet off. The global
  maximum length behaves the same, and RXMAXBUF 0 does not mean "no limit".
- **P8, RXMAXTIME**: no effect at 300, 700 or 1300 us (CS `+0x2a`, format 29).
- **P11, RXMAXBUF changed during the item**: no effect, even at P + 40, before the length byte arrives: the CS is read
  when the item starts.
- **P6, abort mid-packet**: the abort does not end a reception: the packet is received to the length byte's end and the
  item is over 23 us after its RX interrupt instead of 39 (the abort waits for the packet's end). So a window cannot be
  cut short once a packet is matched.
- **P9, progressive writes**: the bytes land in the buffer while the packet is on the air: 30 bytes at P + 300, 78 to
  80 at P + 700, 154 at P + 1300 (8 us a byte).

Access address on other bits of the sync word (`-DSOFTBR_C3_PROBE=2`): sync word bits k..k+31 for every k from 0 to 20,
the bytes moved back by k bits into the engine's framing (`reframe_bits`):

| k | 0 | 1 | 2 | 3 | 4 | 5 | 6 | 7 | 8 | 9 | 10 | 11 | 12 | 13 | 14 | 15 | 16 | 17 | 18 | 19 | 20 |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| Length byte L (this board's sync word) | 46 | 23 | 11 | 5 | 130 | 65 | 32 | 144 | 200 | 100 | 178 | 217 | 236 | 118 | 59 | 157 | 78 | 167 | 83 | 169 | 84 |
| HEC ok, of 120 | 120 | 120 | 120 | 0 | 120 | 120 | 120 | 120 | 120 | 120 | 120 | 120 | 120 | 120 | 120 | 120 | 120 | 120 | 120 | 120 | 120 |

- The correlator locks on every offset: 120 of 120 windows had a packet for each k. The header decodes after the
  bits are moved back wherever L leaves room for it (L = 5 does not). CRC is ok for every 3-slot packet where
  L >= 200, for the shorter ones only (26 of about 75) at L = 167 to 178, and for none below.
- The reception ends at P + 125 + k + 8 L (within 5 us; k = 0 and 8 measured directly). With the bit loop of
  `reframe_bits` in the interrupt (k not 0 or 8) the RX interrupt came about 1 us a byte later: that loop needs a
  byte-wise version before any real use.
- So the length of a window is chosen, not set: one of the 21 bytes of the central's sync word at offsets 0..20. For a
  random LAP, an offset with L in a given range of n values exists with a chance of about 1 - (1 - n/256)^21 (not
  independent, so roughly).

What this meant for the C3 as peripheral before it was built (timing from this note and section 9; sections 11 and 12
show that an answer at a higher priority than the window does not wait for the window, which makes most of this moot):

- A format-29 item has to be over (aborted at its RX interrupt, 34 us later) before the answer's prefetch at T - 150
  us (T = the answer's start, P + 621 after a 1-slot packet). With the end at P + 125 + k + 8 L that gives k + 8 L <=
  312, so L <= 39 for a 1-slot window: room for a POLL or NULL (about 10 bytes) and nearly a full DH1 (about 38). For
  a random central such an offset (L from 10 to 39) exists with a chance of about 93 %.
- After a 3-slot packet the answer is due at P + 1871. A full DH3 needs L >= 197, which ends the item at P + 1756 or
  later, after that answer's prefetch (P + 1721). So 3-slot packets into a C3 peripheral need a shorter prefetch
  (`TIMGENCNTL[8:0]`, probe P1; the radio's own power-up is 100 us) even with our own addresses. For a foreign central,
  they also need a byte of 197 to about 200 at some offset (about 28 %). Otherwise the central is held to 1-slot packets
  (`LMP_max_slot 1`), as the C6 does today for foreign centrals.
- The answer can only be queued before the window's end (push lead 175 us) and its packet chosen after it, so it hangs
  on probe P3 (how late TXDESC and the payload can change).


## 11. Probes of the slave timing (hardware, 2026-12-22)

The C3 alone, the S3 sniffer on 2441 MHz recording 16 MS/s captures (`tools/br_sniff.py` on the saved captures).
Firmware: `examples/a2dp_tone -DSOFTBR_C3_SPROBE=1` (`br_c3_radio.c`, `br_c3_sprobe_main`). Each case sends pairs. A is
a DH1 on 2441 MHz through the arbiter (format 2, the engine's own TX item), padded so that its transmission ends where
the case wants it. B is a DH1 on 2442 MHz 625 us after A, pushed straight into the ROM ring from a timer
(`r_sch_prog_push`, no arbiter) `lead` us before its start. It uses the reply format (`c3_tx_direct`), with the access
address on sync word bits 0..31 and the packet padded to the length byte. Both carry the case number. 40 pairs a case
for the on-chip counters, 500 for the cases the sniffer judges.

**P0, registers after init**: TIMGENCNTL `0x0190012C` (pre-fetch 150 us, pre-fetch abort 200 us); `0x60031080`,
`0x84`, `0x88` = `0x00640064`, `0x8c` = `0x00000064`; `0x90` = `0x00200408`, `0x94` = `0x00020407`, `0x98` =
`0x0f020407`, `0x9c` = `0x0a020008`; RWBLECNTL `0x0010070f` (`[3:0]` = 15). All as section 8 expected.
`rwip_priority[0..15]` = 5 1 12 1 16 1 10 1 14 1 16 1 5 1 10 1: the arbiter items (DTM's entry, index 12) run at 5.

**Priority decides, not the pre-fetch.** B at priority 0 (the old direct-push setting) is skipped every time, even with
A over 300 us before B's start (skip interrupt about 100 us after the push): this is why the 2026-12-05 direct pushes
were "skipped whatever the lead". B at priority 31 starts on time in every case: 40 of 40 at each of 13 gaps from A's
transmission end to B's start (300 down to 60 us, so A still on the air for up to 90 us after B's pre-fetch) and each
pre-fetch setting (150, 140, 130, 120 us). So an answer pushed at priority 31 does not need the window before it to be
over at its pre-fetch.

*Corrected 2026-12-25*: that does not hold for a transmission. A was not still on the air: the pre-fetch abort, set 50 us
before the pre-fetch in every case, had ended it, and nobody looked at A's end with the sniffer. On a link, with the abort at
165 us, a packet of ours was over 145 us before the window behind it, 5 us after that window's pre-fetch, and the window
never started, at priority 31 as at 5. A transmission is cut off about 5 us after the abort instant and its item is over
20 us after it, so the instant has to be at least 172 us (`docs/hardware-hacks.md` 115). For a reception (the
peripheral's case, which this was for) it stands: the window's packet is in before, and links ran for hours.

| Probe | Result |
|---|---|
| P1, shorter pre-fetch | 120..140 us with the TX power-up at 100: B starts. 100 us with the power-up at 100: the ring stalls at the first B (`sch_prog.c` 563, 560, interrupt watchdog). TX power-up (`0x60031080[7:0]`) 80: B goes out 9 us late (A to B 634.0 us instead of 625.0) with one sync word bit error more; 60: B unreadable (9 to 12 sync word errors); 40: nothing on the air. Nothing to gain: the pre-fetch stays at 150 us. |
| P2, push lead | Priority 31: 218, 228, 248, 294, 398 us all run (40 of 40 each); 198 us and less: skipped, and the ring's count goes wrong (`nb` 42, 87, 132 ...) until `sch_prog.c` 563. The push hack checks 175 us (350 hus); the push itself takes the rest. The port pushes at 230 us or more. |
| P3, late changes | After the push, d us before B's start: **payload bytes** (EM buffer) taken at d = 200, 175, 125, 75 and 25 (the new bytes on the air, CRC ok): read while the packet goes out. **TXDESC data pointer** taken at 250, not at 75, 50, 25. **TXDESC length** (46 to 20) taken at 250, 200, 175, 150, not at 125, 50, 25. **TXDESC header byte** taken at 200, 175, not at 125 and below. **CS access address** taken at 250, 200, 175, not at 150 and below. **Channel** (frequency table entry) taken at 250, 175, not at 125. So everything but the payload bytes is read at the pre-fetch, 150 us before the start. |
| P4, cancel | The ET entry's CS pointer set to a dummy CS after the push: no effect (B unchanged on the air at d = 175, 25, 0; the hardware has it from the kick). ET status 6 and `r_sch_prog_skip_isr(255)` from outside the stack: `sch_prog.c` 205 and the interrupt watchdog. What works: a broken access address in the CS before the pre-fetch; the item goes out, no receiver correlates it. |
| P5, retime | not run (not needed). |
| Format-2 TX end | The item ends about 240 us after its transmission (689 us after the start of a 448 us frame), whatever CS `+0x1a` (20, 10, 5, 1, 0) and the end timer's abort: its receive phase after the TX (IFS 150 us and a search). |
| Sync word on the air | B (access address on bits 0..31) shows 2 sync word bit errors in every packet: the modem sets the PDU header's SN and NESN bits, which are sync word bits 34 and 35 here. Engines allow 3 errors in bits 32..63. |
| Timing | A (sync word in the payload, through the arbiter) to B (pushed, access address on bits 0..31): 625.00 us (624.98 to 625.04, 23 pairs): both start at their ET time. |

The peripheral answer (`br_c3_radio.c`, "Peripheral role") is pushed at priority 31 as soon as the central's header has
landed (at least 230 us before it is due), using a stand-in with the right channel, time and length. Once the central's
packet is in, the real packet's bytes are written over it up to 30 us before the answer starts. If an answer is not
wanted after all, it goes out with a broken access address set before the pre-fetch.

## 12. On a link (2026-12-22)

The peripheral role built on section 11 (`docs/peripheral-role.md` "The ESP32-C3 as peripheral"), with an ESP32-C6 central
(`examples/a2dp_tone`, paging the C3) and the S3 sniffer:

- **Answer timing**: the answer's item starts at the answer's slot boundary less 4 us (the 8-bit LE preamble ahead of
  the access address) less 9 us. The packet goes on the air 9 us after its item's start (TX path delay
  `0x60031090[6:0]` = 8). With 0 the answers were 8.36 us late (24 pairs, sd 0.55), with 8 us 1.15 us late (218 pairs,
  sd 0.31, +0.49 to +1.78), with 9 us and the pre-fetch abort at 165 us 1.20 us early (189 pairs, sd 0.54, -1.89 to
  +1.60).
- **Packet start**: the RX descriptor's stamp less 40 us (offset 0; less k more at offset k) is the packet's start. The
  bytes after the modem's length byte land in EM at P + 64 + k + 8 i (byte i), which the port reads to time the answer
  before the stamp exists. That estimate fell within 0 to 3 us of the stamp in 32 434 receptions (counted as 64 868 at
  first, because both the RX and end interrupts handed every reception to the port; see section 13).
- **The TX item's receive phase**: an answer padded to our length byte (448 us) ends where its receive phase (IFS 150 us
  and a search) lies on the central's next slot. With a central that streams, that phase took the central's next packet
  after 1 277 of 1 283 answers; the LE event then went on and skipped every window behind it. `RXMAXBUF` 0 and a maximum
  event time of one slot (CS `+0x20` = 1) in the answer's CS end it at once (over 682 us after the item's start, max
  764). Changing `RWBLECNTL[3:0]` from 15 to 1 moved the end by only 12 us.
- **Empty windows**: a format-29 item with nothing in its window searches on until its abort takes effect, and took the
  central's packet of a later slot; the port drops receptions that start more than 25 us outside the window.
- **Not seen**: a cut reception (the answer at priority 31 never ended a window before its RX interrupt), a late answer
  push, a skipped answer item.

## 13. The peripheral after a review (2026-12-22)

An independent review of the peripheral code of section 12 listed eight defects; each was checked against the code, the
timings above and the bench (`docs/peripheral-role.md` "The listening grid and the review"). The timings that decided:

- **The listening grid.** An empty window's item ends about 150 us after its window (the end abort 120 + k us after it,
  plus 34 us of abort latency). Its report then reaches the engine, which needs the arbiter's 872 us plus 110 us plus
  about 700 us to build the answers before the next window. That puts the next window 1.8 to 2.3 ms after the empty
  window, so it lands on the central slot but one (2.5 ms). After a 3-slot packet and its answer the next is 3.75 ms
  on. So the C3 listens to every second central slot at best, and stays on the same half of the pairs while it hears
  nothing. (Since 2026-12-25 the window goes straight into the ROM ring 300 us ahead when the arbiter's 872 us are too
  much: `docs/hardware-hacks.md` 114. It is still one exchange at a time.) The S3 sniffer showed the consequence (run
  ns1, 70 s of 1 ms captures on 2434 to 2448 MHz). For 5.3 s every central packet it caught (18 in total, the same LMP
  PDU sent again with SEQN 0 and no acknowledgement) had CLK2 = 0, while the C3 placed 1 057 of its 1 154 windows at
  CLK2 = 1 and heard nothing there. The engine now moves the grid at random after empty windows
  (`docs/hardware-hacks.md` 99).
- **Cancel after the pre-fetch.** The final pick of an FHS window comes at P + 388 + k (the FHS's last byte lands at P +
  366 + 64 - 52 + k, plus 10 us). Its acknowledgement, an ID with the sync word in the payload, is due at P + 625 and its
  item starts 69 us before (60 for the framing, 9 for the TX path): P + 556, pre-fetched at P + 406. When the pick
  finishes, the item is at most 168 - k us away minus the pick's own 40 to 94 us, which is less than the 165 us a new
  access address needs. By contrast, the payload bytes are read while the packet goes out (probe P3) and can be changed
  until P + 526. The same goes for any stand-in whose length the pick would change.
- **3-slot packets and the sync word in the payload.** After a central's 3-slot packet, if that central's length byte
  at offset 0 is not 40..66, the answer starts at P + 1806 (P + 1875 - 69). While it is queued, the pre-fetch abort
  instant (165 us before) ends the window at P + 1641. A full DH3 ends at sync word bit 1 618. Its last byte after the
  modem's length byte (offset k) lands at P + 64 + k + 8 ceil((1 562 - k) / 8), which is P + 1 628 to 1 632 for
  k = 0..20: 9 to 13 us before the abort, plus the 0 to 3 us by which the landing estimate is late. Measured on hardware
  with our own central forced to that framing (`-DSOFTBR_C3_IN_PAYLOAD=1`) at the 165 us abort instant: 5,070 answers
  pushed, 5,069 sent, 0 late, 0 lost. At 150 us and less the controller stops with `sch_prog.c` 563 and 560, in both
  framings: 150 us is the baseband's own pre-fetch.
- **Answers padded to a length byte of 64 to 66** end at T + 604 (T - 4 + 56 + 8 L + 24 for the slot T), 21 us before the
  central's next slot and on the answer's own channel; the Basic Rate packet in them ends by T + 366. Inside the slot.
- **Interrupts.** The look timer's interrupt (gptimer, level 1 to 3) and the controller's (level 3) are allocated on the
  core that runs `br_c3_radio_init` (`softbr_port_rw.c`), so the arbiter's start callback cannot be entered by a look; it
  takes `s_mux` all the same. The answer item's receive phase takes an RX descriptor on every answer (LEN_ERR, nothing
  stored) and frees it when the item ends. A window queued before that point marked the old buffer (12 269 of 48 498
  windows in run ph3), while its start callback about 300 us before the window marks the right one; the port now marks
  it at the free as well.

