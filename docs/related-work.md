# Related work

## BBC: Enabling BLE to Support Bluetooth Classic (NSDI 2026)

Hsun-Wei Cho and Kang G. Shin, University of Michigan. 23rd USENIX Symposium on Networked Systems Design and
Implementation, pages 267 to 278. <https://www.usenix.org/conference/nsdi26/presentation/cho>

The same idea as this library: a BLE-only radio sends and receives Classic Basic Rate packets as raw GFSK bits, and
everything else (access codes, header and HEC, CRC, whitening, FEC, hopping, paging, ARQ, LMP, SAFER+ and E0) is
done in software. They stream SBC (bitpool 53, 328 kbit/s), AAC and aptX to unmodified headphones (Sennheiser
CX150, Sony SBH20, AirPods 2, Sennheiser Momentum 2).

### How they did it

| | BBC | This library |
|---|---|---|
| Radio | TI CC2540 (8051) over USB | ESP32-C3, S3, C6 |
| Where the software runs | a Linux kernel driver on a PC (BlueZ and PulseAudio above it) | on the radio's own CPU (160 MHz RISC-V or Xtensa), host stack included |
| Access code on air | BLE access address = the first 4 bytes of the 72-bit access code, the remaining 5 bytes at the start of the payload | BLE access address `0x55555555` with the whole sync word in the payload, or the sync word's low 32 bits as the access address (`br_air.c`) |
| RX length | fixed: 42 bytes after a 1-slot transmission, 14 after a 3-slot one (the CC2540 takes a set length) | the modem reads a length byte from the sync word: a LAP chosen so that byte is 46 (`br_derive_c6_bdaddr`); `max_len` caps it on the peripheral role |
| Modulation | deviation set to 160 kHz (`MDMCTRL0`), inside Classic's 140 to 175 kHz | factory BLE deviation (about 250 kHz, h about 0.5); headsets accept it. A C6 register pair for h about 0.33 exists, off by default (`br_c6_set_br_mod`) |
| Paging | the whole 6-packet exchange pre-generated with a fixed X, repeated until it works | trains of the standard, the N=1 FHS prepared with each ID, page ahead, adaptive (`br_engine.c`, M2 and M5) |
| Timing | ping-pong: the chip sends a packet every 2.5 ms (4 slots) at a fixed timer value; the driver supplies the next one in between | the engine picks the earliest slot the radio can still take, with the build time measured and allowed for |
| E0 | own implementation; keystream for the next transmit slot computed ahead | the same (M1 `ks_ahead`, and M3 for the slot) |
| AFH | none (named as future work) | `LMP_set_afh` with an adaptive map |
| Roles | central and audio source only | central and peripheral; source and sink |
| Results | DH3 at 557 kbit/s and 4.86% PER at 10 m (FTS4BT sniffer); SBC 328 kbit/s without glitches; 12 to 16 ms more latency than a CSR dongle | see `docs/peripheral-role.md` and the bench notes |

### What it means for this work

1. **A short RX after our 3-slot packets doubles the central's DH3 rate.** BBC listens for only 14 bytes after a
   3-slot packet: enough for the peer's header and its ARQN, which is all a headset sends back while audio flows.
   The RX then ends about 200 us into the answer slot, and the next 3-slot packet can go at the next central slot:
   one DH3 every 2.5 ms, 557 kbit/s on air. Our central listens with the modem's own length (46 bytes, about
   430 us), which is why its 3-slot pairs went every 3.75 to 5 ms in the sound trials. A peer that does answer with
   data after a 3-slot packet is cut off and gets a NAK; it sends again after our next 1-slot packet (POLL or
   DM1), which listens long. The C6 can cap the length in `ls[2]` and the C3 has RXMAXBUF (8 bits), per the RE notes
   in `docs/re/`; whether the RX then ends early is probe P8 (C3) and P13 (C6). Engine side: a knob that sets
   `max_len` to 14 for the RX after a 3-slot packet, the existing quick polling after peer data, then the sound
   trials again.
2. **160 kHz deviation.** BBC transmits within Classic's range; we transmit at BLE's. Headsets accept ours, but their
   receivers are built for h about 0.32, so range and PER may be better at 160 kHz. The C6 pair (`0x600A200C[11:8]`,
   `0x600A20EC[31:24]`) gives h about 0.33 without touching the receiver; we still need to find the equivalent for the
   C3. `br_sniff` reports h for every burst, so an A/B at 1, 5 and 10 m with the same headset is cheap.
3. **E0 beyond the test vectors.** BBC reports an open-source E0 that passes the specification's test vectors yet is
   wrong for most addresses. Ours passes the four sample sets of Vol 2 Part G and works with every headset tried,
   but those links all used our own few central addresses. As a peripheral the keystream uses the phone's address,
   so one wrong address class would break encryption with some phones only. Done 2026-12-17: 5,000
   random addresses, keys and clocks (467,522 bytes of key stream) equal to `host/e0_ref.py`, written separately from
   the specification's text and sample data; `cd host && make e0` repeats it with 500.
4. **Extra POLLs after the FHS.** BBC found that AirPods often ignore the first POLL of a new connection and sends
   two more. Our central sends up to 32 (`BR_STATE_NEW_CONN_POLL`), so nothing to change; worth keeping in mind for
   the peripheral role, whose central may be such a device.
5. **Paging.** A fixed X meets a scanning device only when its scan frequency comes round to X: up to 32 page scan
   periods (about 41 s at R1). Our trains reach it within one or two scan windows; nothing to take over.
6. **How to measure.** Their tables are a useful template for ours: PER and throughput per packet type at 1, 5 and
   10 m from a sniffer (theirs FTS4BT, ours `br_sniff` on ESP-SDR), acknowledged against sent packets during a minute
   of streaming per headset, and end-to-end latency against a reference dongle. AirPods lose about 18 to 20% of
   packets even with a Qualcomm chip, so a high PER with them is not ours alone.
7. **Before publishing.** The paper is prior art next to ours; cite it in the README. A university group may also
   have filed patent applications on the method, so a search on the authors and the University of Michigan is worth
   doing before the public release.
