#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
# Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md
# tests of br_sniff.py on synthetic captures. The packets come from the C encoder of this repository (compiled here
# into a small library), the waveform from a modulator of its own that shares no code with the demodulator.
# usage: test_br_sniff.py            unit tests
#        test_br_sniff.py rates [n]  decode rate per SNR, n captures per point (default 100)
import collections
import contextlib
import ctypes
import functools
import io
import json
import math
import os
import subprocess
import sys
import tempfile
import unittest
import zlib

import numpy as np

import br_sniff
from brsniff import air, demod, esp_sdr, report, sniff

BR_LL = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'components', 'softbr_a2dp', 'third_party',
                     'softbr', 'br_ll')
LAP, UAP = 0x334455, 0x22
TARGETS = [{'lap': LAP, 'uap': UAP}, {'lap': air.GIAC, 'uap': 0}]

SHIM = '''
#include "br_air.h"
#include <string.h>

static int stream(const br_radio_tx_req_t *tx, uint8_t *bits)
{
	uint8_t air[300];
	size_t n = 0;
	if (br_air_tx_to_bitstream(tx, air, sizeof(air), &n) == 0u) return -1;
	for (size_t i = 0; i < n; i++) bits[i] = (air[i >> 3] >> (i & 7u)) & 1u;
	/* the modem's own CRC follows, most significant bit first */
	uint8_t pdu[260] = { tx->tx_hdr, tx->tx_len };
	memcpy(&pdu[2], tx->tx_payload, tx->tx_len);
	uint32_t crc = br_air_ble_crc24(tx->crc_preset_set ? tx->crc_preset : 0x555555u, pdu, 2u + tx->tx_len);
	for (int i = 23; i >= 0; i--) bits[n++] = (crc >> i) & 1u;
	return (int)n;
}

int shim_packet(uint32_t lap, uint8_t uap, uint8_t seed, const uint8_t *h, const uint8_t *body, uint16_t len,
		uint8_t *bits)
{
	br_pkt_hdr_t hdr = { .lt_addr = h[0], .type = h[1], .flow = h[2], .arqn = h[3], .seqn = h[4] };
	br_radio_tx_req_t tx;
	if (!br_air_build_packet_tx(br_syncword_from_lap(lap), uap, seed, &hdr, body, len, NULL, NULL, 0, 0,
			BR_TX_MODE_IN_PAYLOAD, &tx)) return -1;
	return stream(&tx, bits);
}

int shim_id(uint32_t lap, bool ends_with_sync, uint8_t *bits)
{
	br_radio_tx_req_t tx;
	br_air_build_id_tx(br_syncword_from_lap(lap), 0, 0, BR_TX_MODE_IN_PAYLOAD, ends_with_sync, &tx);
	return stream(&tx, bits);
}
'''


@functools.lru_cache(maxsize=1)
def c_encoder():
    d = tempfile.mkdtemp(prefix='br_sniff_')
    with open(os.path.join(d, 'shim.c'), 'w') as f:
        f.write(SHIM)
    lib = os.path.join(d, 'shim.so')
    subprocess.run(['cc', '-O1', '-shared', '-fPIC', f'-I{BR_LL}', '-o', lib, f.name,
                    os.path.join(BR_LL, 'br_air.c'), os.path.join(BR_LL, 'br_proto.c')], check=True)
    c = ctypes.CDLL(lib)
    c.br_syncword_from_lap.restype = ctypes.c_uint64
    c.br_hec_compute.restype = ctypes.c_uint8
    c.br_crc16_compute.restype = ctypes.c_uint16
    c.br_fec23_encode_block10.restype = ctypes.c_uint16
    return c


LEAD = 64       # air bits an ESP32 sends before the first sync word bit


def c_packet(ptype, body=b'', lap=LAP, uap=UAP, seed=0x40, lt=1, flow=1, arqn=1, seqn=0):
    out = (ctypes.c_uint8 * 2400)()
    n = c_encoder().shim_packet(lap, uap, seed, bytes([lt, ptype, flow, arqn, seqn]), body, len(body), out)
    assert n > 0
    return np.array(out[:n], dtype=np.uint8)


def c_id(lap, ends_with_sync=True):
    out = (ctypes.c_uint8 * 400)()
    n = c_encoder().shim_id(lap, ends_with_sync, out)
    return np.array(out[:n], dtype=np.uint8)


def acl_body(ptype, data, llid=2, flow=1):
    word = llid | flow << 2 | len(data) << 3
    return word.to_bytes(2 if ptype in air.MULTISLOT else 1, 'little') + data


