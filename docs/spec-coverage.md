# Bluetooth Classic specification coverage

This document lists what `softbr-a2dp` implements of the Bluetooth Classic audio specifications (Core Spec Basic Rate,
A2DP 1.3, AVDTP 1.3, AVRCP 1.5, RFCOMM 1.2, HFP 1.8 and HSP 1.2) across ESP32-C3, ESP32-S3 and ESP32-C6. Every row
comes from the code, the host tests and the documented bench runs.

## Reading the tables

Status is one of five values:

- **on hardware**: run on real ESP32 boards and documented in a file in this repository.
- **host tests**: exercised by the host test suites or the link simulators (`host/Makefile`,
  `components/softbr_a2dp/test/`, `br_ll/test/`, `p4_bt_classic/test/host/`), not yet documented on hardware.
- **built only**: compiled into firmware images, without a documented hardware run or dedicated host test exercising
  that path.
- **not implemented**: absent from the library, though possible in principle on this hardware.
- **not possible on this radio**: ruled out by the chip's 1 Msym/s GFSK BLE-only radio (for example 2 Mbit/s or
  3 Mbit/s EDR modulation).

An important distinction applies to **on hardware**:

- **Commercial headset**: A2DP source (central role, 44.1 kHz SBC) has run on ESP32-C3, ESP32-S3 and ESP32-C6 against
  one pair of commercial headphones, on earlier versions of this code (`README.md` "Status",
  `components/softbr_a2dp/README.md` "Status per chip").
- **Another board running this library**: the A2DP sink, the peripheral role (ESP32-C6 and ESP32-C3), 3-slot packets
  received by the central (ESP32-C3), role switch trials and all HFP/SCO/eSCO voice runs have only been tested
  board-to-board (`docs/peripheral-role.md`, `docs/voice.md`). No commercial phone, computer or HFP/HSP headset has
  been tested as a source, central or voice peer yet.

The evidence column names the implementation (`file:function`) and the test or hardware report (`document "section"`),
without line numbers. File paths are relative to `components/softbr_a2dp/` unless rooted at `docs/`, `host/` or
`README.md`.

## Baseband

Radio and Basic Rate link layer (`third_party/softbr/br_ll/`). One ACL link (and at most one synchronous link on it)
at a time; BLE cannot run alongside it.

| Feature | Central | Peripheral | Status | Evidence |
|---|---|---|---|---|
| Packet types: ID, NULL, POLL, FHS | TX and RX | TX and RX | on hardware | `br_ll/br_engine.c:schedule_step`, `br_ll/br_slave.c:sl_scan_arm`; `README.md` "Status" (commercial headset), `docs/peripheral-role.md` "On the ESP32-C6" and "The ESP32-C3 as peripheral" (board-to-board) |
| Packet types: DM1, DH1 | TX and RX | TX and RX | on hardware | `br_ll/br_engine.c:l2cap_body`, `br_ll/br_air.c:br_air_build_packet_tx`; `README.md` "Status" (commercial headset), `docs/peripheral-role.md` "On the ESP32-C6" (board-to-board) |
| Packet types: DM3, DH3 (3-slot) | TX (cap 168 B default); RX on C3 (on hardware) and S3 (built); C6 takes 1-slot only on hardware | TX (C6 on hardware; C3 built, not run); RX on C6 and C3 (95.44 % of LAPs) | on hardware | `br_ll/br_engine.c:l2cap_body`, `br_ll/br_hop.c:br_pick_offsets`, `port/rwbt/port.cmake`; `README.md` "Status" (commercial headset TX), `docs/peripheral-role.md` "3-slot packets into the C6", "3-slot packets into the C3", "The ESP32-C3 as peripheral" (board-to-board) |
| Packet types: DM5, DH5 (5-slot) | not sent (BLE PDU length limit 255 B) | not sent (header constants exist in `br_fast.c`) | not implemented | `br_ll/br_engine.c:l2cap_body`, `br_ll/br_platform.h` (`BR_RAW_BUF_MAX`) |
| Packet types: AUX1, DV | not sent | not sent | not implemented | `br_ll/br_engine.c:l2cap_body`, `br_ll/br_air.c:try_decode_at_slip` |
| Packet types: SCO HV3 (30 B) | TX and RX (Tsco 6) | TX and RX (C6; not C3 peripheral) | on hardware | `br_ll/br_sco.c:central_queue`, `br_ll/br_sco.c:periph_queue`; `docs/voice.md` "Hardware" (board-to-board, C3 central and C6 peripheral) |
| Packet types: eSCO EV3 (1..30 B, CRC) | TX and RX (Tesco 6..18, W 0 or 2; C3 central W 0 and T 6 only) | TX and RX (C6; not C3 peripheral) | on hardware | `br_ll/br_sco.c:br_sco_add`, `br_ll/br_sco.c:periph_queue`; `docs/voice.md` "Hardware" (board-to-board, T 6 W 0; W 2 in `host/Makefile` `sim_duplex --voice esco-w`) |
| Packet types: SCO HV1, HV2; eSCO EV4, EV5 | refused | refused | not implemented | `br_ll/br_sco.c:br_sco_add`, `docs/voice.md` "Engine: SCO and eSCO" |
| Packet types: EDR ACL (2-DH1..3-DH5) and EDR eSCO (2-EV3..3-EV5) | none | none | not possible on this radio | `README.md` "Status", `p4_bt_classic/src/btc_lmp.cpp:btc_lmp_on_pdu` (`LMP_EXT_PACKET_TYPE_TABLE_REQ`), `docs/voice.md` "Engine: SCO and eSCO" |
| Inquiry (GIAC/LIAC) and Inquiry Scan | GIAC/LIAC train A/B, FHS with RSSI | GIAC scan, random backoff, FHS response | on hardware | `br_ll/br_engine.c:schedule_step`, `br_ll/br_slave.c:sl_scan_arm`; `README.md` "Status" (commercial headset), `docs/peripheral-role.md` "On the ESP32-C6" (board-to-board) |
| Extended Inquiry Response (EIR) | not fetched (`fhs.eir` ignored) | not sent (`fhs.eir = false`) | not implemented | `br_ll/br_engine.c:handle_inquiry_fhs`, `br_ll/br_slave.c:sl_scan_arm`, `docs/peripheral-role.md` "What this does not cover" |
| Page, Page Scan and Page Response | trains A/B, clock offset, FHS, optional speculative N=1 FHS | page scan, ID reply, FHS RX and ack, new-connection poll | on hardware | `br_ll/br_engine.c:page_id_build`, `br_ll/br_slave.c:sl_fhs_arm`; `README.md` "Status" (commercial headset), `docs/peripheral-role.md` "On the ESP32-C6" and "The ESP32-C3 as peripheral" (board-to-board) |
| Roles: central and peripheral | C3, S3, C6 | C6, C3 (S3 shares C3 port: built, not run) | on hardware | `br_ll/br_engine.c`, `br_ll/br_slave.c`; `README.md` "Status" (commercial headset as central; board-to-board as peripheral), `docs/peripheral-role.md` |
| Role switch (TDD switch) | new central or new peripheral (off by default, `-DSOFTBR_ROLE_SWITCH=1`) | new central or new peripheral (off by default) | host tests | `br_ll/br_engine.c:br_rs_begin`, `br_ll/br_slave.c:sl_rs_fhs_arm`; `host/Makefile` (`sim_duplex --switch`); `docs/peripheral-role.md` "Role switch" (on hardware C3 stalled after switch) |
| Hopping and AFH (79 channels, min 20) | 79-hop kernel, AFH map and instant (`BR_VS_SET_AFH`) | 79-hop kernel, follows `LMP_set_afh` at instant | on hardware | `br_ll/br_hop.c:br_hop_connection`, `br_ll/br_engine.c:br_i_afh_at`, `br_ll/br_slave.c:sl_sniff_lmp`; `docs/peripheral-role.md` "On the ESP32-C6" and `docs/voice.md` "Hardware" (board-to-board fixed/forced maps; adaptive selection in `test/afh_test.c`) |
| Encryption E0 (stream cipher) | TX and RX, start and stop | TX and RX, start and stop, tentative clear/cipher fallback; reported on once the central has sent something encrypted | on hardware | `br_ll/br_crypto.c:br_crypto_e0_keystream`, `br_ll/br_engine.c:br_i_e0_cipher`, `br_ll/br_slave.c:sl_link_arm`; `host/Makefile` (`e0_ref.py`), `README.md` "Status" (commercial headset), `docs/peripheral-role.md` (board-to-board) |
| ARQ and baseband flow control | SEQN, ARQN, FLOW, adaptive TX size fallback | SEQN, ARQN, FLOW, prebuilt next-packet reply | on hardware | `br_ll/br_engine.c:br_i_process_acl_ack`, `br_ll/br_slave.c:br_engine_pick_reply`; `README.md` "Status" (commercial headset), `docs/peripheral-role.md` (board-to-board) |
| Link supervision timeout | 5 s fixed (`lsto_us`), disconnects with 0x08 | 5 s fixed, disconnects with 0x08 | on hardware | `br_ll/br_engine.c:schedule_step`, `br_ll/br_slave.c:sl_link_arm`; `docs/peripheral-role.md` "On the ESP32-C6" and "A sink's own page and a source that pages it" (board-to-board) |
| Power-saving modes: Sniff, Hold, Park | none | none (`LMP_sniff_req` refused with 0x1A) | not implemented | `p4_bt_classic/src/btc_lmp.cpp:btc_lmp_on_pdu`, `docs/peripheral-role.md` "Open" |
| Multiple simultaneous ACL links / scatternet | one ACL handle (`0x0B00`) | one ACL handle (`0x0B00`) | not implemented | `br_ll/br_engine_int.h`, `README.md` "Status" |
| LE Audio (CIS / BIS) | none | none | not implemented | `README.md` "Status", `components/softbr_a2dp/README.md` "Scope" |

