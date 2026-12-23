# SPDX-License-Identifier: AGPL-3.0-or-later
# Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md
# Bluetooth Classic Basic Rate packets from demodulated bits: sync word, header, payload.
# bits are numpy arrays of 0/1 in air order; bytes are least significant bit first, as on air.
from functools import lru_cache

import numpy as np

GIAC = 0x9E8B33
SYNC_BITS = 64
CONNECTION_SEED = 0x40      # the whitening register starts with a 1 followed by CLK6-1 (or 1 X4-0 on page and inquiry)
TRAILER_BITS = 4
HEADER_BITS = 54
HEADER_AT = SYNC_BITS + TRAILER_BITS
PAYLOAD_AT = HEADER_AT + HEADER_BITS

NULL, POLL, FHS, DM1, DH1, AUX1, DM3, DH3, DM5, DH5 = 0, 1, 2, 3, 4, 9, 10, 11, 14, 15
NAMES = {0: 'NULL', 1: 'POLL', 2: 'FHS', 3: 'DM1', 4: 'DH1', 5: 'HV1', 6: 'HV2', 7: 'HV3', 8: 'DV', 9: 'AUX1',
         10: 'DM3', 11: 'DH3', 12: 'EV4', 13: 'EV5', 14: 'DM5', 15: 'DH5'}
MAX_LEN = {DM1: 17, DH1: 27, AUX1: 29, DM3: 121, DH3: 183, DM5: 224, DH5: 339}
FEC23 = {FHS, DM1, DM3, DM5}
MULTISLOT = {DM3, DH3, DM5, DH5}
# the C encoder's receiver accepts 12; a random header disagrees in 13.5 of its 18 triples on average, and one in
# four random headers finds a seed whose HEC matches, so the limit has to do some of the work
MAX_HEADER_FLIPS = 8

BCH = 0x585713DA9
PN = 0x83848D96BBCC54FC


def to_int(bits):
    return int(sum(int(b) << i for i, b in enumerate(bits)))


def to_bits(value, n):
    return np.array([(value >> i) & 1 for i in range(n)], dtype=np.uint8)