def py_packet(ptype, body, lap=LAP, uap=UAP, seed=0x40, lt=1, flow=1, arqn=1, seqn=0, scramble=None):
    # for the 5-slot packets the C encoder has no room for, and for encrypted ones; compared with it on the others
    h10 = lt | ptype << 3 | flow << 7 | arqn << 8 | seqn << 9
    head = air.whiten(air.to_bits(h10 | air.hec(h10, uap) << 10, 18), seed, 0)
    word = air.sync_word(lap)
    trailer = [0, 1, 0, 1] if word >> 63 else [1, 0, 1, 0]
    bits = [air.to_bits(word, 64), np.array(trailer, dtype=np.uint8), np.repeat(head, 3)]
    if ptype not in (air.NULL, air.POLL):
        plain = body + air.crc16(body, uap).to_bytes(2, 'little')
        if scramble is not None:
            plain = bytes(a ^ b for a, b in zip(plain, scramble))
        info = air.whiten(np.unpackbits(np.frombuffer(plain, dtype=np.uint8), bitorder='little'), seed, 18)
        if ptype in air.FEC23:
            info = np.append(info, np.zeros(-len(info) % 10, dtype=np.uint8)).reshape(-1, 10)
            info = np.hstack((info, [air.fec23_parity(b) for b in info])).astype(np.uint8).reshape(-1)
        bits.append(info)
    return np.concatenate(bits)


def native(bits, lead=4):
    # a Classic chip's framing: 4 preamble bits, the packet, nothing after it
    first = int(bits[0])
    return np.concatenate(([(first + i + lead) % 2 for i in range(lead)], bits)).astype(np.uint8)


GRID = 64       # modulator samples per microsecond


def burst(bits, lead, t_us, offset_mhz, total_us, h=0.32, cfo_khz=0.0, ppm=0.0, drift_khz=0.0):
    # unit amplitude GFSK (BT 0.5) on the fine time grid; the bit after `lead` starts at t_us
    t = np.arange(round(total_us * GRID)) / GRID
    pos = (t - t_us) * (1 + ppm * 1e-6) + lead
    idx = np.floor(pos).astype(int)
    on = (idx >= 0) & (idx < len(bits))
    nrz = np.where(on, 2.0 * bits[np.clip(idx, 0, len(bits) - 1)] - 1, 0)
    sigma = math.sqrt(math.log(2)) / (2 * math.pi * 0.5)
    k = np.arange(-2 * GRID, 2 * GRID + 1) / GRID
    g = np.exp(-k ** 2 / (2 * sigma ** 2))
    freq = np.convolve(nrz, g / g.sum(), mode='same') * h / 2
    freq += offset_mhz + cfo_khz / 1000 + drift_khz / 1000 * np.clip((pos - lead) / max(len(bits) - lead, 1), 0, 1)
    ramp = np.clip(np.minimum(pos + 2, len(bits) + 2 - pos) / 2, 0, 1)
    return np.sin(ramp * np.pi / 2) ** 2 * np.exp(2j * np.pi * np.cumsum(freq) / GRID)


def capture(parts, fs, snr_db, rng, us=1000, noise=7.0, spikes=0.0, dc=0.0):
    # 8-bit I/Q the way the receiver delivers it. snr_db: signal to noise in 1 MHz. noise: rms over the whole band
    amp = noise * math.sqrt(10 ** (snr_db / 10) / fs)
    if amp > 100:
        noise, amp = noise * 100 / amp, 100
    step = round(GRID / fs)
    x = np.zeros(round(us * GRID), dtype=complex)
    for p in parts:
        x += amp * p.pop('gain', 1.0) * burst(total_us=us, **p)
    x = x[::step]
    x = x + noise / math.sqrt(2) * (rng.normal(size=len(x)) + 1j * rng.normal(size=len(x))) + dc
    if spikes:
        at = np.arange(rng.integers(256), len(x), 256)
        x[at] += spikes * np.exp(2j * np.pi * rng.random())
    return np.clip(np.round(x.real), -128, 127) + 1j * np.clip(np.round(x.imag), -128, 127)


class Fhs(ctypes.Structure):
    _fields_ = [('parity34', ctypes.c_uint64), ('lap', ctypes.c_uint32), ('eir', ctypes.c_bool), ('sr', ctypes.c_uint8),
                ('sp', ctypes.c_uint8), ('uap', ctypes.c_uint8), ('nap', ctypes.c_uint16), ('cod', ctypes.c_uint32),
                ('lt_addr', ctypes.c_uint8), ('clk27_2', ctypes.c_uint32), ('psm', ctypes.c_uint8)]