## LMP

Link Manager Protocol (`third_party/softbr/p4_bt_classic/src/btc_lmp.cpp`), bridged to the baseband via vendor HCI
`0xFC31`. Unknown opcodes receive `LMP_not_accepted` or `LMP_not_accepted_ext` with reason `0x1A`.

| Feature | Initiator | Responder | Status | Evidence |
|---|---|---|---|---|
| Version, features and extended features (`LMP_version_req/res`, `LMP_features_req/res`, `LMP_features_req_ext/res_ext` pages 0 and 1) | sends version, page 0, page 1 | answers version, page 0, page 1 | on hardware | `p4_bt_classic/src/btc_lmp.cpp:btc_lmp_start`, `btc_lmp_on_pdu`; `README.md` "Status" (commercial headset), `docs/peripheral-role.md` "On the ESP32-C6" (board-to-board) |
| Remote name (`LMP_name_req/res`), host connection (`LMP_host_connection_req`), setup complete (`LMP_setup_complete`), detach (`LMP_detach`) | sends name req, host connection req, setup complete; sends and takes detach | answers name chunks (up to 62 B), accepts host connection, exchanges setup complete, asks the central's name once encryption starts; sends and takes detach | on hardware | `p4_bt_classic/src/btc_lmp.cpp:btc_lmp_on_pdu`, `finish_setup`; `br_ll/br_engine.c:start_detach`; `br_ll/sim/sim_duplex.c:run_detach`; `README.md` "Status" (commercial headset), `docs/peripheral-role.md` "On the ESP32-C6" and "The end of a link" (board-to-board) |
| Link-key authentication (`LMP_au_rand`, `LMP_sres`, SAFER+ E1) | challenges peer with saved key; falls back to fresh pairing on `0x06` or mismatch (when pairable) | answers with `LMP_sres` or `0x06` if no key | on hardware | `p4_bt_classic/src/btc_lmp.cpp:start_au_rand_challenge`, `btc_lmp_on_pdu`; `README.md` "Status" (commercial headset reconnect), `docs/peripheral-role.md` "On the ESP32-C6" (board-to-board), `p4_bt_classic/test/host/test_bt_classic.cpp:test_strangers_get_nothing` |
| SSP P-192 ECDH Just Works (`LMP_io_capability_req/res`, `LMP_encapsulated_header/payload`, `LMP_simple_pairing_confirm/number`, `LMP_dhkey_check`) | full P-192 ECDH flow, `NoInputNoOutput`, retries `0x24` | full responder flow, computes `Cb` and `Eb`, derives link key (`f2`); refuses `0x18` when not discoverable | on hardware | `p4_bt_classic/src/btc_lmp.cpp:start_ssp_pairing`, `btc_lmp_on_pdu`; `README.md` "Status" (commercial headset), `docs/peripheral-role.md` "On the ESP32-C6" and "The end of a link" (board-to-board) |
| Legacy PIN pairing (`LMP_in_rand`, `LMP_comb_key`, SAFER+ E22/E21) | fallback when peer lacks SSP; retries `"0000"` then `"1234"` | answers `LMP_in_rand`, exchanges `LMP_comb_key`; refuses `0x18` when not discoverable | host tests | `p4_bt_classic/src/btc_lmp.cpp:start_legacy_pin_pairing`, `btc_lmp_on_pdu`; `p4_bt_classic/test/host/test_bt_classic.cpp:test_lmp_ssp_and_legacy` and `test_strangers_get_nothing` |
| Unit key (`LMP_unit_key`) | not sent | refused (`0x1A`) | not implemented | `p4_bt_classic/src/btc_lmp.cpp:btc_lmp_on_pdu` |
| Encryption start and stop (`LMP_encryption_mode_req`, `LMP_encryption_key_size_req`, `LMP_start_encryption_req`, `LMP_stop_encryption_req`, SAFER+ E3) | starts E0 (16 B requested, accepts 7..16 B counter-proposal, ends setup with `0x2F` below 7 B, retries refused mode req); stops E0 for role switch | accepts mode (`0..2`) and key size (`7..16 B`, refuses `< 7 B` with `0x20`), refuses start without a link key (`0x06`) or as central (`0x24`), derives `Kc'`, enables/disables E0; no stop during a call (`0x24`, `0x25`) | on hardware | `p4_bt_classic/src/btc_lmp.cpp:begin_encryption_flow`, `btc_lmp_on_pdu`; `README.md` "Status" (commercial headset start), `docs/peripheral-role.md` "Hardware (C3 source, C6 sink)" (board-to-board stop and restart), `p4_bt_classic/test/host/test_bt_classic.cpp:test_lmp_encryption_key_size` |
| Encryption pause and resume (`LMP_pause_encryption_req`, `LMP_resume_encryption_req`) | not sent (feature bit 0) | refused (`0x1A`) | not implemented | `p4_bt_classic/src/btc_lmp.cpp:kLocalFeaturesPage0`, `docs/peripheral-role.md` "Role switch" |
| Role switch (`LMP_slot_offset`, `LMP_switch_req`) | off by default; when enabled (`-DSOFTBR_ROLE_SWITCH=1`), stops E0, sends offset and request | off by default (refused `0x21`); when enabled, accepts if unencrypted and no SCO | host tests | `p4_bt_classic/src/btc_lmp.cpp:btc_lmp_request_switch`, `btc_lmp_on_pdu`; `p4_bt_classic/test/host/test_bt_classic.cpp:test_lmp_role_switch`, `docs/peripheral-role.md` "Role switch" |
| Max slots (`LMP_max_slot`, `LMP_max_slot_req`) | sends `LMP_max_slot 1` (or `3` if central accepts 3-slot), asks `LMP_max_slot_req 3` after setup | accepts up to radio RX slot cap, rate-limits refusals on tick | on hardware | `p4_bt_classic/src/btc_lmp.cpp:tx_max_slot_1`, `finish_setup`, `btc_lmp_on_tick`; `README.md` "Status" (commercial headset), `docs/peripheral-role.md` "3-slot packets into the C3" (board-to-board) |
| Supervision timeout (`LMP_supervision_timeout`) | not sent | received and ignored (engine keeps fixed 5 s `lsto_us`) | not implemented | `p4_bt_classic/src/btc_lmp.cpp:btc_lmp_on_pdu`, `br_ll/br_engine.c:br_engine_init` |
| AFH (`LMP_set_afh`, `LMP_channel_classification_req`, `LMP_channel_classification`) | baseband sends `LMP_set_afh` via `BR_VS_SET_AFH`; adaptive selection every 10 s (`btc_afh.h`) | baseband parses `LMP_set_afh`; LMP accepts classification req, ignores reports | on hardware | `br_ll/br_engine.c:br_engine_hci_from_host` (`BR_VS_SET_AFH`), `br_ll/br_slave.c:sl_sniff_lmp`, `p4_bt_classic/src/btc_lmp.cpp:btc_lmp_on_pdu`; `docs/voice.md` "Hardware" (board-to-board forced `LMP_set_afh`; adaptive selection in `test/afh_test.c`; classification PDUs built only) |
| Packet type table (`LMP_packet_type_table_req`) | not sent | accepts table 0 (BR), refuses non-zero tables (EDR) with `0x1A` | built only | `p4_bt_classic/src/btc_lmp.cpp:btc_lmp_on_pdu`; `docs/hardware-hacks.md` "46. Rejection of unsupported EDR, Role Switch, and Sniff; fixed TX power replies" (no host test or per-run log) |
| SCO and eSCO (`LMP_SCO_link_req`, `LMP_remove_SCO_link_req`, `LMP_eSCO_link_req`, `LMP_remove_eSCO_link_req`) | proposes EV3 (T 6, W 2 or 0, 30 B) with HV3 fallback, collision retry, removal | negotiates up to 3 counter-proposals, refuses unencrypted (`0x0E`), checks air mode/type/T/W/D, removes on request | on hardware | `p4_bt_classic/src/btc_lmp.cpp:btc_lmp_sync_open2`, `sync_on_req`, `sync_on_remove`; `docs/voice.md` "Hardware" (board-to-board direct agree), `p4_bt_classic/test/host/test_bt_classic.cpp:test_lmp_voice_negotiation`, `test_lmp_voice_review` and `test_strangers_get_nothing` |
| Power control and rate hints (`LMP_incr_power_req`, `LMP_decr_power_req`, `LMP_max_power`, `LMP_min_power`, `LMP_auto_rate`, `LMP_preferred_rate`, `LMP_power_control_req/res`) | not initiated | replies `LMP_max_power`/`LMP_min_power` (and extended `0xAA` max reached), ignores peer power and rate hints | host tests | `p4_bt_classic/src/btc_lmp.cpp:btc_lmp_on_pdu`; `p4_bt_classic/test/host/test_bt_classic.cpp:test_lmp_peer_stays_on_one_slot_without_a_loop` (extended power control built only; `docs/hardware-hacks.md` "46. Rejection of unsupported EDR, Role Switch, and Sniff; fixed TX power replies") |
| Clock offset, timing accuracy and page modes (`LMP_clkoffset_req/res`, `LMP_timing_accuracy_req/res`, `LMP_page_mode_req`, `LMP_page_scan_mode_req`) | not initiated | answers clock offset (0), timing accuracy (20 ppm, 10 us), accepts page modes | built only | `p4_bt_classic/src/btc_lmp.cpp:btc_lmp_on_pdu` |
| Sniff, Hold, Park, Quality of Service, Broadcast | not sent | refused (`0x1A`) | not implemented | `p4_bt_classic/src/btc_lmp.cpp:btc_lmp_on_pdu` |

