# br_sniff: a Basic Rate sniffer for ESP-SDR captures

`tools/br_sniff.py` decodes Bluetooth Classic Basic Rate packets from I/Q bursts captured by a third ESP32 running the
ESP-SDR burst firmware, either live over its serial port or from saved `.npy` files. It is meant as the over-the-air
judge of hardware tests: it reports what is on the air, how sure it is, and when the packets start, and it says so
when it cannot tell.

What it does:

- finds the sync words of the LAPs you give (and of GIAC, `9E8B33`) in every whole 1 MHz channel inside the capture
  bandwidth, with a limit on sync word bit errors, and reports the errors;
- recognises ID packets (68 bits, nothing after the sync word);
- reads the header under all 64 whitening seeds and accepts a reading only when its HEC matches the UAP you give;
  reports CLK6-1 (the seed, which is X4-0 with a leading 1 on page and inquiry FHS), LT_ADDR, type, FLOW, ARQN, SEQN;
- decodes the payload of NULL, POLL, FHS, DM1, DH1, DM3, DH3, DM5 and DH5 (when the capture holds it): length, LLID,
  CRC and the bytes; FHS fields (address, class, LT_ADDR, CLK27-2);
- times the first sync bit of every packet, and for packet pairs in one capture gives the start-to-start distance and
  its error on the 625 us grid;
- prints one line per packet, or JSON lines, and a summary at the end.

It does not decrypt (no E0), does not follow the hop sequence (it sees what lands inside the capture bandwidth), and
does not decode EDR, SCO or eSCO payloads (HV, EV and DV headers are reported, their payloads are not).

## Requirements

Python 3 with `numpy` and `pyserial` (`pip install numpy pyserial`). The tests also need a C compiler (`cc`) to build
the packet encoder of `components/softbr_a2dp/third_party/softbr/br_ll` into a small shared library.

## Live capture

```sh
tools/br_sniff.py --port /dev/cu.usbmodem1 --mhz 2441 --addr 00:11:22:33:44:55 --count 200 --save run1.npy
```

This opens the port at 2 Mbaud, sends `SYNC` and drops whatever came before the echo (opening some ports resets the
board). It checks with `INFO` that it is a burst receiver and with `LIMITS?` that the rate is offered. Then it tunes
with `FREQ`, sets the gain and takes `--count` captures with `CAP16` (or `CAP20` with `--bits 10`). Each capture's
CRC32 is checked; a capture that fails it is dropped and taken again after a new `SYNC`. `RELEASE` is sent at the end
and on Ctrl-C. `--count 0` runs until Ctrl-C.

`--save run1.npy` writes the captures as complex64, one row per capture, and `run1.json` beside it with the centre
frequency, rate, sample count, the capture time the receiver reported for each capture and the host time of each.