def c_fhs(lap, uap, nap, cod, lt, clk27_2):
    f = Fhs(c_encoder().br_syncword_from_lap(lap) & 0x3FFFFFFFF, lap, False, 1, 2, uap, nap, cod, lt, clk27_2, 0)
    out = (ctypes.c_uint8 * 18)()
    c_encoder().br_fhs_pack(ctypes.byref(f), out)
    return bytes(out)


def body_for(ptype, rng, n=None):
    if ptype in (air.NULL, air.POLL):
        return b''
    if ptype == air.FHS:
        return c_fhs(LAP, UAP, 0x0011, 0x240404, int(rng.integers(1, 8)), int(rng.integers(1 << 26)))
    n = int(rng.integers(0, air.MAX_LEN[ptype] + 1)) if n is None else n
    return acl_body(ptype, rng.integers(0, 256, n, dtype=np.uint8).tobytes(), llid=int(rng.integers(1, 4)))


class Truth:
    def __init__(self, ptype, body, lt, clk, flow=1, arqn=1, seqn=0, lap=LAP, uap=UAP):
        self.__dict__.update(ptype=ptype, body=body, lt=lt, clk=clk, flow=flow, arqn=arqn, seqn=seqn, lap=lap, uap=uap)

    def bits(self, framing, scramble=None):
        args = dict(lap=self.lap, uap=self.uap, seed=0x40 | self.clk, lt=self.lt, flow=self.flow, arqn=self.arqn,
                    seqn=self.seqn)
        if framing == 'esp32' and scramble is None and self.ptype not in (air.DM5, air.DH5):
            return c_packet(self.ptype, self.body, **args), LEAD
        b = py_packet(self.ptype, self.body, scramble=scramble, **args)
        if framing == 'esp32':
            # the LE framing around it, as the C encoder builds it for the shorter packets
            pad = -(8 + len(b)) % 8
            lead = np.array([(i + 1) % 2 for i in range(56)] + [(b[0] + 1 + i) % 2 for i in range(8)], dtype=np.uint8)
            return np.concatenate((lead, b, np.zeros(pad, dtype=np.uint8), np.ones(24, dtype=np.uint8))), LEAD
        return native(b), 4

    def matches(self, p):
        # every field the sniffer claims has to be the truth; returns 'ok', 'missed' or what is wrong
        h = p['header']
        if h is None:
            return 'missed'
        want = {'type': self.ptype, 'clk6_1': self.clk, 'lt_addr': self.lt, 'flow': self.flow, 'arqn': self.arqn,
                'seqn': self.seqn}
        bad = [k for k, v in want.items() if h[k] != v]
        pl = p['payload']
        if self.ptype not in (air.NULL, air.POLL):
            data = self.body if self.ptype == air.FHS else self.body[2 if self.ptype in air.MULTISLOT else 1:]
            if pl['crc'] == 'ok' and pl['data'] != data:
                bad.append('data with CRC ok')
            if pl['crc'] != 'ok':
                return 'wrong ' + ','.join(bad) if bad else 'header only'
        return 'wrong ' + ','.join(bad) if bad else 'ok'


def run(x, fs, lt_addrs=None, targets=TARGETS, max_errors=6):
    packets, bursts, spikes = sniff.analyse(x, fs, 2441, targets, max_errors, lt_addrs)
    sniff.pair_timing(packets)
    return packets, bursts, spikes


ALL_TYPES = [air.NULL, air.POLL, air.FHS, air.DM1, air.DH1, air.DM3, air.DH3]