## L2CAP

Logical Link Control and Adaptation Protocol (`third_party/softbr/p4_bt_classic/src/btc_l2cap_avdtp.cpp`), up to 8
dynamic channels (`BTC_L2CAP_MAX_CHANS`), local MTU 668 B (fitting `BR_ACL_SDU_MAX = 672`).

| Feature | Initiator | Acceptor | Status | Evidence |
|---|---|---|---|---|
| Command Reject (`0x01`) | handles silently | sends for unknown command (`0x0000`) or invalid CID (`0x0002`) | host tests | `p4_bt_classic/src/btc_l2cap_avdtp.cpp:handle_l2cap_signaling`; `test/sink/test_sink_host.cpp:test_l2cap_acceptor` |
| Connection Request / Response (`0x02`, `0x03`) | opens SDP (`0x0001`), RFCOMM (`0x0003`), AVCTP (`0x0017`), AVDTP (`0x0019`); blocks non-SDP in clear; handles Pending and retries `0x0004` on AVDTP | accepts configured PSMs, refuses unsupported PSM (`0x0002`), non-SDP on unencrypted link (`0x0003`) or busy (`0x0004`, also a media channel before `AVDTP_OPEN`), resolves crossing AVCTP and RFCOMM requests | on hardware | `p4_bt_classic/src/btc_l2cap_avdtp.cpp:open_outgoing_chan`, `handle_l2cap_signaling`; `README.md` "Status" (commercial headset), `docs/peripheral-role.md` and `docs/voice.md` (board-to-board), `p4_bt_classic/test/host/test_bt_classic.cpp:test_strangers_get_nothing` |
| Configuration Request / Response (`0x04`, `0x05`) | sends MTU 668 B; retries without options on `0x0001` | accepts MTU (clamped to >= 48 B), forces RFC mode to Basic (`0x00`), rejects unknown non-hint options (`0x0003`) | on hardware | `p4_bt_classic/src/btc_l2cap_avdtp.cpp:send_chan_config_req`, `handle_l2cap_signaling`; `README.md` "Status" (commercial headset), `test/sink/test_sink_host.cpp:test_l2cap_acceptor` |
| Disconnection Request / Response (`0x06`, `0x07`) | closes SDP, media, RFCOMM and duplicate crossing channels | closes channel and sends response (or Command Reject on unknown CID) | on hardware | `p4_bt_classic/src/btc_l2cap_avdtp.cpp:close_chan`, `handle_l2cap_signaling`; `README.md` "Status" (commercial headset), `docs/voice.md` (board-to-board) |
| Echo Request / Response (`0x08`, `0x09`) | sends test echo payloads up to 120 B (`btc_upper_echo`) | echoes payloads up to 124 B back | on hardware | `p4_bt_classic/src/btc_l2cap_avdtp.cpp:btc_upper_echo`, `handle_l2cap_signaling`; `docs/voice.md` "Hardware" (`VOICE_BENCH_ECHO=60`, board-to-board) |
| Information Request / Response (`0x0A`, `0x0B`) | not sent | answers Extended Features Mask (`0x0002`: `0`, Basic Mode only) and Fixed Channels (`0x0003`: CID `0x0001`), else Not Supported | built only | `p4_bt_classic/src/btc_l2cap_avdtp.cpp:handle_l2cap_signaling` |
| Basic L2CAP Mode (`0x00`) | yes | yes | on hardware | `p4_bt_classic/src/btc_l2cap_avdtp.cpp:handle_l2cap_signaling`; `README.md` "Status" (commercial headset) |
| Retransmission, Flow Control, ERTM, Streaming and Credit-Based modes | not requested | rejected (falls back to Basic Mode `0x00`, or Command Reject `0x0000` for credit-based signals) | not implemented | `p4_bt_classic/src/btc_l2cap_avdtp.cpp:handle_l2cap_signaling` (`L2CAP_CONF_REQ`, `L2CAP_INFO_REQ`) |
| Connectionless data (CID `0x0002`), Create/Move Channel (AMP) | none | rejected (`0x0000`) | not implemented | `p4_bt_classic/src/btc_l2cap_avdtp.cpp:handle_l2cap_signaling` |

