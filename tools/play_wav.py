#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
# Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md
# plays audio files on Bluetooth headphones through a board running examples/a2dp_wav.
# any format afconvert (macOS) or ffmpeg can read; converted to 16-bit PCM and sent over the board's USB port.
# usage: play_wav.py [--port /dev/cu.x | --serial USB_SERIAL] [--rate 44100] [--mono] FILE...
# without --port: the board whose USB serial number is --serial, else the only Espressif USB port (VID 0x303A)
import argparse
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import threading
import time
import wave

import serial
from serial.tools import list_ports

ESPRESSIF_VID = 0x303A
ready = threading.Event()
done = threading.Event()
# the board's USB driver drops what does not fit its 8 KB ring, so stay this far ahead of its credits at most
WINDOW = 6144
credit = {'n': 0}
credit_cv = threading.Condition()


def find_port(serial_no):
    ports = [p for p in list_ports.comports() if p.vid == ESPRESSIF_VID]
    if serial_no:
        ports = [p for p in ports if (p.serial_number or '').upper() == serial_no.upper()]
    if len(ports) > 1:
        sys.exit('several Espressif boards on USB, pick one with --port: ' + ', '.join(p.device for p in ports))
    return ports[0].device if ports else ''


def convert(src, dst, rate, channels):
    if shutil.which('afconvert'):
        cmd = ['afconvert', src, dst, '-f', 'WAVE', '-d', f'LEI16@{rate}', '-c', str(channels), '-r', '127',
               '--src-complexity', 'bats']
    elif shutil.which('ffmpeg'):
        cmd = ['ffmpeg', '-loglevel', 'error', '-y', '-i', src, '-ac', str(channels), '-ar', str(rate),
               '-sample_fmt', 's16', dst]
    else:
        sys.exit('needs afconvert (macOS) or ffmpeg to convert audio')
    subprocess.run(cmd, check=True)


def reader(s):
    buf = b''
    while not done.is_set():
        try:
            chunk = s.read(max(1, s.in_waiting))
        except (serial.SerialException, OSError):
            print('\nboard port closed', file=sys.stderr)
            done.set()
            return
        if not chunk:
            continue
        buf += chunk
        *lines, buf = buf.split(b'\n')
        for raw in lines:
            line = raw.decode(errors='replace').rstrip()
            m = re.search(r'SBRK (\d+)', line)
            if m:
                with credit_cv:
                    credit['n'] = max(credit['n'], int(m.group(1)))
                    credit_cv.notify_all()
                line = (line[:m.start()] + line[m.end():]).strip()
                if not line:
                    continue
            if 'A2DP_WAV READY' in line:
                if not ready.is_set():
                    print('board: connected, ready')
                ready.set()
                continue
            if line:
                print(f'\r\033[Kboard: {line}')


def send(s, path, rate, channels):
    with tempfile.TemporaryDirectory() as tmp:
        pcm_path = os.path.join(tmp, 'out.wav')
        convert(path, pcm_path, rate, channels)
        with wave.open(pcm_path) as w:
            frames = w.getnframes()
            data_bytes = frames * channels * 2
            secs = frames / rate
            print(f'playing {os.path.basename(path)}: {secs:.0f} s, {rate} Hz, {channels} ch')
            with credit_cv:
                credit['n'] = 0
            s.write(b'SBRW' + struct.pack('<IHHI', rate, channels, 0, data_bytes))
            sent = 0
            t0 = time.monotonic()
            last = 0
            while not done.is_set():
                with credit_cv:
                    if sent < data_bytes:
                        credit_cv.wait_for(lambda: sent + 2048 - credit['n'] <= WINDOW or done.is_set(), 0.5)
                    else:
                        credit_cv.wait_for(lambda: credit['n'] >= data_bytes or done.is_set(), 0.5)
                    got = credit['n']
                if got >= data_bytes:
                    break
                if sent < data_bytes and sent + 2048 - got <= WINDOW:
                    chunk = w.readframes(2048 // (channels * 2))
                    if not chunk:
                        break
                    s.write(chunk)
                    sent += len(chunk)
                pos = int(got / (channels * 2 * rate))
                if pos != last:
                    last = pos
                    print(f'\r\033[K  {pos:5d} / {secs:.0f} s played', end='', file=sys.stderr, flush=True)
            print(f'\r\033[K  {got / (channels * 2 * rate):5.0f} / {secs:.0f} s in {time.monotonic() - t0:.0f} s',
                  file=sys.stderr)


def main():
    ap = argparse.ArgumentParser(description='play audio files over a softbr_a2dp board (examples/a2dp_wav)')
    ap.add_argument('files', nargs='+')
    ap.add_argument('--serial', help='USB serial number of the board (the ESP32 USB port reports its MAC)')
    ap.add_argument('--port', help='serial port (overrides --serial)')
    ap.add_argument('--rate', type=int, default=44100, help='sample rate sent to the board (default 44100)')
    ap.add_argument('--mono', action='store_true', help='send one channel (half the USB data)')
    ap.add_argument('--wait', type=float, default=180, help='seconds to wait for the board to connect')
    a = ap.parse_args()

    port = a.port or find_port(a.serial)
    if not port:
        sys.exit(f'board {a.serial} not found on USB' if a.serial else 'no Espressif board on USB, give --port')
    s = serial.Serial()
    s.port, s.baudrate, s.timeout = port, 115200, 0.2
    s.dtr = False
    s.rts = False
    s.open()
    threading.Thread(target=reader, args=(s,), daemon=True).start()
    print(f'{port}: waiting for the board to connect to the headphones (up to {a.wait:.0f} s)')
    if not ready.wait(a.wait):
        sys.exit('board did not report a connection; check the headphones are on (and in pairing mode if new)')
    try:
        for path in a.files:
            send(s, path, a.rate, 1 if a.mono else 2)
        time.sleep(1)
    except KeyboardInterrupt:
        print('\nstopped', file=sys.stderr)
    finally:
        done.set()
        s.close()


if __name__ == '__main__':
    main()