class FormatAgainstC(unittest.TestCase):
    def test_sync_hec_crc_fec(self):
        c = c_encoder()
        rng = np.random.default_rng(1)
        for _ in range(200):
            lap, uap, h10 = int(rng.integers(1 << 24)), int(rng.integers(256)), int(rng.integers(1024))
            self.assertEqual(air.sync_word(lap), c.br_syncword_from_lap(lap))
            self.assertEqual(air.hec(h10, uap), c.br_hec_compute(h10, uap))
            data = rng.integers(0, 256, int(rng.integers(0, 40)), dtype=np.uint8).tobytes()
            self.assertEqual(air.crc16(data, uap), c.br_crc16_compute(data, len(data), uap))
            info = int(rng.integers(1024))
            want = c.br_fec23_encode_block10(info)
            self.assertEqual(air.to_int(air.fec23_parity(air.to_bits(info, 10))), want >> 10)

    def test_python_encoder_matches_c(self):
        # the Python encoder makes the 5-slot and encrypted test packets, so it must agree with the C one bit by bit
        rng = np.random.default_rng(2)
        for ptype in ALL_TYPES:
            for _ in range(5):
                body = body_for(ptype, rng)
                seed = int(rng.integers(0x40, 0x80))
                c = c_packet(ptype, body, seed=seed)
                py = py_packet(ptype, body, seed=seed)
                self.assertTrue(np.array_equal(c[LEAD:LEAD + len(py)], py), air.NAMES[ptype])
                self.assertEqual(len(c), LEAD + len(py) + (-(8 + len(py)) % 8) + 24)

    def test_id_from_c(self):
        word = air.sync_bits(air.GIAC)
        b = c_id(air.GIAC, True)
        self.assertEqual(len(b), LEAD + 64)
        self.assertTrue(np.array_equal(b[LEAD:], word))
        b = c_id(air.GIAC, False)
        self.assertTrue(np.array_equal(b[LEAD:LEAD + 64], word))
        self.assertEqual(len(b), LEAD + 64 + 24)

    def test_fhs_layout(self):
        body = c_fhs(LAP, UAP, 0x0011, 0x240404, 5, 0x1234567)
        f = air.unpack_fhs(body)
        self.assertEqual((f['addr'], f['class'], f['lt_addr'], f['clk27_2']), ('00:11:22:33:44:55', 0x240404, 5,
                                                                                 0x1234567))
        self.assertTrue(f['parity_is_sync_low34'])

    def test_fec23_corrects_one_error_per_block(self):
        rng = np.random.default_rng(3)
        info = rng.integers(0, 2, 100).astype(np.uint8)
        blocks = info.reshape(-1, 10)
        coded = np.hstack((blocks, [air.fec23_parity(b) for b in blocks])).astype(np.uint8)
        for k in range(15):
            bad = coded.copy()
            bad[:, k] ^= 1
            out, fixed, beyond = air.fec23_decode(bad.reshape(-1))
            self.assertTrue(np.array_equal(out, info))
            self.assertEqual((fixed, beyond), (10, 0))

    def test_header_has_a_twin(self):
        # the HEC cannot tell a header from its twin: other clock, other type; both must come back
        for h10, clk in ((0x123, 5), (1 | air.POLL << 3, 40), (1 | air.DH3 << 3 | 1 << 8, 63)):
            soft = 2.0 * np.repeat(air.whiten(air.to_bits(h10 | air.hec(h10, UAP) << 10, 18), 0x40 | clk, 0), 3) - 1
            found, flips = air.decode_header(soft, UAP)
            self.assertEqual(flips, 0)
            self.assertEqual(sorted(r['clk6_1'] for r in found), sorted((clk, 63 - clk)))
            self.assertIn(air.unpack_header(h10)['type'], [r['type'] for r in found])