## SDP

Service Discovery Protocol (`third_party/softbr/p4_bt_classic/src/btc_l2cap_avdtp.cpp` and `src/voice_link.c`), over
L2CAP PSM `0x0001`. Each boot serves one role's record set (A2DP source, A2DP sink, voice AG or voice HF/HS).

| Feature | Client | Server | Status | Evidence |
|---|---|---|---|---|
| `SDP_ServiceSearchRequest` / `Response` (`0x02`, `0x03`) | not sent | matches 16/32/128-bit UUID patterns, returns matching handles | host tests | `p4_bt_classic/src/btc_l2cap_avdtp.cpp:handle_sdp_pdu`; `test/sink/test_sink_host.cpp:test_sdp_sink`, `p4_bt_classic/test/host/test_bt_classic.cpp:test_sdp_server_answers_within_the_limits_of_the_request` |
| `SDP_ServiceAttributeRequest` / `Response` (`0x04`, `0x05`) | not sent | returns requested attributes with chunking and 2-byte continuation state | host tests | `p4_bt_classic/src/btc_l2cap_avdtp.cpp:handle_sdp_pdu`, `sdp_send_attr_part`; `test/sink/test_sink_host.cpp:test_sdp_sink` |
| `SDP_ServiceSearchAttributeRequest` / `Response` (`0x06`, `0x07`) | A2DP: queries AudioSink (`0x110B`) or AudioSource (`0x110A`) without parsing body; voice: queries one UUID with continuation reassembly (512 B) and parses RFCOMM channel, version, features | matches pattern, filters attributes, chunks to `min(max_bytes, remote_mtu - 10)` with continuation state | on hardware | `p4_bt_classic/src/btc_l2cap_avdtp.cpp:on_channel_opened`, `sdp_voice_query`, `handle_sdp_pdu`, `src/voice_link.c:voice_sdp_find`; `README.md` "Status" (commercial headset), `docs/hardware-hacks.md` "44. SDP attribute chunking", `docs/voice.md` "Hardware" (board-to-board) |
| `SDP_ErrorResponse` (`0x01`) | closes query and reports failure | sends Invalid Handle (`0x0002`), Invalid Syntax (`0x0003`), Invalid Continuation (`0x0005`) | host tests | `p4_bt_classic/src/btc_l2cap_avdtp.cpp:sdp_send_error`; `test/sink/test_sink_host.cpp:test_sdp_sink` |
| Record: A2DP AudioSource (`0x110A`, A2DP 1.3, AVDTP 1.3) | queried by A2DP sink | served by A2DP source (handle `0x00010001`, features `0x0001`) | on hardware | `p4_bt_classic/src/btc_l2cap_avdtp.cpp:kSdpRecords`; `README.md` "Status" (commercial headset), `docs/peripheral-role.md` "3-slot packets into the C3" (board-to-board) |
| Record: AVRCP Target (`0x110E`, `0x110C`, AVRCP 1.5, AVCTP 1.4) | not queried | served by A2DP source (handle `0x00010002`) | host tests | `p4_bt_classic/src/btc_l2cap_avdtp.cpp:kSdpRecords`; `p4_bt_classic/test/host/test_bt_classic.cpp:test_sdp_server_answers_within_the_limits_of_the_request` |
| Record: A2DP AudioSink (`0x110B`, A2DP 1.3, AVDTP 1.3) | queried by A2DP source | served by A2DP sink (handle `0x00010003`, features `0x0003` headphone/speaker) | on hardware | `p4_bt_classic/src/btc_l2cap_avdtp.cpp:kSdpSinkRecords`; `docs/peripheral-role.md` "3-slot packets into the C6" and "The ESP32-C3 as peripheral" (board-to-board) |
| Records: AVRCP Controller (`0x110E`, `0x110F`, Cat 1) and Volume Target (`0x110C`, Cat 2) | not queried | served by A2DP sink (handles `0x00010004`, `0x00010005`) | host tests | `p4_bt_classic/src/btc_l2cap_avdtp.cpp:kSdpSinkRecords`; `test/sink/test_sink_host.cpp:test_sdp_sink` |
| Records: HFP Audio Gateway (`0x111F`, HFP 1.8, RFCOMM ch 1) and HFP Hands-Free (`0x111E`, HFP 1.8, RFCOMM ch 3) | queried by voice HF (`0x111F`) and voice AG (`0x111E`) | served by voice AG (`0x00010011`) or voice HF (`0x00010013`) | on hardware | `p4_bt_classic/src/btc_l2cap_avdtp.cpp:kSdpVoiceRecords`, `src/voice_link.c:voice_link_on_sdp`; `docs/voice.md` "Hardware" (board-to-board) |
| Records: HSP Audio Gateway (`0x1112`, HSP 1.2, RFCOMM ch 2) and HSP Headset (`0x1108`, `0x1131`, HSP 1.2, RFCOMM ch 4) | fallback query after HFP miss, or direct in `hsp_only` mode | served by voice AG (`0x00010012`) or voice HF (`0x00010014`) | host tests | `p4_bt_classic/src/btc_l2cap_avdtp.cpp:kSdpVoiceRecords`, `src/voice_link.c:voice_link_on_sdp`; `test/voice/test_voice_host.cpp:test_records` and `test_connect` |

## AVDTP

Audio/Video Distribution Transport Protocol 1.3 (`third_party/softbr/p4_bt_classic/src/btc_l2cap_avdtp.cpp`), over
L2CAP PSM `0x0019`. One local Stream End Point (SEID 1, Audio, Source or Sink depending on boot role). Every signal
defined in AVDTP 1.3 Table 8.5 (`0x01`..`0x0D`) is listed below.

