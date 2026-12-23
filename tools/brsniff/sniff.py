# SPDX-License-Identifier: AGPL-3.0-or-later
# Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md
# one capture in, packets and unexplained bursts out, with the header readings settled across the capture.
import math

import numpy as np

from . import air, demod
from .demod import SPS

SLOT = 625.0
BLOCK_US = 8                # resolution of the power map the bursts come from
BURST_MIN_US = 40
CRC24_TAIL = 24             # bits an LE radio sends after the payload it was given
FIT_BITS = 400              # carrier tracking runs over at most this many bits per round


def rf_channels(fs_mhz, centre_mhz):
    # whole 1 MHz channels whose packets fit inside the capture bandwidth, as offsets from its centre
    top = math.floor(fs_mhz / 2 - 0.5 + 1e-9)
    return [k for k in range(-top, top + 1) if 2402 <= centre_mhz + k <= 2480]


def noise_floors(blocks):
    # 8 us of noise has its 20th percentile at 0.75 of the mean. A channel that is busy all the time has no quiet
    # blocks of its own, so no floor may be far above the quietest channel's.
    low = np.percentile(blocks, 20, axis=1) / 0.75
    return np.maximum(np.minimum(low, 4 * low.min()), 1e-12)


def find_bursts(blocks, floors, offsets):
    # connected areas of the channel x time power map that stand 6 dB above the noise
    on = blocks > 4 * floors[:, None]
    seen = np.zeros_like(on)
    out = []
    for c0, t0 in zip(*np.nonzero(on)):
        if seen[c0, t0]:
            continue
        seen[c0, t0] = True
        stack, cells = [(c0, t0)], []
        while stack:
            c, t = stack.pop()
            cells.append((c, t))
            for c2, t2 in ((c + 1, t), (c - 1, t), (c, t + 1), (c, t - 1)):
                if 0 <= c2 < on.shape[0] and 0 <= t2 < on.shape[1] and on[c2, t2] and not seen[c2, t2]:
                    seen[c2, t2] = True
                    stack.append((c2, t2))
        cells = np.array(cells)
        first, last = cells[:, 1].min(), cells[:, 1].max()
        if (last - first + 1) * BLOCK_US < BURST_MIN_US:
            continue
        power = np.zeros(on.shape[0])
        np.add.at(power, cells[:, 0], blocks[cells[:, 0], cells[:, 1]])
        peak = int(np.argmax(power))
        out.append({'t_us': float(first * BLOCK_US), 'us': float((last - first + 1) * BLOCK_US), 'at': peak,
                    'offset': offsets[peak], 'power': power[peak] / max(1, np.count_nonzero(cells[:, 0] == peak)),
                    'cells': set(map(tuple, cells.tolist()))})
    return out


def payload_report(ptype, seed, uap, bits, on_air_bits):
    # on_air_bits: from the end of the header to the end of the burst, None when the burst outlasts the capture
    p = air.decode_payload(ptype, seed, uap, bits)
    p['crc'] = {'ok': 'ok', 'truncated': 'truncated', 'none': None, 'bad': 'n/a'}[p['state']]
    if p['state'] != 'bad':
        return p
    # A failed CRC under a good header is what an encrypted payload looks like, and what bit errors look like. An
    # encrypted length field is random, so a length that fits the burst, or FEC blocks beyond repair, mean errors.
    fits = False
    if p['air_bits'] is not None and on_air_bits is not None:
        extra = on_air_bits - p['air_bits']
        pad = -(8 + air.PAYLOAD_AT + p['air_bits']) % 8
        # a radio takes a few microseconds to ramp down, so the burst may be longer than the packet, not shorter
        fits = -3 <= extra <= 7 or -3 <= extra - pad - CRC24_TAIL <= 7
    if ptype == air.FHS or p['fec_bad'] or fits:
        p['crc'] = 'bad'
        p['crc_why'] = ('FHS is never encrypted' if ptype == air.FHS else
                        f'{p["fec_bad"]} FEC blocks beyond repair' if p['fec_bad'] else 'its length fits the burst')
    else:
        p.update(len=None, llid=None, flow=None)
    return p