class Decode(unittest.TestCase):
    def check(self, fs, h, ptype, framing, rng, snr=25, spikes=0.0):
        # the receiver's longest capture is 16380 samples: 1 ms at 16 MS/s holds 3-slot packets of up to ~80 bytes
        most = {air.DH3: 80, air.DM3: 45}.get(ptype) if fs == 16 else None
        body = body_for(ptype, rng, None if most is None else int(rng.integers(0, most + 1)))
        t = Truth(ptype, body, lt=int(rng.integers(1, 4)), clk=int(rng.integers(64)),
                  flow=int(rng.integers(2)), arqn=int(rng.integers(2)), seqn=int(rng.integers(2)))
        bits, lead = t.bits(framing)
        start = 100 + rng.random() * 50
        offset = int(rng.choice(sniff.rf_channels(fs, 2441)))
        cfo = rng.uniform(-150, 150)
        x = capture([dict(bits=bits, lead=lead, t_us=start, offset_mhz=offset, h=h, cfo_khz=cfo)], fs, snr, rng,
                    us=16380 / fs, spikes=spikes, dc=complex(3, -2))
        # LT_ADDR 1..3 is used and its twins are 7..5, so lt_addrs given as 1..3 settles one-reading types too
        packets, _, _ = run(x, fs, [1, 2, 3])
        label = f'{air.NAMES[ptype]} {fs} MS/s h {h} {framing} cfo {cfo:+.0f} kHz'
        self.assertEqual(len(packets), 1, label)
        p = packets[0]
        self.assertEqual(t.matches(p), 'ok', label)
        self.assertEqual(p['mhz'], 2441 + offset, label)
        self.assertLess(abs(p['t_us'] - start), 0.1, label)
        self.assertLess(abs(p['cfo_khz'] - cfo), 20, label)
        self.assertEqual(p['sync_errors'], 0, label)
        return p

    def test_every_type_rate_index_and_framing(self):
        rng = np.random.default_rng(10)
        for fs in (4, 8, 16):
            for h in (0.32, 0.5):
                for framing in ('esp32', 'native'):
                    for ptype in ALL_TYPES:
                        with self.subTest(fs=fs, h=h, framing=framing, type=air.NAMES[ptype]):
                            self.check(fs, h, ptype, framing, rng, spikes=40.0 if fs == 16 else 0.0)

    def test_five_slot_packets(self):
        rng = np.random.default_rng(11)
        for ptype in (air.DM5, air.DH5):
            with self.subTest(type=air.NAMES[ptype]):
                self.check(4, 0.32, ptype, 'native', rng)
        # at 16 MS/s a capture is 1 ms: the payload is cut, which has to be said and nothing claimed
        t = Truth(air.DH5, body_for(air.DH5, rng, 300), lt=1, clk=9)
        bits, lead = t.bits('native')
        x = capture([dict(bits=bits, lead=lead, t_us=100, offset_mhz=0)], 16, 25, rng, us=1024)
        (p,) = run(x, 16, [1])[0]
        self.assertEqual((p['header']['type'], p['payload']['crc']), (air.DH5, 'truncated'))

    def test_id_packets(self):
        rng = np.random.default_rng(12)
        for name, bits, lead in (('esp32 ends with sync', c_id(air.GIAC, True), LEAD),
                                 ('esp32 24 bits after', c_id(air.GIAC, False), LEAD),
                                 ('native', native(air.sync_bits(air.GIAC)), 4)):
            for fs in (4, 8, 16):
                with self.subTest(name=name, fs=fs):
                    x = capture([dict(bits=bits, lead=lead, t_us=300.4, offset_mhz=-1, h=0.32, cfo_khz=-120)], fs, 20,
                                rng, spikes=40.0 if fs == 16 else 0.0)
                    (p,) = run(x, fs)[0]
                    self.assertEqual((p['kind'], p['lap'], p['mhz']), ('ID', air.GIAC, 2440))
                    self.assertLess(abs(p['t_us'] - 300.4), 0.1)

    def test_inquiry_fhs_with_x_seed(self):
        rng = np.random.default_rng(13)
        body = c_fhs(LAP, UAP, 0x0011, 0x240404, 0, 0x0ABCDEF)
        bits = c_packet(air.FHS, body, lap=air.GIAC, uap=0, seed=0x60 | 0x13, lt=0)
        x = capture([dict(bits=bits, lead=LEAD, t_us=50, offset_mhz=2, h=0.5)], 8, 25, rng)
        (p,) = run(x, 8)[0]
        self.assertEqual(p['payload']['crc'], 'ok')
        self.assertEqual(p['header']['clk6_1'], 0x20 | 0x13)
        rec = report.packet_record(p, 0)
        self.assertEqual((rec['fhs']['addr'], rec['fhs']['clk27_2']), ('00:11:22:33:44:55', 0x0ABCDEF))

    def test_pair_settles_null_and_poll_by_clock(self):
        rng = np.random.default_rng(14)
        for fs in (4, 8, 16):
            poll = Truth(air.POLL, b'', lt=1, clk=20, arqn=0)
            null = Truth(air.NULL, b'', lt=1, clk=21)
            late = rng.uniform(-8, 8)
            parts = [dict(bits=poll.bits('esp32')[0], lead=LEAD, t_us=120.25, offset_mhz=-1, h=0.5, cfo_khz=60),
                     dict(bits=null.bits('native')[0], lead=4, t_us=120.25 + 625 + late, offset_mhz=1, h=0.32,
                          cfo_khz=-90)]
            x = capture(parts, fs, 25, rng, us=1000, spikes=40.0 if fs == 16 else 0.0)
            a, b = run(x, fs)[0]
            self.assertEqual((poll.matches(a), null.matches(b)), ('ok', 'ok'))
            self.assertEqual({a['settled_by'], b['settled_by']}, {'clock'})
            self.assertEqual(b['slots'], 1)
            self.assertLess(abs(b['grid_error_us'] - late), 0.1)
            # alone, a NULL is a NULL or a POLL, and the sniffer has to say so
            x = capture(parts[1:], fs, 25, rng, us=1000)
            (p,) = run(x, fs)[0]
            self.assertEqual(p['kind'], 'ambiguous')
            self.assertEqual(report.packet_record(p, 0)['type'], 'NULL|POLL')

    def test_encrypted_and_damaged_payloads(self):
        rng = np.random.default_rng(15)
        for ptype in (air.DH1, air.DM1, air.DH3):
            body = body_for(ptype, rng, 10)
            t = Truth(ptype, body, lt=1, clk=33)
            # an encrypted payload: the length field is scrambled too, so it does not fit the burst
            for framing in ('esp32', 'native'):
                scramble = bytes([0x5A] * 3) + rng.integers(0, 256, len(body), dtype=np.uint8).tobytes()
                bits, lead = t.bits(framing, scramble=scramble)
                x = capture([dict(bits=bits, lead=lead, t_us=80, offset_mhz=0)], 8, 25, rng)
                (p,) = run(x, 8, [1])[0]
                with self.subTest(type=air.NAMES[ptype], framing=framing, what='encrypted'):
                    self.assertEqual(p['header']['type'], ptype)
                    self.assertEqual(report.packet_record(p, 0)['crc'], 'n/a (encrypted?)')
            # a flipped data bit (two information bits of one block under FEC, which it detects and cannot repair): the
            # length fits the burst, so it is an error
            bits, lead = t.bits('esp32')
            at = LEAD + air.PAYLOAD_AT + (15 * 3 + 2 if ptype in air.FEC23 else 8 * 5 + 3)
            bits = bits.copy()
            bits[at] ^= 1
            if ptype in air.FEC23:
                bits[at + 1] ^= 1
            x = capture([dict(bits=bits, lead=lead, t_us=80, offset_mhz=0)], 8, 25, rng)
            (p,) = run(x, 8, [1])[0]
            with self.subTest(type=air.NAMES[ptype], what='bit errors'):
                self.assertEqual(report.packet_record(p, 0)['crc'], 'bad')

    def test_timing_of_fractional_starts(self):
        rng = np.random.default_rng(16)
        for fs in (4, 8, 16):
            errs = []
            for _ in range(8):
                start = 50 + rng.random() * 400
                t = Truth(air.DH1, body_for(air.DH1, rng), lt=1, clk=int(rng.integers(64)))
                bits, lead = t.bits('esp32')
                x = capture([dict(bits=bits, lead=lead, t_us=start, offset_mhz=0, h=0.32, ppm=30)], fs, 20, rng)
                (p,) = run(x, fs, [1])[0]
                errs.append(p['t_us'] - start)
            self.assertLess(max(abs(e) for e in errs), 0.1, f'{fs} MS/s: {np.round(errs, 3)}')

    def test_noise_and_foreign_bursts_give_nothing(self):
        rng = np.random.default_rng(17)
        for fs in (4, 8, 16):
            for k in range(10):
                foreign = rng.integers(0, 2, 300).astype(np.uint8)
                parts = [dict(bits=foreign, lead=0, t_us=200, offset_mhz=0, h=0.5)] if k % 2 else []
                x = capture(parts, fs, 20, rng, spikes=60.0 if k % 3 == 0 else 0.0, dc=complex(5, 4))
                packets, bursts, _ = run(x, fs)
                self.assertEqual(packets, [], f'{fs} MS/s capture {k}')
                if parts:
                    self.assertEqual([b['mhz'] for b in bursts], [2441])

    def test_spikes_are_found_and_blanked(self):
        rng = np.random.default_rng(18)
        x = capture([], 16, 20, rng, spikes=60.0)
        _, spikes = demod.blank_spikes(demod.remove_dc(x))
        self.assertEqual(len(spikes), 1)
        self.assertGreater(np.abs(x[spikes[0]::256]).mean(), 30)
        x = capture([], 16, 20, rng)
        self.assertEqual(demod.blank_spikes(demod.remove_dc(x))[1], [])