| Signal / feature | Initiator | Acceptor | Status | Evidence |
|---|---|---|---|---|
| `AVDTP_DISCOVER` (`0x01`) | sends on setup, filters free Audio SEPs of opposite type | answers with SEID 1, Audio, in-use bit and TSEP | on hardware | `p4_bt_classic/src/btc_l2cap_avdtp.cpp:avdtp_begin_setup`, `avdtp_acp`; `README.md` "Status" (commercial headset as initiator), `docs/peripheral-role.md` "On the ESP32-C6" (board-to-board both ways) |
| `AVDTP_GET_CAPABILITIES` (`0x02`) | sends for source (default) or after `GET_ALL_CAPABILITIES` reject | answers Media Transport, SBC Media Codec, optional SCMS-T (sink) | on hardware | `p4_bt_classic/src/btc_l2cap_avdtp.cpp:avdtp_probe_next_sep`, `avdtp_acp`; `README.md` "Status" (commercial headset as initiator), `docs/peripheral-role.md` (board-to-board as acceptor) |
| `AVDTP_SET_CONFIGURATION` (`0x03`) | configures matched SBC SEP, Media Transport, optional CP and Delay Reporting | validates SEID, state, categories, SBC IE, SCMS-T and Delay Reporting; sends A2DP/AVDTP error codes | on hardware | `p4_bt_classic/src/btc_l2cap_avdtp.cpp:avdtp_int_accepted`, `avdtp_acp`, `avdtp_parse_cfg`; `README.md` "Status" (commercial headset as initiator), `docs/peripheral-role.md` (board-to-board both ways) |
| `AVDTP_GET_CONFIGURATION` (`0x04`) | sends via `btc_upper_request_get_configuration` | returns active transport, codec, CP and delay capabilities | host tests | `p4_bt_classic/src/btc_l2cap_avdtp.cpp:btc_upper_request_get_configuration`, `avdtp_acp`; `test/sink/test_sink_host.cpp:test_back_to_back` and `test_avdtp_errors` |
| `AVDTP_RECONFIGURE` (`0x05`) | sends codec IE in OPEN state (`btc_upper_request_reconfigure`) | validates OPEN state and codec/CP categories, updates config | host tests | `p4_bt_classic/src/btc_l2cap_avdtp.cpp:btc_upper_request_reconfigure`, `avdtp_acp`; `test/sink/test_sink_host.cpp:test_back_to_back` and `test_avdtp_errors` |
| `AVDTP_OPEN` (`0x06`) | sends after configuration, then opens L2CAP media channel | validates CONFIGURED state, moves to OPEN | on hardware | `p4_bt_classic/src/btc_l2cap_avdtp.cpp:avdtp_int_accepted`, `avdtp_acp`; `README.md` "Status" (commercial headset as initiator), `docs/peripheral-role.md` (board-to-board both ways) |
| `AVDTP_START` (`0x07`) | sends via `btc_upper_request_start` | validates OPEN state and open media channel, enters STREAMING | on hardware | `p4_bt_classic/src/btc_l2cap_avdtp.cpp:btc_upper_request_start`, `avdtp_acp`; `README.md` "Status" (commercial headset as initiator), `docs/peripheral-role.md` (board-to-board both ways) |
| `AVDTP_CLOSE` (`0x08`) | sends via `btc_upper_request_close`, releases media channel | validates OPEN/STREAMING state, enters CLOSING until media channel closes | host tests | `p4_bt_classic/src/btc_l2cap_avdtp.cpp:btc_upper_request_close`, `avdtp_acp`; `test/sink/test_sink_host.cpp:test_back_to_back` |
| `AVDTP_SUSPEND` (`0x09`) | sends via `btc_upper_request_suspend` | validates STREAMING state, returns to OPEN | host tests | `p4_bt_classic/src/btc_l2cap_avdtp.cpp:btc_upper_request_suspend`, `avdtp_acp`; `test/sink/test_sink_host.cpp:test_back_to_back` and `test_avdtp_errors` |
| `AVDTP_ABORT` (`0x0A`) | sends immediately ahead of queued commands (`btc_upper_request_abort`) | accepts without reject for valid SEID, enters ABORTING | host tests | `p4_bt_classic/src/btc_l2cap_avdtp.cpp:btc_upper_request_abort`, `avdtp_acp`; `test/sink/test_sink_host.cpp:test_back_to_back` and `test_avdtp_errors` |
| `AVDTP_SECURITY_CONTROL` (`0x0B`) | sends via `btc_upper_request_security_control` | echoes up to 32 B when sink offers SCMS-T, else rejects (`0x19`) | host tests | `p4_bt_classic/src/btc_l2cap_avdtp.cpp:btc_upper_request_security_control`, `avdtp_acp`; `test/sink/test_sink_host.cpp:test_back_to_back` and `test_avdtp_fragments` |
| `AVDTP_GET_ALL_CAPABILITIES` (`0x0C`) | sent by sink (and source if delay reporting enabled); falls back to `GET_CAPABILITIES` on reject | returns capabilities including Delay Reporting when enabled | on hardware | `p4_bt_classic/src/btc_l2cap_avdtp.cpp:avdtp_probe_next_sep`, `avdtp_acp`; `docs/peripheral-role.md` "3-slot packets into the C3" (C3 sink initiating to C6 source, board-to-board), `test/sink/test_sink_host.cpp:test_avdtp_errors` |
| `AVDTP_DELAYREPORT` (`0x0D`) | sent by sink after configuration and on delay change (`btc_upper_send_delay_report`) | accepted by source (`on_delay_report`), rejected by sink (`0x19`) | host tests | `p4_bt_classic/src/btc_l2cap_avdtp.cpp:btc_upper_send_delay_report`, `avdtp_acp`; `test/sink/test_sink_host.cpp:test_back_to_back` and `test_avdtp_errors` |
| Signalling fragmentation and General Reject | fragments outgoing messages when `> remote_mtu`; handles General Reject | reassembles Start/Continue/End (up to 128 B); sends General Reject for unknown signals | host tests | `p4_bt_classic/src/btc_l2cap_avdtp.cpp:send_avdtp_msg`, `handle_avdtp_sig_pdu`; `test/sink/test_sink_host.cpp:test_avdtp_fragments` |
| Optional categories: Reporting, Recovery, Header Compression, Multiplexing | not offered or requested | rejected with Unsupported Configuration (`0x29`) | not implemented | `p4_bt_classic/src/btc_l2cap_avdtp.cpp:avdtp_parse_cfg` |

## A2DP codecs and SBC parameters

Audio Distribution Profile 1.3 (`p4_bt_classic/src/sbc_enc.c`, `p4_bt_classic/src/btc_media_rx.cpp`, `src/sbc_dec.c`,
`src/sink_media.c`, `src/sink_jbuf.c`).