| Option | Default | Meaning |
| --- | --- | --- |
| `--mhz` | (needed) | centre frequency in whole MHz |
| `--rate` | 6 | ESP-SDR rate code: 5 = 4 MS/s, 4 = 8 MS/s, 6 = 16 MS/s, 0 = 80 MS/s, ... |
| `--samples` | 16380 | samples per capture (the receiver's maximum) |
| `--count` | 10 | captures, 0 = until Ctrl-C |
| `--gain` | `hw` | `hw` for the receiver's AGC or a manual gain index |
| `--bits` | 8 | 8 (`CAP16`) or 10 (`CAP20`) bits per component |
| `--save` | | `.npy` file for the raw captures |

A capture is 16380 samples at most: about 1 ms at 16 MS/s (15 channels), 2 ms at 8 MS/s (7 channels), 4 ms at
4 MS/s (3 channels). Pick the rate for what has to be seen: a pair of 1-slot packets fits in 1 ms; a DH3 with more
than about 110 bytes, or a DH5, needs 8 or 4 MS/s.

## Saved captures

```sh
tools/br_sniff.py run1.npy --addr 00:11:22:33:44:55
tools/br_sniff.py old.npy --mhz 2441 --rate 6 --lap 334455:22 --json > old.jsonl
```

A `.npy` file holds complex samples, one capture per row (or a single capture). The centre frequency and rate come
from the `.json` beside it when there is one; otherwise give `--mhz` and `--rate` (code) or `--fs` (MS/s).

## What to look for

| Option | Meaning |
| --- | --- |
| `--addr 00:11:22:33:44:55` | a device: its LAP (`334455`) and UAP (`22`); repeat for more |
| `--lap 334455[:22]` | a LAP, with the UAP if known (without it the header cannot be checked) |
| `--no-giac` | do not look for the GIAC sync word (looked for by default, with UAP 0 as inquiry uses) |
| `--max-errors 6` | sync word bit errors accepted |
| `--lt-addr 1` | LT_ADDR in use; settles headers that could be read two ways (see below) |
| `--bursts` | also list bursts in which no known sync word was found |
| `--bytes 16` | payload bytes shown per text line, 0 = all |
| `--json` | JSON lines instead of text |

A connection uses the sync word of the central's LAP and its UAP for the HEC and CRC. Paging uses the sync word of the
paged device's LAP and that device's UAP. So `--addr` of the central covers the connection, `--addr` of the
peripheral covers the page and the FHS that answers it, and GIAC covers inquiry.

## Output

One line per packet:

```text
cap 0 t    79.985 us ch 37 (2439 MHz) LAP 334455 sync-err 0 POLL clk 20 lt 1 flow 1 arqn 1 seqn 0 | 18.2 dB cfo +38 kHz h 0.49
cap 0 t   705.391 us ch 42 (2444 MHz) LAP 334455 sync-err 0 DH1 clk 21 lt 1 flow 1 arqn 1 seqn 0 len 18 llid 2 CRC ok [00 01 02 03 04 05 06 07 08 09 0a 0b 0c 0d 0e 0f ...] | 18.1 dB cfo -24 kHz h 0.33 | +625.41 us = 1 x 625 +0.41
```

- `cap`: capture number; `t`: time of the first sync word bit from the start of the capture;
- `ch`: RF channel (MHz - 2402) of the 1 MHz channel the packet is in;
- `sync-err`: sync word bits that differ from the LAP's sync word;
- the header, then for payload packets the length, LLID, the CRC verdict and the bytes (without the payload header);
- the packet's SNR (signal against everything that is not the remodulated packet, per 1 MHz), its carrier offset
  against the receiver, and the modulation index it was sent with (0.32 for Classic radios, about 0.5 for ESP32 LE
  radios);
- for a packet after another of the same LAP in the same capture: the start-to-start distance, the nearest whole
  number of slots and the error against it. Two ID packets are measured on the half-slot grid (page and inquiry send
  them every 312.5 us), shown as 0.5 slot steps.

Other things a line can say instead of a header:

| Type | Meaning |
| --- | --- |
| `ID` | the sync word and nothing after it |
| `NULL or POLL ... (ambiguous)` | two header readings fit, see below |
| `bad header` | something follows the sync word, but no whitening seed gives a matching HEC for the UAP |
| `no UAP` | the LAP was given without a UAP |
| `cut` | the capture ends inside the header |

CRC verdicts:

| CRC | Meaning |
| --- | --- |
| `ok` | the CRC matches; the bytes are shown |
| `bad` | the CRC fails and the packet shows bit errors: FEC blocks beyond repair, or a length that fits the burst, or an FHS (never encrypted) |
| `n/a (encrypted?)` | the CRC fails, the header is fine, and nothing shows bit errors: what an encrypted payload looks like. Length and LLID are not shown, they are encrypted too |
| `truncated` | the capture ends inside the payload |

The rule behind `bad` and `n/a`: encryption covers the payload header, so an encrypted packet's length field is random
and does not match the length of the burst, while a damaged unencrypted packet's length usually does. The burst end
is measured from the signal power (see `tail_bits` in the JSON), so at low SNR or with another transmitter right after
the packet, a damaged packet can be reported as `n/a (encrypted?)`.

### Two readings of one header

The HEC cannot pick the whitening seed on its own. For every header that passes, the complement of its clock (63 -
CLK6-1) also passes, with LT_ADDR xor 6, ARQN and SEQN inverted and a type changed in pairs: NULL/POLL, FHS/DM1,
DH1/HV1, DM3/DH3, DM5/DH5, AUX1/DV, HV2/HV3, EV4/EV5. The sniffer settles them, in this order, by:

1. `crc`: only one reading's payload passes its CRC;
2. `lt_addr`: only one reading has an LT_ADDR given with `--lt-addr`;
3. `clock`: another packet of the same piconet n slots away in the same capture has clock c, so this one has c + n
   (only one combination of readings agrees for n other than 0 and 32; this also settles a lone POLL and NULL pair).

The JSON says which in `settled_by`. A packet nothing settles is shown with both readings and counted as `NULL|POLL`
(or the pair it is). With `--lt-addr` the usual LT_ADDR 1 settles everything except headers whose twin is in use too.

### JSON lines

`--json` prints one object per line: `{"record": "packet", ...}` for each packet, `{"record": "burst", ...}` with
`--bursts`, and a final `{"record": "summary", ...}`. Each packet record includes all fields of the text line plus
`header_flips` (header bits the majority vote overruled), `settled_by`, `fec_fixed`, `burst_us`, `tail_bits`, `fhs`,
and `readings` when ambiguous.

`tail_bits` is the burst length after the end of the packet. An ESP32 sending Basic Rate through its LE modem adds the
pad to a whole byte and 24 CRC bits, so about 24 to 32; a Classic radio shows 0 to 2. It is measured from the power
envelope, to a few bits at good SNR.

### Summary

Packet counts per type, CRC verdicts, bursts without a known sync word, the captures in which 256-sample spikes were
blanked, and for each kind of pair (packet pairs, ID pairs) and slot distance the distribution of the grid error:
count, mean, standard deviation, minimum, 5th percentile, median, 95th percentile, maximum and a histogram in 1 us
bins.

## How it works

1. DC offset removal, then the 256-sample spikes: positions within the 256-sample block whose median magnitude or
   median jump stands out over the whole capture are set to zero. Nothing is blanked when nothing stands out. (In the
   saved 16 MS/s captures this was written against, no such spike was found in magnitude, phase or spectrum; the
   blanking is tested with synthetic spikes.)
2. One FFT of the capture; each whole 1 MHz channel inside the bandwidth is cut out with a raised-cosine filter and
   brought to 8 samples per symbol, whatever the capture rate, so 4, 8 and 16 MS/s go through the same code.
3. Sync search: the one-symbol phase turns of each channel are correlated with those the sync word would make at
   h 0.4, which finds both h 0.32 and h 0.5. The peak gives the start and the carrier offset.
4. Refinement on the known sync word: timing (to a few hundredths of a microsecond), carrier offset and modulation
   index are fitted to the waveform the sync word must have.
5. Bits: each bit is decided by which of all 7-bit patterns around it best explains 5 symbols of signal, without phase
   reference. Carrier drift is tracked from the decisions, in pieces of 400 bits.
6. Header: majority vote over the three copies of each bit, all 64 whitening seeds, HEC; at most 8 of the 54 bits may
   disagree with their vote.
7. Payload: FEC 2/3 where the type uses it (single errors corrected), whitening continued from the header, payload
   header, CRC-16 with the UAP.

The packet format code is checked bit for bit against the C encoder of this repository (`br_air.c`, `br_proto.c`):
sync words, HEC, CRC, FEC 2/3 and whole packets of every type from `br_air_build_packet_tx` and
`br_air_tx_to_bitstream`.

## Tests

```sh
python3 tools/test_br_sniff.py          # unit tests, about 10 s
python3 tools/test_br_sniff.py rates 60 # decode rate per SNR, about 2 min
```

The unit tests build the C encoder with `cc`, compare the Python packet format with it, and decode synthetic captures
from a GFSK modulator of their own (BT 0.5, Gaussian on a 64 MHz grid, power ramps, 8-bit rounding, DC offset). They
cover every packet type at 4, 8 and 16 MS/s, h 0.32 and 0.5, carrier offset up to 150 kHz, ESP32 framing (LE preamble,
access address and length before the sync word, 24 CRC bits after it) and native framing, and 256-sample spikes at
16 MS/s. They also test ID packets, inquiry FHS with an X seed, 5-slot packets, POLL/NULL pairs settled by the clock,
encrypted and damaged payloads, timing of fractional starts with a 30 ppm sample clock error, and noise and foreign
bursts that must give no packet. The live path runs against a fake serial port that follows the protocol (boot output
before the `SYNC` echo, `CAP16` and `CAP20`, a CRC32 failure, `ERR busy`), and the saved file must decode to the same
packets.

### Measured decode rates

`rates 60`: 60 captures per point, each one packet of a random type (ID, POLL, DM1, DH1, DM3, DH3; random length,
clock and ARQN) in a full 16380-sample capture, random channel, carrier offset within 150 kHz, ESP32 framing, spikes
at 16 MS/s. SNR is signal to noise in 1 MHz, which at 1 Mb/s is Eb/N0. "Header": every header field right (ID
packets: recognised as ID). "All ok": header and payload right with CRC ok (ID and POLL count when the header is
right). "Wrong": anything claimed that is not true.

| MS/s | h | 4 dB | 6 dB | 8 dB | 10 dB | 12 dB | 14 dB | 17 dB | 20 dB |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| 4 | 0.32 | 28 / 10 | 83 / 33 | 100 / 48 | 100 / 60 | 100 / 88 | 100 / 98 | 100 / 100 | 100 / 100 |
| 4 | 0.5 | 72 / 32 | 97 / 45 | 100 / 75 | 100 / 98 | 100 / 100 | 100 / 100 | 100 / 100 | 100 / 100 |
| 8 | 0.32 | 30 / 8 | 78 / 27 | 95 / 48 | 100 / 63 | 100 / 85 | 100 / 98 | 100 / 100 | 100 / 100 |
| 8 | 0.5 | 50 / 28 | 88 / 55 | 98 / 90 | 98 / 95 | 100 / 100 | 100 / 100 | 100 / 100 | 100 / 100 |
| 16 | 0.32 | 22 / 10 | 78 / 30 | 95 / 38 | 100 / 73 | 100 / 95 | 100 / 100 | 100 / 100 | 100 / 100 |
| 16 | 0.5 | 47 / 27 | 90 / 58 | 100 / 83 | 100 / 100 | 100 / 100 | 100 / 100 | 100 / 100 | 100 / 100 |

Percent header right / all ok. Sync words were found (h 0.32 / h 0.5) in 37 to 40 % / 83 to 87 % of captures at
4 dB, 82 to 88 % / 100 % at 6 dB, and in all from 10 dB. Timing error of the first sync bit: 10 to 45 ns rms from
10 dB up, 50 to 95 ns at 4 dB.
Wrong claims: 2 of the 2880 captures, both at 4 dB (8 MS/s, h 0.5), a POLL and a DM3 whose damaged header passed the
HEC under another seed.

### Real captures

Earlier ESP-SDR captures at 16 MS/s, 2441 MHz: 300 captures taken during an inquiry gave 72 GIAC ID packets from two
transmitters, one at h 0.31 and about +10 kHz (a Classic radio), one at h 0.49 (an ESP32 LE radio), and no other
packet. 200 captures of another inquiry attempt gave none: their best GIAC match had 15 bit errors, so nothing was
sent there. 300 captures of paging, whose device address was not given, gave no packets either.

## Known weaknesses

- Below about 6 dB, a damaged header can pass the HEC under another whitening seed: trying all 64 seeds leaves the
  8-bit HEC about 2 bits of protection, `--lt-addr` adds 3. Payload packets are then caught by their CRC; NULL, POLL
  and ID are not. Use `snr_db` to judge a header-only packet.
- A lone NULL or POLL is ambiguous without `--lt-addr` or another packet of the piconet in the capture.
- Payloads at h 0.32 need about 14 dB for 98 % or more; long DH3 at 8 to 10 dB fail more often than short packets.
- `bad` against `n/a (encrypted?)` rests on the burst length from the power envelope (see above).
- At 16 MS/s a capture is 1 ms: long 3-slot and all 5-slot packets come out `truncated`.
- Channels at the edge of the capture bandwidth (for example 2434 and 2448 MHz at 16 MS/s around 2441) see the
  receiver's filter roll-off; packets there need more SNR.
- Times come from the receiver's sample clock: its crystal error (tens of ppm) scales all distances, about 0.01 us
  over 625 us.
- Pair timing is between consecutive packets of the same LAP. During inquiry and page, IDs from different
  transmitters share the GIAC or DAC sync word and are not on a common grid; their pair errors mean little.
- The FHS `parity34` field is compared with the low 34 bits of the sync word as sent (the convention of `br_proto.c`)
  in `parity_is_sync_low34`; it is reported, not used.
- The live serial path has only run against the fake port of the tests, not against a receiver.
- The 256-sample spike handling is checked against synthetic spikes only; none were seen in the saved captures.