class FakePort:
    # an ESP-SDR burst receiver as docs/protocol.md describes it, holding a list of captures to hand out
    def __init__(self, captures, bits=8, boot=b'ESP-ROM:esp32s3\r\nboot noise\n', corrupt=(), busy=False):
        self.out = bytearray(boot)
        self.inp = b''
        self.captures = list(captures)
        self.bits = bits
        self.corrupt = set(corrupt)
        self.busy = busy
        self.sent = []
        self.n = 0

    @property
    def in_waiting(self):
        return len(self.out)

    def reset_input_buffer(self):
        self.out.clear()

    def read(self, n=1):
        data = bytes(self.out[:n])
        del self.out[:n]
        return data

    def write(self, data):
        self.inp += data
        while b'\n' in self.inp:
            text, self.inp = self.inp.split(b'\n', 1)
            self.answer(text.decode())
        return len(data)

    def reply(self, text):
        self.out += (text + '\n').encode()

    def answer(self, cmd):
        self.sent.append(cmd)
        word, *args = cmd.split()
        if self.busy and word != 'SYNC':
            return self.reply('ERR busy')
        if word == 'SYNC':
            return self.reply(cmd)
        if word == 'INFO':
            return self.reply('S3SDR 6 burst 16380')
        if word == 'LIMITS?':
            return self.reply('LIMITS ' + json.dumps({'gain': [0, 60, 1], 'bandwidth': None, 'bits': [8, 10],
                                                      'rates': [80000000, 40000000, 16000000, 8000000, 4000000]}))
        if word in ('FREQ', 'GAIN', 'RELEASE'):
            return self.reply('OK')
        if word in ('CAP16', 'CAP20'):
            iq = self.captures[self.n % len(self.captures)][:int(args[0])]
            raw = esp_sdr.pack(iq, 8 if word == 'CAP16' else 10)
            crc = zlib.crc32(raw) & 0xFFFFFFFF
            if self.n in self.corrupt:
                raw = bytes([raw[0] ^ 1]) + raw[1:]
            self.n += 1
            self.reply(f'DATA {len(iq)} {crc:08x} {round(len(iq) / esp_sdr.RATES[int(args[1])])}')
            self.out += raw
            return None
        return self.reply('ERR command')