| Feature | Source role | Sink role | Status | Evidence |
|---|---|---|---|---|
| SBC 44.1 kHz, Joint Stereo, 16 blocks, 8 subbands, Loudness | fixed-point encoder (`SBC_ENC_FIXED=1`), adaptive bitpool 10..53 | OI integer decoder (`sbc_dec.c`), jitter buffer with drift correction | on hardware | `p4_bt_classic/src/sbc_enc.c:sbc_encode_frame`, `src/sbc_dec.c:sbc_decoder_decode`; `README.md` "Status" (commercial headset source), `docs/peripheral-role.md` (board-to-board sink) |
| SBC 48 kHz | offered and encoded | offered and decoded | host tests | `p4_bt_classic/src/btc_l2cap_avdtp.cpp:select_sbc_from_caps`, `src/sbc_dec.c:sbc_decoder_decode`; `test/sink/test_sink_host.cpp:test_back_to_back`, `test/sink/test_sbc_dec.c` |
| SBC 32 kHz | opted in via `softbr_a2dp_set_sample_rate(32000)` with 31-tap low-pass | offered and decoded | host tests | `p4_bt_classic/src/btc_l2cap_avdtp.cpp:select_sbc_from_caps`, `p4_bt_classic/src/btc_lowpass.h`; `components/softbr_a2dp/README.md` "Status per chip", `test/sink/test_sbc_dec.c` (low-pass built only) |
| SBC 16 kHz | accepted if peer configures or offers only 16 kHz | offered and decoded | host tests | `p4_bt_classic/src/btc_l2cap_avdtp.cpp:select_sbc_from_caps`, `check_sbc`; `test/sink/test_sbc_dec.c` |
| SBC channel modes: Mono, Dual Channel, Stereo, Joint Stereo | all four encoded (prefers Joint Stereo) | all four decoded (mono expanded to stereo when requested) | host tests | `p4_bt_classic/src/sbc_enc.c:sbc_encode_frame`, `src/sbc_dec.c:sbc_decoder_decode`; `p4_bt_classic/test/host/test_bt_classic.cpp:test_sbc_codec`, `test/sink/test_sbc_dec.c` |
| SBC blocks: 4, 8, 12, 16 | all four supported (prefers 16) | all four decoded | host tests | `p4_bt_classic/src/sbc_enc.c:sbc_encode_frame`, `src/sbc_dec.c:sbc_decoder_decode`; `test/sink/test_sbc_dec.c` |
| SBC subbands: 8 | mandatory, encoded | decoded | on hardware | `p4_bt_classic/src/sbc_enc.c:sbc_encode_frame`, `src/sbc_dec.c:sbc_decoder_decode`; `README.md` "Status" (commercial headset), `docs/peripheral-role.md` (board-to-board) |
| SBC subbands: 4 | not supported (8 subbands only in `sbc_enc.c`) | offered and decoded (`sbc_dec.c`) | host tests | `p4_bt_classic/src/btc_l2cap_avdtp.cpp:sbc_ability`, `src/sbc_dec.c:sbc_decoder_decode`; `test/sink/test_sbc_dec.c:run_modes`, `test/sink/run.sh` (`ff_4sb`) |
| SBC allocation: Loudness and SNR | both supported (prefers Loudness) | both decoded | host tests | `p4_bt_classic/src/sbc_enc.c:sbc_calculate_bits`, `src/sbc_dec.c:sbc_decoder_decode`; `test/sink/test_sbc_dec.c` |
| SBC bitpool range | 2..53 offered (adaptive 10..53; acceptor allows config up to 250, 128 for mono and dual channel, clamped to 53 when applied) | 2..53 default, configurable up to 250 (`max_bitpool`) | on hardware | `p4_bt_classic/src/btc_l2cap_avdtp.cpp:avdtp_local_caps`, `select_sbc_from_caps`, `p4_bt_classic/src/btc_rate.h`; `README.md` "Status" (bitpool 17..35 on commercial headset; 28..34 board-to-board) |
| Stored SBC re-encoding (subband transcoding) | `softbr_a2dp_write_sbc` (`sbc_transcode_frame`, 8 subbands) | not applicable | host tests | `p4_bt_classic/src/sbc_enc.c:sbc_transcode_frame`; `test/test_sbc_transcode.c`, `components/softbr_a2dp/README.md` "Status per chip" |
| RTP packetisation and fragmented SBC media frames | sends RTP v2 with whole frames (1..15 per packet); does not fragment | parses RTP v2 (CSRCs, extension, padding), reassembles fragmented SBC frames up to 524 B | on hardware | `p4_bt_classic/src/btc_l2cap_avdtp.cpp:btc_upper_send_media_packet`, `p4_bt_classic/src/btc_media_rx.cpp:btc_media_rx_feed`; `README.md` "Status" (whole frames on commercial headset and board-to-board; fragmented RX in `test/sink/test_sink_host.cpp:test_media_rx`) |
| Content protection: SCMS-T (`0x0002`) | not offered or sent | optional (`cfg.scms_t`), strips 1-byte CP header | host tests | `p4_bt_classic/src/btc_l2cap_avdtp.cpp:avdtp_local_caps`, `p4_bt_classic/src/btc_media_rx.cpp:btc_media_rx_set_scms_t`; `test/sink/test_sink_host.cpp:test_scms_t_stream` |
| MPEG-2/4 AAC | AAC-LC files sent unchanged as LATM (A2DP 1.4.1 section 4.5), opt-in (`SOFTBR_AAC`); no encoder | rejected (`0xC2` Not Supported Codec Type) | on hardware (C3 to one pair of headphones, 2026-12-24) | `p4_bt_classic/src/btc_aac.cpp`, `btc_l2cap_avdtp.cpp`; `p4_bt_classic/test/host/test_aac.cpp`, `examples/a2dp_aac/test` |
| Other codecs: MPEG-1/2 Audio, ATRAC, aptX, LDAC | none | rejected (`0xC2` Not Supported Codec Type) | not implemented | `p4_bt_classic/src/btc_l2cap_avdtp.cpp:avdtp_parse_cfg`, `components/softbr_a2dp/README.md` "Scope" |

## AVRCP

Audio/Video Remote Control Profile 1.5 over AVCTP 1.4 (`PSM 0x0017`), in `p4_bt_classic/src/btc_avrcp.cpp` for both
roles. An A2DP source is the player (target, category 1) and the controller of the other side's volume; an A2DP sink is
the controller of the player and the target for its own volume (category 2). The player's data come from
`p4_bt_classic/src/btc_player.cpp`, which the application fills (`softbr_a2dp_set_track` and the functions after it).
"Boards" is an ESP32-C3 and an ESP32-C6 with this library on both sides; no commercial device has shown our track yet.

| Feature | Controller | Target | Status | Evidence |
|---|---|---|---|---|
| AVCTP control channel (`0x0017`), IPID error response | sends single packets, or fragments when the peer's MTU is smaller; received fragments are dropped (our MTU of 672 bytes holds any AVRCP frame) | the same; replies IPID=1 for non-`0x110E` PID | on hardware (fragments: host tests) | `p4_bt_classic/src/btc_avrcp.cpp`, `btc_l2cap_avdtp.cpp:btc_upper_avctp_send`; `test/sink/test_avrcp.cpp` |
| AV/C `UNIT INFO` (`0x30`) and `SUBUNIT INFO` (`0x31`) | not sent | answered (Panel subunit `0x48`, BT SIG `0x001958`) by both source and sink | host tests | `p4_bt_classic/src/btc_avrcp.cpp` `tg_command`; `test/sink/test_sink_host.cpp:test_avrcp_sink` (`SUBUNIT INFO` built only) |
| AV/C `PASS THROUGH` (`0x7C`): play, pause, stop, next, previous, volume up and down, mute | sink sends press and release (`softbr_a2dp_sink_key`) | source passes all of them to the application; a sink takes volume up and down only | on hardware, boards both ways (2026-12-24) | `p4_bt_classic/src/btc_avrcp.cpp` `btc_upper_avrcp_key`, `tg_command`; `test/sink/test_avrcp.cpp` |
| `PASS THROUGH` held: fast forward, rewind | pressed again every second until released | told once and once more at the release, or after 2 s without a repeat | on hardware, boards both ways (2026-12-24) | the same |
| `GetCapabilities` (`0x10`): company ID and events | asked for the events when the channel opens | source: `0x01`..`0x05`, `0x0D`, and `0x06`, `0x08` once the application gave a battery or a mode; sink: `0x0D` | on hardware, boards both ways (2026-12-24) | the same |
| `GetElementAttributes` (`0x20`) | sink asks for attributes 1 to 7 with every new track; answers in up to 32 parts | title, artist, album, number, count, genre, playing time; texts cut at 127 bytes (genre 31), so one frame holds all | on hardware, boards both ways (2026-12-24) (parts: host tests) | `p4_bt_classic/src/btc_avrcp.cpp` `ct_text_feed`, `tg_attributes`; `test/sink/test_avrcp.cpp` |
| `RequestContinuingResponse` (`0x40`), `AbortContinuingResponse` (`0x41`) | asks for the next part; stops after 32 | rejected: no answer of ours has parts | host tests | `p4_bt_classic/src/btc_avrcp.cpp` `ct_response`; `test/sink/test_avrcp.cpp` |
| `GetPlayStatus` (`0x30`) | asked of a target that does not notify the position | playing time, position, status; the position runs by itself while the stream plays | host tests | `p4_bt_classic/src/btc_avrcp.cpp`; `test/sink/test_avrcp.cpp` |
| Player application settings (`0x11`..`0x14`): equalizer, repeat, shuffle, scan | sink sets one (`softbr_a2dp_sink_set_player_mode`), reads them through event `0x08` | lists, reads and sets those the application has (`softbr_a2dp_set_player_mode`); setting asks the application | on hardware, boards both ways (2026-12-24) | `p4_bt_classic/src/btc_avrcp.cpp`; `test/sink/test_avrcp.cpp` |
| Settings' texts (`0x15`, `0x16`) | not sent | rejected (optional) | not implemented | `p4_bt_classic/src/btc_avrcp.cpp` `tg_command` |
| `InformDisplayableCharacterSet` (`0x17`) | not sent | accepted; texts are UTF-8 always | host tests | `p4_bt_classic/src/btc_avrcp.cpp`; `test/sink/test_avrcp.cpp` |
| `InformBatteryStatusOfCT` (`0x18`) | sink tells its battery (`softbr_a2dp_sink_set_battery`) | source passes it to the application (`SOFTBR_A2DP_EVT_BATTERY`) | on hardware, boards both ways (2026-12-24) | `p4_bt_classic/src/btc_avrcp.cpp`; `test/sink/test_avrcp.cpp` |
| `SetAbsoluteVolume` (`0x50`) | source sends on volume change; falls back to 40 dB software gain if rejected | source and sink accept (`0..127`) and notify the application | on hardware (commercial headsets) | `p4_bt_classic/src/btc_avrcp.cpp`; `docs/hardware-hacks.md` "53. Software 40 dB volume attenuation" |
| `RegisterNotification` (`0x31`): play status (`0x01`), track (`0x02`), position (`0x05`), battery (`0x06`), settings (`0x08`) | sink registers for those the target has, and again after each change | source answers `INTERIM`, then one `CHANGED` per registration | on hardware, boards both ways (2026-12-24) | `p4_bt_classic/src/btc_avrcp.cpp` `ct_notified`, `tg_poll`; `test/sink/test_avrcp.cpp` |
| `RegisterNotification`: track's end (`0x03`) and start (`0x04`) | not registered | source notifies | host tests | `p4_bt_classic/src/btc_avrcp.cpp` `tg_poll`; `test/sink/test_avrcp.cpp` |
| `RegisterNotification`: volume (`0x0D`) | source registers, so the other side's own buttons reach the application | source and sink notify a change of their own | on hardware, boards both ways (2026-12-24) | `p4_bt_classic/src/btc_avrcp.cpp` `btc_avrcp_volume_changed`; `test/sink/test_avrcp.cpp` |
| Frames lost to a full transmit queue | questions and registrations without an answer are repeated (after 2 s, five times) | a change that could not be told is told on the next tick | host tests (5 to 20 % lost), boards both ways (2026-12-24) | `p4_bt_classic/src/btc_avrcp.cpp` `ct_tick`, `tg_poll`; `test/sink/test_avrcp.cpp` `test_lost_frames`; `docs/hardware-hacks.md` "107" |
| Other events (`0x07`, `0x09`..`0x0C`), `SetAddressedPlayer` (`0x60`), `PlayItem` (`0x74`), `AddToNowPlaying` (`0x90`) | not sent | rejected | not implemented (they belong to browsing) | `p4_bt_classic/src/btc_avrcp.cpp` `tg_command` |
| AVRCP Browsing (`PSM 0x001B`) and Cover Art (BIP) | none | L2CAP refuses PSM (`0x0002`) | not implemented (needs L2CAP enhanced retransmission) | `p4_bt_classic/src/btc_l2cap_avdtp.cpp:handle_l2cap_signaling` |

