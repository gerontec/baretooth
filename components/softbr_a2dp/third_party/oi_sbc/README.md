# OI SBC decoder

The decoder half of the SBC codec by Open Interface North America, as shipped in Android's Bluedroid. Taken from
ESP-IDF v5.5.5, `components/bt/host/bluedroid/external/sbc/decoder` (commit
`b774170ff46c393eeb5e495ea37936038d3f4f4f`), with Espressif's mSBC support. Codec version string upstream: "v1.5".
Apache License 2.0 ([LICENSE](LICENSE)); every file keeps its header.

- `srce/`, `include/`: unchanged files of that directory, only those the decoder needs.
- `shim/`: not from upstream, under this library's own licence. Small stand-ins for three headers: `common/bt_target.h` (a Bluedroid configuration
  header), `oi_utils.h` (pulls in five more headers for one macro) and `oi_cpu_dep.h` (32-bit types that are 64 bits
  wide on a 64-bit host).

Left out: `decoder-oina.c` (decoding without headers), `framing-sbc.c` (debug output), `oi_codec_version.c` and the
headers nothing here includes.

Used through `src/sbc_dec.h`. Its tests are in `test/sink`.