def to_bytes(bits):
    return np.packbits(bits[:len(bits) // 8 * 8], bitorder='little').tobytes()


def sync_word(lap):
    lap &= 0xFFFFFF
    info = (((0x13 if lap & 0x800000 else 0x2C) << 24) | lap) ^ ((PN >> 34) & 0x3FFFFFFF)
    rem = info << 34
    for bit in range(63, 33, -1):
        if (rem >> bit) & 1:
            rem ^= BCH << (bit - 34)
    return ((info << 34) | (rem & 0x3FFFFFFFF)) ^ PN


def sync_bits(lap):
    return to_bits(sync_word(lap), SYNC_BITS)


def shift_register(reg, bits, width, taps):
    top = width - 1
    mask = (1 << width) - 1
    for b in bits:
        fb = ((reg >> top) & 1) ^ int(b)
        reg = (reg << 1) & mask
        if fb:
            reg ^= taps
    return reg


def hec(header10, uap):
    reg = shift_register(uap, to_bits(header10, 10), 8, 0xA7)
    return to_int([(reg >> (7 - i)) & 1 for i in range(8)])


def crc16(data, uap):
    reg = shift_register(uap, np.unpackbits(np.frombuffer(bytes(data), dtype=np.uint8), bitorder='little'), 16, 0x1021)
    return to_int([(reg >> (15 - i)) & 1 for i in range(16)])


@lru_cache(maxsize=128)
def whitening(seed):
    # one period (127 bits) of the sequence that starts from this register state
    out = []
    s = seed & 0x7F
    for _ in range(127):
        top = s >> 6
        out.append(top)
        s = (s << 1) & 0x7F
        if top:
            s ^= 0x11
    return np.array(out, dtype=np.uint8)


def whiten(bits, seed, start):
    return bits ^ whitening(seed)[(start + np.arange(len(bits))) % 127]


def fec23_parity(info):
    reg = shift_register(0, info, 5, 0x15)
    return [(reg >> (4 - i)) & 1 for i in range(5)]


@lru_cache(maxsize=1)
def fec23_tables():
    parity = np.array([fec23_parity([int(i == k) for i in range(10)]) for k in range(10)], dtype=np.uint8)
    flip = {}
    for k in range(10):
        flip[tuple(parity[k])] = k
    for k in range(5):
        flip[tuple(int(i == k) for i in range(5))] = 10 + k
    return parity, flip


def fec23_decode(bits):
    # (information bits, corrected blocks, blocks with more errors than the code can correct)
    parity, flip = fec23_tables()
    blocks = np.array(bits[:len(bits) // 15 * 15], dtype=np.uint8).reshape(-1, 15)
    syndromes = (blocks[:, :10] @ parity % 2) ^ blocks[:, 10:]
    fixed = bad = 0
    for i in np.flatnonzero(syndromes.any(axis=1)):
        at = flip.get(tuple(syndromes[i]))
        if at is None:
            bad += 1
        else:
            blocks[i, at] ^= 1
            fixed += 1
    return blocks[:, :10].reshape(-1), fixed, bad


def unpack_header(h10):
    return {'lt_addr': h10 & 7, 'type': (h10 >> 3) & 15, 'flow': (h10 >> 7) & 1, 'arqn': (h10 >> 8) & 1,
            'seqn': (h10 >> 9) & 1}


def decode_header(soft, uap):
    # soft: 54 values, positive for a 1. Returns the readings whose HEC matches, over all 64 whitening seeds.
    # They come in twos: the HEC that fits a clock also fits its complement, with another type (NULL for POLL, DM1
    # for FHS, DM3 for DH3), LT_ADDR ^ 6, and ARQN and SEQN inverted. Only something outside the header can tell.
    triples = np.asarray(soft, dtype=float).reshape(18, 3)
    bits = (triples.sum(axis=1) > 0).astype(np.uint8)
    flips = int(np.count_nonzero((triples > 0) != bits[:, None]))
    if flips > MAX_HEADER_FLIPS:
        return [], flips
    found = []
    for clk in range(64):
        plain = to_int(whiten(bits, CONNECTION_SEED | clk, 0))
        if hec(plain & 0x3FF, uap) == plain >> 10:
            found.append({'clk6_1': clk, 'uap': uap, **unpack_header(plain & 0x3FF)})
    return found, flips


def payload_air_bits(ptype, length):
    # bits after the header for a payload of `length` user bytes (FHS: fixed)
    if ptype in (NULL, POLL):
        return 0
    if ptype == FHS:
        return 240
    if ptype not in MAX_LEN:
        return None
    n = 8 * ((2 if ptype in MULTISLOT else 1) + length + (0 if ptype == AUX1 else 2))
    return (n + 9) // 10 * 15 if ptype in FEC23 else n


def unpack_fhs(body):
    v = int.from_bytes(body, 'little')

    def take(at, n):
        return (v >> at) & ((1 << n) - 1)
    lap, uap, nap = take(34, 24), take(64, 8), take(72, 16)
    addr = ':'.join(f'{b:02X}' for b in ((nap << 32) | (uap << 24) | lap).to_bytes(6, 'big'))
    return {'addr': addr, 'class': take(88, 24), 'lt_addr': take(112, 3), 'clk27_2': take(115, 26),
            'sr': take(60, 2), 'sp': take(62, 2), 'eir': take(58, 1), 'page_scan_mode': take(141, 3),
            'parity34': f'{take(0, 34):09x}', 'parity_is_sync_low34': take(0, 34) == sync_word(lap) & 0x3FFFFFFFF}


def decode_payload(ptype, seed, uap, bits):
    # bits: everything after the header that the capture holds. 'state' is ok, bad, truncated or none.
    out = {'state': 'none', 'len': None, 'llid': None, 'flow': None, 'data': None, 'raw': None, 'fec_fixed': None,
           'fec_bad': None, 'air_bits': None}
    if ptype not in MAX_LEN and ptype != FHS:
        return out
    coded = ptype in FEC23

    def plain(nbytes):
        nbits = 8 * nbytes
        need = (nbits + 9) // 10 * 15 if coded else nbits
        if len(bits) < need:
            return None
        info = bits[:need]
        if coded:
            info, out['fec_fixed'], out['fec_bad'] = fec23_decode(info)
        return to_bytes(whiten(info[:nbits], seed, 18))

    if ptype == FHS:
        head, total = 0, 20
    else:
        head = 2 if ptype in MULTISLOT else 1
        first = plain(head)
        if first is None:
            return {**out, 'state': 'truncated'}
        word = int.from_bytes(first, 'little')
        out.update(llid=word & 3, flow=(word >> 2) & 1, len=(word >> 3) & (0x3FF if head == 2 else 0x1F))
        total = head + out['len'] + (0 if ptype == AUX1 else 2)
        if out['len'] > MAX_LEN[ptype]:
            return {**out, 'state': 'bad'}
    out['air_bits'] = payload_air_bits(ptype, out['len'])
    data = plain(total)
    if data is None:
        return {**out, 'state': 'truncated'}
    if ptype == AUX1:
        return {**out, 'data': data[head:]}
    out['raw'] = data
    good = crc16(data[:-2], uap) == int.from_bytes(data[-2:], 'little')
    return {**out, 'state': 'ok' if good else 'bad', 'data': data[head:-2] if good else None}
