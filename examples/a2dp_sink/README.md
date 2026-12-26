# a2dp_sink

The board as a Bluetooth speaker: a phone, a computer or another board streams to it, and it plays on an I2S DAC or
sends the sound to a computer over USB.

Run on hardware between boards (ESP32-C3 and ESP32-C6, both roles, with PCM checked over USB; I2S output has also run
on the C6). It has not yet been tested with a phone or computer as the source, nor as a peripheral on the ESP32-S3;
[`docs/peripheral-role.md`](../../docs/peripheral-role.md) has the state of each chip. The board also opens a link
itself at start by paging the source it used last, or one whose address it was built with.

## Build

```sh
examples/a2dp_sink/build.sh esp32c3|esp32s3|esp32c6 [usb] [AA:BB:CC:DD:EE:FF]
```

The address is a source to page first; without one it pages the source it used last. For a first pairing, open the
phone's Bluetooth settings: that makes it ready to pair.

## I2S output (the default)

| Signal | Default GPIO | |
|---|---|---|
| BCLK | 4 | bit clock |
| WS (LRCK) | 5 | word select |
| DOUT | 6 | data to the DAC |
| MCLK | none | most DACs and amplifiers make their own |
| Enable | none | an amplifier's enable pin, switched on before I2S starts and off before it stops |

Change them, the enable pin's polarity and the level at full volume in `idf.py menuconfig`, "A2DP sink example".

## PCM over USB

With `usb` the board sends the decoded sound over its USB port, for boards without an audio output and for tests:

```sh
pip install pyserial
python3 tools/sink_capture.py recording.wav            # until Ctrl-C, or --seconds N
python3 tools/sink_capture.py --log recording.wav      # and print the board's log
```

Each block has a header with a number and a checksum, so the script finds the blocks between the log lines and
turns lost ones into silence (format: `components/softbr_a2dp/src/sink_usbpcm.h`).

## What it prints

The state (waiting, connecting, streaming), the stream's format, the volume the source sets, the track, what the
source's player does (playing or not, repeat and shuffle), and its battery. Every 5 s while playing, it also prints the
jitter buffer's average fill, the drift correction in ppm, and underruns and lost packets. The fill should stay near
the buffer's target of 150 ms; the correction is the difference between the source's clock and the board's, usually
some tens of ppm.