## RFCOMM

RFCOMM 1.2 over TS 07.10 basic option (`src/rfcomm.c`), over L2CAP PSM `0x0003`. Supports up to 2 DLCs
(`RFCOMM_MAX_DLC`), N1 up to 127 B (`RFCOMM_N1_MAX`, capped by `l2cap_mtu - 6`).

| Feature | Initiator | Responder | Status | Evidence |
|---|---|---|---|---|
| Multiplexer session (DLCI 0 `SABM`, `UA`, `DM`, `DISC`) and simultaneous start resolution | opens DLCI 0, resolves crossing `SABM` by L2CAP opener, T1 timeout | accepts `SABM` with `UA`, handles `DISC` | on hardware | `src/rfcomm.c:rfcomm_connect`, `rfcomm_input`; `docs/voice.md` "Hardware" (board-to-board), `test/voice/test_rfcomm_hfp.c:test_mux_collision` |
| DLC lifecycle (`SABM`, `UA`, `DM`, `DISC`) and `UIH` data frames with FCS | opens DLC on peer server channel, sends `UIH` with 8-bit FCS | accepts registered server channel (`accept` callback) else `DM`, verifies FCS | on hardware | `src/rfcomm.c:put_frame`, `rfcomm_fcs`, `rfcomm_input`; `docs/voice.md` "Hardware" (board-to-board), `test/voice/test_rfcomm_hfp.c:test_open_and_data` |
| Parameter Negotiation (`PN`, `0x20`) and RFCOMM 1.2 credit-based flow control (7 credits) | proposes `0xF0` convergence layer, N1 and 7 credits; falls back to non-credit if peer declines | answers `0xE0` (or `0x00`), caps N1, replenishes credits in `UIH` | on hardware | `src/rfcomm.c:send_pn`, `on_pn`, `flush_dlc`; `docs/voice.md` "Hardware" (board-to-board), `test/voice/test_rfcomm_hfp.c:test_open_and_data` |
| Modem Status Command (`MSC`, `0x38`) | sends `MSC` (`0x8D`), waits for peer `MSC` (or opens on timeout/data), honours FC bit | echoes `MSC` and records peer FC bit | on hardware | `src/rfcomm.c:send_msc`, `on_msc`; `docs/voice.md` "Hardware" (board-to-board), `test/voice/test_rfcomm_hfp.c:test_scripted_peer` |
| Multiplexer commands: `RPN` (`0x24`), `RLS` (`0x14`), `TEST` (`0x08`), `FCON`/`FCOFF` (`0x28`/`0x18`), `NSC` (`0x04`) | not sent | responds to `RPN` (defaults or echo), echoes `RLS`/`TEST`, applies `FCON`/`FCOFF`, sends `NSC` for unknown MCC | host tests | `src/rfcomm.c:on_mcc`; `test/voice/test_rfcomm_hfp.c:test_scripted_peer` |
| TS 07.10 advanced option and SABM/UIH retransmission | none | none | not implemented | `src/rfcomm.c` (basic option only) |

## HFP and HSP

Hands-Free Profile 1.8 and Headset Profile 1.2 (`src/hfp.c`, `src/voice_link.c`, `src/voice_codec.c`,
`src/voice_audio.c`, `src/softbr_voice.c`). Unknown AT commands receive `ERROR`.

