# web_player

The board's half of the [web player](../../web): a page in the browser finds the headphones, sends the sound over the
board's USB port and shows what the board reports.

```sh
examples/web_player/build.sh esp32c3|esp32s3|esp32c6
```

Flash it with `idf.py -B build-<target> flash`, or from the page. It uses the chip's own USB port (USB-Serial-JTAG), so
connect that one and not the port of a USB-to-serial chip.

## How it works

The page sends 16-bit PCM in short messages, each with a checksum over its header. ESP-IDF's driver for the USB port
drops what doesn't fit its buffer, so the board tells the page how much sound it has used, and the page never sends more
than fits. The board's buffer takes up to 64 KB and leaves 40 KB of memory to the library. On the C3 that makes 56 KB, a
third of a second.
[`main/web_proto.h`](main/web_proto.h) describes all messages, and [`web/src/proto.js`](../../web/src/proto.js) is
the other end.

A program of your own can use the same messages. `test/run.sh` checks the board's side of them on a computer.
