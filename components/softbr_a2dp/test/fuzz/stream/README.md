# Stream fuzz targets

libFuzzer targets for the voice and baseband code, built on the host with clang, AddressSanitizer and
UndefinedBehaviorSanitizer. Each target states its caller contract at the top of its source file. Each peer packet is
copied to a heap buffer of its exact length before it is passed on.

## Targets

- `rfcomm`: `src/rfcomm.c` (`fuzz_rfcomm.c`): RFCOMM multiplexer, DLC state, credits, MCC commands and FCS.
- `hfp`: `src/hfp.c` (`fuzz_hfp.c`): HFP 1.8 and HSP 1.2 AT parser and state machine for AG and HF roles.
- `voice_link`: `src/voice_link.c` with `src/rfcomm.c` and `src/hfp.c` (`fuzz_voice_link.c`): SDP attribute lists,
  RFCOMM setup, SLC and audio events.
- `voice_codec`: `src/voice_codec.c` (`fuzz_voice_codec.c`): CVSD encode/decode and mSBC H2 reassembly.
- `air`: `third_party/softbr/br_ll/br_air.c`, `br_fast.c` and `br_proto.c` (`fuzz_air.c`): header, HEC, CRC16, FEC 1/3
  and 2/3, FHS, ACL payload header and EV3/HV3 decoding of arbitrary received bits, and that the interrupt's decoder
  agrees with the general one.
- `engine`: `fuzz_engine.c`, built when that file is present. It links the `br_*.c` files that
  `third_party/softbr/br_ll/sim/run.sh` builds for `sim_duplex`, and `fuzz_engine.c` includes `sim_duplex.c` itself.

## Run

```sh
./run.sh                    # every target, 60 seconds each
./run.sh 10 air rfcomm      # 10 seconds per named target
```

`run.sh` needs `clang` with `-fsanitize=fuzzer`, `clang++`, `gcc` and `python3`. It builds to `build/bin`, runs
`seeds.py` (valid exchanges taken from `test/voice/` and `third_party/softbr/br_ll/test/`, plus stages of
`fuzz_engine.c`), and copies the seeds into `build/corpus/<target>/`. It then runs each target with `-max_total_time`,
`-timeout=10`, `-max_len`, `-print_final_stats=1`, using its corpus in `build/corpus/<target>/` and saving artifacts in
`build/crashes/<target>/`. It prints one summary line per target (`OK` or `CRASH <file>`, runs, `cov`, `ft`) and
exits non-zero if any target crashed. Logs are in `build/logs/<target>.log`. `build/` is ignored by git.

## Replay

```sh
./run.sh --replay air build/crashes/air/crash-...
```

This compiles `standalone_main.c` and the target with `gcc` and ASan/UBSan, then feeds every file named on the
command line to `LLVMFuzzerTestOneInput` once. The `engine` target uses the `-Wl,--wrap=` options that
`fuzz_engine.c` needs, so its replay link needs GNU ld.