class Serial(unittest.TestCase):
    def test_sample_formats(self):
        rng = np.random.default_rng(20)
        for bits, top in ((8, 127), (10, 511)):
            iq = rng.integers(-top - 1, top + 1, 999) + 1j * rng.integers(-top, top + 1, 999)
            iq[:4] = [-top - 1 + 0j, top + 0j, 1j * top, -1j * top]
            raw = esp_sdr.pack(iq, bits)
            self.assertEqual(len(raw), math.ceil(999 * bits * 2 / 8))
            self.assertTrue(np.array_equal(esp_sdr.unpack(raw, 999, bits), iq))

    def test_session_and_crc(self):
        rng = np.random.default_rng(21)
        x = capture([], 16, 20, rng)
        port = FakePort([x], bits=10, corrupt={0})
        sdr = esp_sdr.Sdr(port, timeout=1)
        sdr.sync()
        sdr.setup(2441, 6)
        with self.assertRaises(esp_sdr.SdrError):
            sdr.capture(4000, 6, 10)
        sdr.sync()
        got, us = sdr.capture(4000, 6, 10)
        self.assertTrue(np.array_equal(got, x[:4000]))
        self.assertEqual(us, 250)
        self.assertEqual([c.split()[0] for c in port.sent], ['SYNC', 'INFO', 'LIMITS?', 'FREQ', 'GAIN', 'CAP20',
                                                             'SYNC', 'CAP20'])
        with self.assertRaises(esp_sdr.SdrError):
            esp_sdr.Sdr(port).setup(2441, 9)

    def test_live_cli_save_and_replay(self):
        rng = np.random.default_rng(22)
        poll = Truth(air.POLL, b'', lt=1, clk=20)
        dh1 = Truth(air.DH1, body_for(air.DH1, rng, 12), lt=1, clk=21)
        parts = [dict(bits=poll.bits('esp32')[0], lead=LEAD, t_us=100, offset_mhz=0, h=0.5),
                 dict(bits=dh1.bits('native')[0], lead=4, t_us=725.5, offset_mhz=3, h=0.32)]
        x = capture(parts, 16, 20, rng, us=16380 / 16, spikes=40.0)
        port = FakePort([x, capture([], 16, 20, rng, us=16380 / 16)], corrupt={1})
        with tempfile.TemporaryDirectory() as d:
            save = os.path.join(d, 'caps.npy')
            out = io.StringIO()
            args = ['--port', 'fake', '--mhz', '2441', '--rate', '6', '--count', '3', '--save', save, '--json',
                    '--addr', '00:11:22:33:44:55']
            with contextlib.redirect_stderr(io.StringIO()):
                self.assertEqual(br_sniff.main(args, out=out, open_port=lambda name: port), 0)
            recs = [json.loads(v) for v in out.getvalue().splitlines()]
            packets = [r for r in recs if r['record'] == 'packet']
            # the second capture fails its CRC32 and is taken again, so the third request is capture 1
            self.assertEqual([(r['cap'], r['type'], r['settled_by']) for r in packets],
                             [(0, 'POLL', 'clock'), (0, 'DH1', 'crc'), (1, 'POLL', 'clock'), (1, 'DH1', 'crc')])
            self.assertEqual(packets[1]['data'], dh1.body[1:].hex())
            self.assertEqual((packets[1]['channel'], packets[1]['slots']), (42, 1))
            self.assertLess(abs(packets[1]['grid_error_us'] - 0.5), 0.1)
            self.assertEqual(recs[-1]['types'], {'POLL': 2, 'DH1': 2})
            self.assertEqual(np.load(save).shape, (3, 16380))
            with open(os.path.join(d, 'caps.json')) as f:
                self.assertEqual(json.load(f)['fs_mhz'], 16.0)
            out2 = io.StringIO()
            br_sniff.main([save, '--json', '--addr', '00:11:22:33:44:55'], out=out2)
            again = [json.loads(v) for v in out2.getvalue().splitlines()]
            self.assertEqual([r for r in again if r['record'] == 'packet'], packets)
            text = io.StringIO()
            br_sniff.main([save, '--addr', '00:11:22:33:44:55'], out=text)
            self.assertIn('DH1 clk 21 lt 1 flow 1 arqn 1 seqn 0 len 12 llid', text.getvalue())

    def test_busy_receiver(self):
        port = FakePort([np.zeros(100)], busy=True)
        err = io.StringIO()
        with contextlib.redirect_stderr(err):
            self.assertEqual(br_sniff.main(['--port', 'fake', '--mhz', '2441'], out=io.StringIO(),
                                           open_port=lambda name: port), 1)
        self.assertIn('ERR busy', err.getvalue())