def track(y, bits, h):
    # decision-directed carrier tracking, FIT_BITS at a time so that slow drift over a long packet is followed
    drift = []
    if len(bits) < 16:
        return y, np.zeros(len(bits))
    edges = np.linspace(0, len(bits), -(-len(bits) // FIT_BITS) + 1).astype(int)
    for start, stop in zip(edges, edges[1:]):
        part, d, _, _ = demod.fit(y[start * SPS:], bits[start:stop], h)
        y = np.concatenate((y[:start * SPS], part))
        drift.append(d)
    return y, np.concatenate(drift) if drift else np.zeros(0)


def decode_at(spec, span, valid_us, offset, t_us, cfo, word, targets, max_errors, power, floor):
    # everything that can be said about a packet whose first sync bit starts near t_us; None when it is none
    h = demod.SEARCH_H
    for _ in range(2):
        # the sync word is known, so its fit gives timing, carrier and h without decisions
        y = demod.channel(spec, span, offset + cfo, 0.5, 0.8, t_us)
        _, drift, h, late = demod.fit(y, word, h)
        t_us += late
        cfo += float(np.mean(drift))
    if t_us < 0 or abs(cfo) > demod.MAX_OFFSET_MHZ:
        return None
    wide = demod.channel(spec, span, offset + cfo, delay_us=t_us)
    y = demod.channel(spec, span, offset + cfo, 0.5, 0.8, t_us)
    left = int(valid_us - t_us + 1e-6)
    if left < 64:
        return None
    y1, _, _, _ = demod.fit(y, word, h)
    soft = demod.bit_metrics(y1, 0, 64, h)
    errors = int(np.count_nonzero((soft > 0) != word))
    if errors > max_errors:
        return None
    level = float(np.mean(np.abs(wide[:64 * SPS]) ** 2))
    start = int(round(t_us * SPS))
    end = demod.burst_end(power, start, level, floor)
    burst = None if end is None else (end - t_us * SPS) / SPS
    p = {'t_us': t_us, 'offset': offset, 'cfo_khz': 1000 * cfo, 'h': round(h, 3), 'sync_errors': errors,
         'level': level, 'floor': float(floor), 'burst_us': burst, 'kind': 'ID', 'readings': [], 'uap': None,
         'header_flips': None}
    used = 64
    # what follows the sync word is a header only when the carrier stays on for the length of one
    region = np.abs(wide[(air.PAYLOAD_AT - 24) * SPS:air.PAYLOAD_AT * SPS]) ** 2
    short = burst is not None and burst < air.HEADER_AT + 30
    if left < air.PAYLOAD_AT and not short:
        p['kind'] = 'cut'
    elif not short and np.mean(region) - floor > 0.4 * (level - floor):
        p['kind'] = 'bad header'
        y2, _ = track(y, demod.bit_metrics(y, 0, air.PAYLOAD_AT, h) > 0, h)
        soft = demod.bit_metrics(y2, 0, air.PAYLOAD_AT, h)
        for t in targets:
            if t['uap'] is None:
                p['kind'] = 'no UAP'
                continue
            found, flips = air.decode_header(soft[air.HEADER_AT:air.PAYLOAD_AT], t['uap'])
            p['header_flips'] = flips
            if found:
                p.update(kind='packet', uap=t['uap'])
                break
        if p['kind'] == 'packet':
            longest = max(air.payload_air_bits(r['type'], air.MAX_LEN.get(r['type'], 0)) or 0 for r in found)
            n = min(air.PAYLOAD_AT + longest, left)
            if longest:
                for _ in range(2):
                    y2, _ = track(y, demod.bit_metrics(y2, 0, n, h) > 0, h)
            soft = demod.bit_metrics(y2, 0, n, h)
            bits = (soft[air.PAYLOAD_AT:] > 0).astype(np.uint8)
            after = None if burst is None else burst - air.PAYLOAD_AT
            for r in found:
                r['payload'] = payload_report(r['type'], air.CONNECTION_SEED | r['clk6_1'], p['uap'], bits, after)
                length = r['payload']['air_bits']
                if r['type'] in (air.NULL, air.POLL):
                    length = 0
                r['tail_bits'] = None if after is None or length is None else after - length
                used = max(used, min(air.PAYLOAD_AT + (length or 0), n))
            p['readings'] = found
    elif burst is not None:
        p['tail_bits'] = burst - 64
    w, _ = track(wide, soft[:used] > 0, h)
    p['snr_db'] = demod.residual_snr(w, soft[:used] > 0, h)
    return p


def analyse(x, fs_mhz, centre_mhz, targets, max_errors=6, lt_addrs=None):
    # targets: [{'lap': int, 'uap': int or None}]. Returns packets in time order, unexplained bursts, spike positions.
    x = demod.remove_dc(np.asarray(x, dtype=complex))
    x, spikes = demod.blank_spikes(x)
    valid_us = len(x) / fs_mhz
    spec, span = demod.spectrum(x, fs_mhz)
    offsets = rf_channels(fs_mhz, centre_mhz)
    base = np.array([demod.channel(spec, span, k) for k in offsets])
    valid = int(valid_us * SPS)
    power = np.abs(base[:, :valid]) ** 2
    nblocks = valid // (BLOCK_US * SPS)
    blocks = power[:, :nblocks * BLOCK_US * SPS].reshape(len(offsets), nblocks, -1).mean(axis=2)
    floors = noise_floors(blocks)
    phasors = demod.turns(base)
    packets = []
    for lap in dict.fromkeys(t['lap'] for t in targets):
        word = air.sync_bits(lap)
        match = demod.search_metric(phasors, word)[:, :max(valid - 64 * SPS, 0)]
        size = np.abs(match)
        mine = [t for t in targets if t['lap'] == lap]
        while size.size:
            c, n = np.unravel_index(np.argmax(size), size.shape)
            if size[c, n] < demod.METRIC_MIN:
                break
            cfo = float(np.angle(match[c, n])) / (2 * np.pi)
            got = None
            if abs(cfo) <= demod.MAX_OFFSET_MHZ:
                got = decode_at(spec, span, valid_us, offsets[c], n / SPS, cfo, word, mine, max_errors, power[c],
                                floors[c])
            if got:
                got['lap'] = lap
                packets.append(got)
                size[max(c - 1, 0):c + 2, max(n - 32 * SPS, 0):n + 32 * SPS] = 0
            else:
                size[c, max(n - SPS, 0):n + SPS] = 0
    packets = drop_images(packets)
    for p in packets:
        p['mhz'] = centre_mhz + p['offset']
        p['channel'] = p['mhz'] - 2402
    packets.sort(key=lambda p: p['t_us'])
    settle(packets, lt_addrs)
    bursts = []
    for b in find_bursts(blocks, floors, offsets):
        cells = b.pop('cells')
        if any((offsets.index(p['offset']), int(p['t_us'] + 32) // BLOCK_US) in cells for p in packets):
            continue
        b['mhz'] = centre_mhz + b.pop('offset')
        b['snr_db'] = 10 * math.log10(b.pop('power') / floors[b.pop('at')])
        bursts.append(b)
    return packets, bursts, spikes


def drop_images(packets):
    # a strong packet leaks into the next channel, where the search can find it again much weaker
    return [p for p in packets
            if not any(q is not p and q['lap'] == p['lap'] and abs(q['t_us'] - p['t_us']) < 2
                       and q['level'] > 30 * p['level'] for q in packets)]


def pick(p, reading, why):
    p['header'] = reading
    p['payload'] = reading['payload']
    p['tail_bits'] = reading['tail_bits']
    p['kind'] = 'packet'
    p['settled_by'] = why


def settle(packets, lt_addrs):
    # picks one of the two header readings of each packet: the one whose payload passes its CRC, the one with a
    # known LT_ADDR, or the one whose clock agrees with a settled packet of the same piconet in this capture
    for p in packets:
        p.setdefault('header', None)
        p.setdefault('payload', None)
        p.setdefault('settled_by', None)
        p.setdefault('tail_bits', None)
        r = p['readings']
        if not r:
            continue
        good = [x for x in r if x['payload']['crc'] == 'ok']
        if len(good) == 1:
            pick(p, good[0], 'crc')
            continue
        if lt_addrs:
            known = [x for x in r if x['lt_addr'] in lt_addrs]
            if len(known) == 1:
                pick(p, known[0], 'lt_addr')
                continue
        if len(r) == 1:
            pick(p, r[0], 'single')
            continue
        p['kind'] = 'ambiguous'
    # the clock of a packet n slots after another is that one's plus n. A twin's clock is 63 minus the other's, so
    # for n other than 0 and 32 only one combination of readings agrees, even when neither packet is settled.
    changed = True
    while changed:
        changed = False
        for p in packets:
            if p['kind'] != 'ambiguous':
                continue
            for q in packets:
                if q is p or q['lap'] != p['lap'] or q['uap'] != p['uap'] or not q['readings']:
                    continue
                slots = round((p['t_us'] - q['t_us']) / SLOT)
                if slots % 32 == 0:
                    continue
                theirs = [q['header']] if q['header'] else q['readings']
                agree = [(a, b) for a in p['readings'] for b in theirs if a['clk6_1'] == (b['clk6_1'] + slots) % 64]
                if len(agree) == 1:
                    pick(p, agree[0][0], 'clock')
                    if q['header'] is None:
                        pick(q, agree[0][1], 'clock')
                    changed = True
                    break


def pair_timing(packets):
    # start-to-start distance of each packet from the one before it in the same capture (same LAP), and its error on
    # the slot grid; page and inquiry send ID packets every half slot, so two IDs are measured in half slots
    for a, b in zip(packets, packets[1:]):
        if a['lap'] != b['lap']:
            continue
        grid = SLOT / 2 if a['kind'] == b['kind'] == 'ID' else SLOT
        d = b['t_us'] - a['t_us']
        b['since_us'] = d
        b['pair'] = 'ID' if grid < SLOT else 'packet'
        b['slots'] = round(d / grid) * grid / SLOT
        b['grid_error_us'] = d - round(d / grid) * grid
