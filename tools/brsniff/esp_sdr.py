# SPDX-License-Identifier: AGPL-3.0-or-later
# Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md
# ESP-SDR burst client, from the protocol description (docs/protocol.md of that project): line commands with one
# reply each, captures as a DATA line followed by binary (I, -Q) samples and a CRC32.
import json
import time
import zlib

import numpy as np

RATES = {0: 80.0, 1: 40.0, 2: 20.0, 3: 10.0, 4: 8.0, 5: 4.0, 6: 16.0, 7: 32.0, 8: 32 / 3, 9: 6.4}
BAUD = 2000000


class SdrError(RuntimeError):
    pass


class Sdr:
    def __init__(self, port, timeout=5.0):
        # port: an open pyserial-like object (read, write, reset_input_buffer)
        self.port = port
        self.timeout = timeout
        self.pending = b''

    def line(self, timeout=None):
        end = time.monotonic() + (timeout or self.timeout)
        while b'\n' not in self.pending:
            if time.monotonic() > end:
                raise SdrError('no reply from the receiver')
            self.pending += self.port.read(max(1, getattr(self.port, 'in_waiting', 0) or 1))
        text, self.pending = self.pending.split(b'\n', 1)
        return text.decode(errors='replace').strip()

    def exact(self, n, timeout):
        end = time.monotonic() + timeout
        while len(self.pending) < n:
            if time.monotonic() > end:
                raise SdrError(f'capture data cut short: {len(self.pending)} of {n} bytes')
            self.pending += self.port.read(n - len(self.pending))
        data, self.pending = self.pending[:n], self.pending[n:]
        return data

    def command(self, text, timeout=None):
        self.port.write((text + '\n').encode())
        reply = self.line(timeout)
        if reply.startswith('ERR'):
            raise SdrError(f'{text}: {reply}')
        return reply

    def sync(self):
        # opening the port may have reset the board: whatever it printed while booting comes before our nonce, and a
        # SYNC sent while it boots is lost, so it goes again every half second until one comes back
        # a board that rebooted on open is let finish its boot log first: a SYNC written while it reboots stalls the
        # port (C6, USB Serial/JTAG)
        quiet_since = time.monotonic()
        give_up = quiet_since + 2.5
        while time.monotonic() < give_up and time.monotonic() - quiet_since < 0.3:
            if self.port.read(max(1, getattr(self.port, 'in_waiting', 0) or 1)):
                quiet_since = time.monotonic()
        if hasattr(self.port, 'reset_input_buffer'):
            self.port.reset_input_buffer()
        self.pending = b''
        end = time.monotonic() + max(self.timeout, 5.0)
        tries = 0
        while time.monotonic() < end:
            tries += 1
            nonce = f'{int(time.time() * 1000) % 100000}{tries % 10}'  # digits only: ESP-SDR answers ERR command to anything else
            self.port.write(f'SYNC {nonce}\n'.encode())
            until = min(end, time.monotonic() + 0.5)
            while time.monotonic() < until:
                try:
                    if self.line(max(0.05, until - time.monotonic())) == f'SYNC {nonce}':
                        return
                except SdrError:
                    break
        raise SdrError('the receiver did not echo SYNC')

    def setup(self, mhz, rate, gain='hw'):
        info = {'info': self.command('INFO')}
        if not info['info'].split()[2:3] == ['burst']:
            raise SdrError(f'not a burst receiver: {info["info"]}')
        try:
            info['limits'] = self.command('LIMITS?')
        except SdrError:
            info['limits'] = None
        rates = offered_rates(info['limits'])
        if rates and not any(abs(r - RATES[rate] * 1e6) < 2 for r in rates):
            raise SdrError(f'rate code {rate} ({RATES[rate]:g} MS/s) is not offered: {info["limits"]}')
        info['freq'] = self.command(f'FREQ {int(mhz)}')
        info['gain'] = self.command('GAIN HARDWARE' if gain == 'hw' else f'GAIN MANUAL {int(gain)}')
        return info

    def capture(self, samples, rate, bits=8):
        # complex samples (I + jQ, the sign of Q restored) and the capture time in microseconds the receiver reports
        name = 'CAP16' if bits == 8 else 'CAP20'
        reply = self.command(f'{name} {samples} {rate}', timeout=self.timeout + 10)
        parts = reply.split()
        if len(parts) != 4 or parts[0] != 'DATA':
            raise SdrError(f'{name}: unexpected reply {reply!r}')
        n, crc, us = int(parts[1]), int(parts[2], 16), int(parts[3])
        raw = self.exact(-(-n * bits * 2 // 8), self.timeout + 10)
        if zlib.crc32(raw) & 0xFFFFFFFF != crc:
            raise SdrError(f'{name}: CRC32 mismatch, capture dropped')
        return unpack(raw, n, bits), us

    def release(self):
        try:
            self.command('RELEASE', timeout=1.0)
        except SdrError:
            pass


def offered_rates(limits):
    try:
        return [float(r) for r in json.loads(limits.split(' ', 1)[1]).get('rates') or []]
    except (AttributeError, IndexError, ValueError, TypeError):
        return []


def unpack(raw, n, bits):
    if bits == 8:
        v = np.frombuffer(raw, dtype=np.int8).astype(np.float32).reshape(-1, 2)[:n]
    else:
        b = np.unpackbits(np.frombuffer(raw, dtype=np.uint8), bitorder='little')[:n * 20].reshape(n, 2, 10)
        v = (b.astype(np.int32) << np.arange(10)).sum(axis=2)
        v = np.where(v >= 512, v - 1024, v).astype(np.float32)
    return (v[:, 0] - 1j * v[:, 1]).astype(np.complex64)


def pack(iq, bits):
    # the receiver's side, for tests: (I, -Q) as signed integers
    v = np.stack((np.real(iq), -np.imag(iq)), axis=1).astype(np.int64)
    if bits == 8:
        return v.astype(np.int8).tobytes()
    b = ((v[:, :, None] & 1023) >> np.arange(10)) & 1
    return np.packbits(b.reshape(-1).astype(np.uint8), bitorder='little').tobytes()


def open_port(name):
    import serial
    # DTR and RTS released before the port opens: on a USB-Serial/JTAG board (C3, C6, S3) the levels pyserial sets
    # while opening can reset the chip into ROM download mode, where it then sits (it did on a C6)
    port = serial.Serial()
    port.port = name
    port.baudrate = BAUD
    port.timeout = 0.2
    port.dtr = False
    port.rts = False
    port.open()
    return port