def rates(n):
    # decode rate per SNR (dB in 1 MHz, which is Eb/N0 at 1 Mb/s) for random packet types, rates and h, in captures
    # of the receiver's 16380 samples. 'sync': found at its time; 'header': every header field right; 'all ok':
    # header and payload right with CRC ok; 'wrong': anything claimed that is not true (a wrong header, a packet that
    # is not there, data under a passing CRC that differs).
    rng = np.random.default_rng(99)
    kinds = [air.POLL, air.DM1, air.DH1, air.DM3, air.DH3, 'ID']
    print('fs  h     SNR   sync  header  all ok  wrong  t rms ns  (n per point %d, random type, cfo +-150 kHz, spikes at '
          '16 MS/s)' % n)
    for fs in (4, 8, 16):
        for h in (0.32, 0.5):
            for snr in (4, 6, 8, 10, 12, 14, 17, 20):
                got = {'sync': 0, 'header': 0, 'ok': 0, 'wrong': 0}
                why = collections.Counter()
                late = []
                for i in range(n):
                    kind = kinds[i % len(kinds)]
                    start = 20 + rng.random() * 100
                    off = int(rng.choice(sniff.rf_channels(fs, 2441)))
                    common = dict(t_us=start, offset_mhz=off, h=h, cfo_khz=rng.uniform(-150, 150))
                    if kind == 'ID':
                        part = dict(bits=c_id(LAP, True), lead=LEAD, **common)
                    else:
                        most = {air.DH3: 80, air.DM3: 45}.get(kind) if fs == 16 else None
                        body = body_for(kind, rng, None if most is None else int(rng.integers(0, most + 1)))
                        t = Truth(kind, body, lt=1, clk=int(rng.integers(64)), arqn=int(rng.integers(2)))
                        part = dict(bits=t.bits('esp32')[0], lead=LEAD, **common)
                    x = capture([part], fs, snr, rng, us=16380 / fs, spikes=40.0 if fs == 16 else 0.0)
                    packets = run(x, fs, [1])[0]
                    near = [p for p in packets if abs(p['t_us'] - start) < 1 and p['lap'] == LAP]
                    if len(packets) > len(near):
                        got['wrong'] += 1
                        why['extra ' + ','.join(sorted(p['kind'] for p in packets if p not in near))] += 1
                    if not near:
                        continue
                    got['sync'] += 1
                    p = near[0]
                    late.append(p['t_us'] - start)
                    if kind == 'ID':
                        if p['kind'] == 'ID':
                            got['header'] += 1
                            got['ok'] += 1
                        elif p['header']:
                            got['wrong'] += 1
                            why['ID read as a packet'] += 1
                        continue
                    m = t.matches(p)
                    if m.startswith('wrong'):
                        got['wrong'] += 1
                        why[f'{air.NAMES[kind]} {m}'] += 1
                    elif m in ('ok', 'header only'):
                        got['header'] += 1
                        got['ok'] += m == 'ok'
                rms = 1000 * math.sqrt(np.mean(np.square(late))) if late else float('nan')
                print(f'{fs:2d}  {h:.2f}  {snr:3d}  ' + '  '.join(f'{got[k] / n:5.0%}' for k in got) + f'  {rms:7.0f}' +
                      ('  ' + '; '.join(f'{k} x{v}' for k, v in why.items()) if why else ''), flush=True)


if __name__ == '__main__':
    if sys.argv[1:2] == ['rates']:
        rates(int(sys.argv[2]) if len(sys.argv) > 2 else 100)
    else:
        unittest.main()