| Feature | Audio Gateway | Hands-Free / Headset | Status | Evidence |
|---|---|---|---|---|
| HFP Service Level Connection (`AT+BRSF`, `AT+BAC`, `AT+CIND=?`, `AT+CIND?`, `AT+CMER`) | features `0x360` (reject, ECS, ext errors, codec neg); exposes 7 indicators | features `0xB4` (CLI, volume, ECS, codec neg); runs SLC sequence, maps indicators by name | on hardware | `src/hfp.c:ag_command`, `hf_slc_step`, `hf_cind_names`; `docs/voice.md` "Hardware" (board-to-board, HFP 1.8) |
| HFP indicators (`+CIND`, `+CIEV`): `service`, `call`, `callsetup`, `callheld`, `signal`, `roam`, `battchg` | reports `service=1`, `signal=5`, `battchg=5`, `callheld=0`, `roam=0`; emits `+CIEV` for `call` and `callsetup` | parses `+CIND=?` names in any order, tracks `call` and `callsetup` from `+CIND?` and `+CIEV` | on hardware | `src/hfp.c:kCindTest`, `ag_set_call`, `hf_line`; `docs/voice.md` "Hardware" (board-to-board), `test/voice/test_rfcomm_hfp.c:test_hf_robust` |
| HFP call control (`AT`, `RING`, `AT+CLIP` / `+CLIP`, `ATA`, `AT+CHUP`, `ATD`, `AT+BLDN`, `AT+CLCC`, `AT+CMEE`, `AT+COPS`) | rings with `+CLIP`, answers `AT`/`ATA`/`AT+CHUP`/`ATD`/`AT+BLDN`/`AT+CLCC`/`AT+COPS?`, returns `OK` for `AT+CCWA`/`+BIA`/`+COPS=`/`+CNUM`/`+BTRH?` | enables `+CMEE=1` and `+CLIP=1`, handles `RING`/`+CLIP`, sends `ATA`/`AT+CHUP`/`ATD`/`AT+BLDN` | on hardware | `src/hfp.c:ag_command`, `hf_line`, `hfp_hf_answer`, `hfp_hf_dial`; `docs/voice.md` "Hardware" (`RING`, `+CLIP`, `ATA` board-to-board; `AT+CHUP`, `ATD` in `test/voice/test_rfcomm_hfp.c:test_hfp_pair`) |
| HFP codec negotiation (`AT+BAC`, `AT+BCC`, `+BCS` / `AT+BCS`) | picks mSBC (`2`) if mutual else CVSD (`1`); retries CVSD if mSBC eSCO fails (`hfp_ag_codec_failed`) | advertises `1,2` (or `1`), sends `AT+BCC` to request audio, confirms `+BCS` with `AT+BCS` | on hardware | `src/hfp.c:ag_audio`, `hfp_ag_codec_failed`, `hf_line`; `docs/voice.md` "Hardware" (board-to-board mSBC and CVSD; fallback in `test/voice/test_rfcomm_hfp.c:test_hfp_msbc_fallback`) |
| HFP/HSP volume gains (`AT+VGS`, `AT+VGM`, `+VGS`, `+VGM`, 0..15) | accepts `AT+VGS`/`AT+VGM`, sends `+VGS: N` (HFP) or `+VGS=N` (HSP) | sends `AT+VGS`/`AT+VGM` after SLC and on change, parses `+VGS`/`+VGM` | on hardware | `src/hfp.c:ag_command`, `hf_gain`, `hf_line`; `docs/voice.md` "Hardware" (`AT+VGS`/`AT+VGM` at SLC board-to-board; full gain exchange in `test/voice/test_rfcomm_hfp.c:test_hfp_pair`) |
| HSP 1.2 (`AT+CKPD=200`, `RING`, `+VGS=`, `+VGM=`) | answers `AT+CKPD=` (in both HSP AG and HFP AG) to answer call or toggle audio; rejects non-HSP commands in HSP mode | sends `AT+CKPD=200` (`hfp_hs_button`), answers `RING` | host tests | `src/hfp.c:ag_command`, `hfp_hs_button`, `src/voice_link.c:voice_link_on_sdp`; `test/voice/test_rfcomm_hfp.c:test_hsp_pair`, `test/voice/test_voice_host.cpp:test_connect` |
| Voice codec: CVSD (64 kbit/s, 8 kHz PCM, 289-tap FIR, PLC) | 32-bit fixed-point encode/decode in RAM, pitch-based PLC | 32-bit fixed-point encode/decode in RAM, pitch-based PLC | on hardware | `src/voice_codec.c:cvsd_encode`, `cvsd_decode`, `src/voice_audio.c:voice_audio_rx`; `docs/voice.md` "Hardware" (board-to-board SCO HV3 and eSCO EV3) |
| Voice codec: mSBC (16 kHz wideband speech, H2 framing, 15 blocks, bitpool 26, PLC) | integer SBC encoder + `msbc_wrap`, `msbc_rx_push` + OI decoder, HFP-style PLC | integer SBC encoder + `msbc_wrap`, `msbc_rx_push` + OI decoder, HFP-style PLC | on hardware | `src/voice_codec.c:msbc_wrap`, `msbc_rx_push`, `src/voice_audio.c:voice_audio_tx`, `voice_audio_rx`; `docs/voice.md` "Hardware" (board-to-board eSCO EV3) |
| HFP optional features: 3-way calling (`AT+CHLD`), EC/NR (`AT+NREC`), voice recognition (`AT+BVRA`), in-band ring (`+BSIR`), HF indicators (`AT+BIND`/`+BIEV`), DTMF (`AT+VTS`), voice tag (`AT+BINP`) | feature bits 0, returns `ERROR` | feature bits 0, not sent (caller may send raw AT via `hfp_send_command`) | not implemented | `src/hfp.h` (`HFP_AG_FEATURES`, `HFP_HF_FEATURES`), `src/hfp.c:ag_command`, `docs/voice.md` "Records and channels" |
| HFP eSCO parameter sets S4 and T2 (2-EV3) | feature bit 0 | feature bit 0 | not possible on this radio | `src/hfp.h` (`HFP_AGF_ESCO_S4`, `HFP_HFF_ESCO_S4`), `docs/voice.md` "Records and channels" |

## Security modes

Classic security architecture (`third_party/softbr/p4_bt_classic/src/btc_lmp.cpp`, `btc_host.cpp`, `br_ll/br_crypto.c`,
`src/sbr_store.c`).

| Feature | Initiator | Responder | Status | Evidence |
|---|---|---|---|---|
| SSP Just Works (Security Mode 4 Level 2 equivalent, `NoInputNoOutput`, `Auth_Req = 0x02`, no MITM, E0) | authenticates and enables E0 (7..16 B key) before opening L2CAP | answers SSP and E0 when the central requests them; pairing only while discoverable; before encryption only SDP is served, and unencrypted incoming links end after about 45 s (`BTC_LMP_CLEAR_TICKS`) | on hardware | `p4_bt_classic/src/btc_lmp.cpp:btc_lmp_init`, `start_ssp_pairing`, `p4_bt_classic/src/btc_host.cpp:cb_on_setup_done`, `evt_worker_task`; `README.md` "Status" (commercial headset), `docs/peripheral-role.md` "On the ESP32-C6" and "The end of a link" (board-to-board), `p4_bt_classic/test/host/test_bt_classic.cpp:test_strangers_get_nothing` |
| Legacy PIN pairing (pre-2.1 link-level authentication and E0, `"0000"` / `"1234"` or configured PIN) | automatic fallback when peer lacks SSP | responds to `LMP_in_rand` with `LMP_comb_key` (only while discoverable) | host tests | `p4_bt_classic/src/btc_lmp.cpp:start_legacy_pin_pairing`, `btc_lmp_on_pdu`; `p4_bt_classic/test/host/test_bt_classic.cpp:test_lmp_ssp_and_legacy` and `test_strangers_get_nothing` |
| Persistent bond storage (up to 4 link keys in NVS) | loads saved key for `LMP_au_rand`, stores new keys | loads saved key to answer `LMP_au_rand`, stores new keys | on hardware | `p4_bt_classic/src/btc_bonds.h`, `src/sbr_store.c`, `p4_bt_classic/src/btc_host.cpp:connect_internal`; `README.md` "Status" (commercial headset), `docs/peripheral-role.md` "On the ESP32-C6" (board-to-board) |
| Security Mode 1 (non-secure) and Security Mode 2 (per-PSM security database) | central always authenticates and encrypts before L2CAP | no per-PSM security database | not implemented | `p4_bt_classic/src/btc_lmp.cpp:start_auth_or_pairing_if_ready`, `p4_bt_classic/src/btc_host.cpp:evt_worker_task` |
| SSP Numeric Comparison (user confirmation), Passkey Entry, Out of Band (OOB), MITM protection | `NoInputNoOutput` and `OOB = 0` fixed | `NoInputNoOutput` and `OOB = 0` fixed; `br_ssp_g` exists in `br_crypto.c` but is unused in LMP | not implemented | `p4_bt_classic/src/btc_lmp.cpp:btc_lmp_init`, `br_ll/br_crypto.c:br_ssp_g` |
| Secure Connections (P-256 ECDH, AES-CCM, Security Mode 4 Level 4) | P-192 and E0 only | P-192 and E0 only | not implemented | `p4_bt_classic/src/btc_lmp.cpp:kLocalFeaturesPage0`, `btc_p192_gen_keypair` |
