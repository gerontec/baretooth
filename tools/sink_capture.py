#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
# Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md
# records the PCM an A2DP sink board sends over its USB port (softbr_a2dp_sink with USB output, examples/a2dp_sink)
# to a WAV file. the format is in components/softbr_a2dp/src/sink_usbpcm.h: blocks with a header, log text in between.
# usage: sink_capture.py [--port /dev/cu.x | --serial USB_SERIAL] [--seconds N] [--log] [--marks FILE] OUT.wav
#        sink_capture.py --in raw.bin OUT.wav   (a recording of the port's bytes)
# a change of the sample rate or channels starts a new file (OUT-2.wav, ...); blocks lost on the way become silence
import argparse
import os
import struct
import sys
import time
import wave

MAGIC = b'SBRP'
HEADER = 16
FRAMES_MAX = 512
FLAG_GAP = 0x01
ESPRESSIF_VID = 0x303A


def crc16(data, crc=0xFFFF):
    # CRC-16/CCITT-FALSE: binascii.crc_hqx is the same polynomial, started from a value of our choice
    import binascii
    return binascii.crc_hqx(data, crc)


class Parser:
    """Feed it the port's bytes; blocks() gives (rate, channels, flags, number, pcm) and text() the bytes between."""

    def __init__(self):
        self.buf = bytearray()
        self.skipped = bytearray()
        self.bad = 0

    def feed(self, data):
        self.buf += data

    def text(self):
        out = bytes(self.skipped)
        self.skipped.clear()
        return out

    def blocks(self):
        b = self.buf
        while True:
            at = b.find(MAGIC)
            if at < 0:
                keep = max(0, len(b) - len(MAGIC) + 1)  # the magic may be cut off at the end
                self.skipped += b[:keep]
                del b[:keep]
                return
            if at > 0:
                self.skipped += b[:at]
                del b[:at]
            if len(b) < HEADER:
                return
            frames, ch, flags, rate, number, crc = struct.unpack_from('<HBBIHH', b, 4)
            if not (1 <= frames <= FRAMES_MAX and ch in (1, 2) and 8000 <= rate <= 96000):
                self.skipped += b[:1]
                del b[:1]
                continue
            size = HEADER + frames * ch * 2
            if len(b) < size:
                return
            if crc16(bytes(b[:14]) + bytes(b[HEADER:size])) != crc:
                self.bad += 1
                self.skipped += b[:1]
                del b[:1]
                continue
            pcm = bytes(b[HEADER:size])
            del b[:size]
            yield rate, ch, flags, number, pcm


class Recorder:
    def __init__(self, path):
        self.base, self.ext = os.path.splitext(path)
        self.files = 0
        self.wav = None
        self.fmt = None
        self.next = None
        self.frames = 0
        self.total = 0.0
        self.blocks = 0
        self.lost = 0
        self.marks = None
        self.restarts = 0
        self.gaps = 0

    def open(self, rate, ch):
        self.close()
        self.files += 1
        path = self.base + ('' if self.files == 1 else f'-{self.files}') + (self.ext or '.wav')
        self.wav = wave.open(path, 'wb')
        self.wav.setnchannels(ch)
        self.wav.setsampwidth(2)
        self.wav.setframerate(rate)
        self.fmt = (rate, ch)
        self.frames = 0
        print(f'writing {path}: {rate} Hz, {ch} channel(s)', file=sys.stderr)

    def close(self):
        if self.wav:
            self.wav.close()
            self.wav = None

    def put(self, rate, ch, flags, number, pcm):
        if self.fmt != (rate, ch):
            self.open(rate, ch)
            self.next = None
        frames = len(pcm) // (2 * ch)
        if self.next is not None and number != self.next:
            missing = (number - self.next) & 0xFFFF
            if missing * frames <= 5 * rate:
                # the lost blocks' size is not known: they are taken to be as long as this one
                self.lost += missing
                self.mark('lost', missing * frames)
                self.add(bytes(missing * frames * 2 * ch), missing * frames)
            else:
                self.restarts += 1  # the board started again: its numbers begin at 0
        if flags & FLAG_GAP and self.blocks:
            self.gaps += 1
            self.mark('gap', frames)
        self.next = (number + 1) & 0xFFFF
        self.blocks += 1
        self.add(pcm, frames)

    def mark(self, what, frames):
        # where in the file blocks were lost on the way (or the board played a gap): for tools/tone_check.py --marks
        if self.marks:
            self.marks.write(f'{what} {self.frames / self.fmt[0]:.6f} {frames / self.fmt[0]:.6f}\n')

    def add(self, pcm, frames):
        self.wav.writeframes(pcm)
        self.frames += frames
        self.total += frames / self.fmt[0]


def find_port(serial_no):
    from serial.tools import list_ports
    ports = [p for p in list_ports.comports() if p.vid == ESPRESSIF_VID]
    if serial_no:
        ports = [p for p in ports if (p.serial_number or '').upper() == serial_no.upper()]
    if len(ports) != 1:
        sys.exit('no Espressif USB port found' if not ports else
                 'several Espressif boards on USB, pick one with --port: ' + ', '.join(p.device for p in ports))
    return ports[0].device


def chunks(args):
    if args.infile:
        with open(args.infile, 'rb') as f:
            while True:
                data = f.read(4096)
                if not data:
                    return
                yield data
    import serial
    s = serial.Serial(args.port or find_port(args.serial), 115200, timeout=0.2)
    print(f'reading {s.port}', file=sys.stderr)
    while True:
        yield s.read(max(1, s.in_waiting))


def main():
    ap = argparse.ArgumentParser(description='record the PCM of an A2DP sink board from its USB port to a WAV file')
    ap.add_argument('out', help='the WAV file')
    ap.add_argument('--port', help='serial port (default: the only Espressif USB port)')
    ap.add_argument('--serial', help='USB serial number of the board')
    ap.add_argument('--in', dest='infile', metavar='FILE', help='read bytes recorded from the port instead')
    ap.add_argument('--seconds', type=float, help='stop after this much audio')
    ap.add_argument('--log', action='store_true', help="print the board's log lines that came in between")
    ap.add_argument('--marks', metavar='FILE', help='write where blocks were lost (seconds into the file, length)')
    args = ap.parse_args()

    parser, rec = Parser(), Recorder(args.out)
    rec.marks = open(args.marks, 'w', buffering=1) if args.marks else None
    line = b''
    shown = 0.0
    try:
        for data in chunks(args):
            parser.feed(data)
            for block in parser.blocks():
                rec.put(*block)
            text = parser.text()
            if args.log and text:
                line += text
                *done, line = line.split(b'\n')
                for raw in done:
                    print('board: ' + raw.decode(errors='replace').rstrip(), file=sys.stderr)
            if not args.infile and rec.total >= shown + 1.0:
                shown = rec.total
                print(f'\r\033[K{shown:8.1f} s', end='', file=sys.stderr, flush=True)
            if args.seconds and rec.total >= args.seconds:
                break
    except KeyboardInterrupt:
        pass
    finally:
        rec.close()
        if rec.marks:
            rec.marks.close()
    print(f'\r\033[K{rec.blocks} blocks, {rec.total:.3f} s, {rec.lost} blocks lost, {parser.bad} damaged, '
          f'{rec.gaps} gaps at the board, {rec.restarts} restarts', file=sys.stderr)
    if not rec.blocks:
        sys.exit('no PCM received (is the board an A2DP sink with USB output, and a source streaming?)')


if __name__ == '__main__':
    main()
