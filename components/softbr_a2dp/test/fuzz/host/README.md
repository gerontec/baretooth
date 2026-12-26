# Classic host fuzzing

libFuzzer targets for the Classic host in
`components/softbr_a2dp/third_party/softbr/p4_bt_classic/src/` and its media path in
`components/softbr_a2dp/src/`. The fuzz input is what a peer sends; local API calls only move the host into
connected, open and streaming states. Each target states its caller contract at the top of the file and copies
peer packets into exact-sized heap buffers so ASan catches reads past their end. Every input rebuilds its state
and the library has no per-link mutable statics (only one-time constant table setup in `br_crypto.c` and
`sbc_enc.c`).

## Targets

- `fuzz_lmp` (`fuzz_lmp.cpp`): `btc_lmp.cpp` and `br_crypto.c`. LMP setup, SSP and PIN pairing, authentication,
  encryption, role switch, power control, SCO and eSCO. Starts idle, paired, connected and with SCO or eSCO open.
- `fuzz_lmp_hold` (`fuzz_lmp.cpp` with `-DBTC_RX_HOLDS_NEXT_SLOT=1`): the same with the port/rwbt voice rule
  (no eSCO window), as built by `components/softbr_a2dp/third_party/softbr/p4_bt_classic/test/host/run.sh`.
- `fuzz_lmp_sc` and `fuzz_pair_sc` (`fuzz_lmp.cpp`, `fuzz_pair.cpp` with `-DSOFTBR_WITH_SECURE_CONNECTIONS=1`): the same with
  P-256, secure authentication and AES-CCM: never E0 on such a link, never a start without an authentication.
- `fuzz_l2cap` (`fuzz_l2cap.cpp`): `btc_l2cap_avdtp.cpp`, `btc_avrcp.cpp`. L2CAP signalling, SDP, AVDTP, AVCTP,
  AVRCP and RFCOMM, as source, sink, streaming and voice.
- `fuzz_avrcp` (`fuzz_avrcp.cpp`): `btc_avrcp.cpp` over an open AVCTP channel as a sink: capabilities,
  notifications, attributes, metadata continuation, keys and absolute volume.
- `fuzz_pair` (`fuzz_pair.cpp`): `btc_lmp.cpp`, two sides that pair while PDUs between them are lost, repeated, changed and
  made up, and their users say yes or no: never a key without the yes that was asked for.
  Some have data from each other passed out of band, right or wrong: never a key when the data is wrong.
- `fuzz_oob` (`fuzz_oob.cpp`): `btc_oob.cpp`, the block that such data travels in, as another device or an NFC tag gives it.
- `fuzz_browse` (`fuzz_browse.cpp`): `btc_browse.cpp` and `btc_ertm.cpp`. Tests a source whose library is browsed,
  searched and added from, and a sink doing the same, over a channel in retransmission mode. Frames have the right
  checksum and numbers, or nearly so.
- `fuzz_cover` (`fuzz_cover.cpp`): `btc_cover.cpp` over the same: a source with a picture that is replaced now and then, and
  a sink that searches a source's service record for the channel and asks for the pictures. `ertm_fuzz.h` is the peer's
  side of the channel for both.
- `fuzz_browse_cover` and `fuzz_cover_items` (the same two files with both options): items with pictures in the lists, and
  those pictures, requested one at a time between track pictures.
- `fuzz_eir` (`fuzz_eir.cpp`): `btc_eir.h`, the name and services in a device's answer to a search.
- `fuzz_media` (`fuzz_media.cpp`): `btc_media_rx.cpp`, `src/sink_media.c`, `src/sink_jbuf.c`, `src/sbc_dec.c` and
  `third_party/oi_sbc`. RTP, SBC payload header, fragmented frames, SBC and mSBC decoding, jitter buffer.

## Run

```sh
components/softbr_a2dp/test/fuzz/host/run.sh [seconds per target, default 60] [target ...]
```

`run.sh` builds each target with `clang -g -O1 -fsanitize=fuzzer,address,undefined -fno-sanitize-recover=all`
(C with `-std=c11`, C++ with `-std=c++17`, and defines and includes from the test scripts), and writes the seeds from
`seeds.py` into `build/seeds/<target>/`. It then runs libFuzzer with `-max_total_time`, `-timeout=10`, `-max_len`,
`-print_final_stats=1`, using a corpus in `build/corpus/<target>/`, logs in `build/logs/<target>.log` and artifacts in
`build/crashes/<target>/`. It prints one summary line per target (`OK` or `CRASH <file>`, runs, coverage),
continues with the next target after a crash, and exits non-zero if any target crashed. Paths are relative to
this directory, and `build/` is ignored by git.

The files of `third_party/oi_sbc/srce/` are built with `-fwrapv` and without the shift and signed-integer-overflow
checks in UBSan, as in `components/softbr_a2dp/test/sink/run.sh`; every other file uses full UBSan.
`seeds.py` writes valid exchanges for the deep states: LMP SSP and PIN pairing with encryption, SCO and eSCO,
streaming AVDTP source and sink, AVRCP metadata continuation and notifications, RTP with SBC frames and mSBC
frames. Its bytes come from `test_bt_classic.cpp` and `test/sink/`.

## Replay a finding

```sh
components/softbr_a2dp/test/fuzz/host/run.sh --replay <target> <file>...
```

This builds `<target>` with `standalone_main.c` (no libFuzzer) using `cc` and `c++` (override with `CC` and
`CXX`), with ASan and UBSan, and feeds each file to `LLVMFuzzerTestOneInput`. Use a file from
`build/crashes/<target>/`, or any seed in `build/seeds/<target>/`.
