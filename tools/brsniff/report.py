# SPDX-License-Identifier: AGPL-3.0-or-later
# Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md
# packet records (JSON lines), one text line per packet, and the summary at the end.
import collections
import math

from . import air

CRC_TEXT = {'ok': 'ok', 'bad': 'bad', 'n/a': 'n/a (encrypted?)', 'truncated': 'truncated'}


def num(v, digits=2):
    return None if v is None else round(float(v), digits)


def reading_fields(r):
    p = r['payload']
    out = {'type': air.NAMES[r['type']], 'clk6_1': r['clk6_1'], 'lt_addr': r['lt_addr'], 'flow': r['flow'],
           'arqn': r['arqn'], 'seqn': r['seqn'], 'len': p['len'], 'llid': p['llid'], 'payload_flow': p['flow'],
           'crc': CRC_TEXT.get(p['crc']), 'crc_why': p.get('crc_why'), 'fec_fixed': p['fec_fixed'],
           'data': p['data'].hex() if p['data'] is not None else None}
    if r['type'] == air.FHS and p['crc'] == 'ok':
        out['fhs'] = air.unpack_fhs(p['raw'][:18])
    return out


def packet_record(p, cap):
    rec = {'record': 'packet', 'cap': cap, 't_us': num(p['t_us'], 3), 'mhz': p['mhz'], 'channel': p['channel'],
           'lap': f'{p["lap"]:06x}', 'uap': None if p['uap'] is None else f'{p["uap"]:02x}',
           'sync_errors': p['sync_errors'], 'header_flips': p['header_flips']}
    if p['header']:
        rec.update(reading_fields(p['header']))
        rec['settled_by'] = p['settled_by']
    elif p['kind'] == 'ambiguous':
        rec['type'] = '|'.join(air.NAMES[r['type']] for r in p['readings'])
        rec['readings'] = [reading_fields(r) for r in p['readings']]
    else:
        rec['type'] = p['kind']
    rec.update({'snr_db': num(p['snr_db'], 1), 'cfo_khz': num(p['cfo_khz'], 1), 'h': num(p['h']),
                'burst_us': num(p['burst_us'], 1), 'tail_bits': num(p['tail_bits'], 1),
                'since_us': num(p.get('since_us'), 3), 'slots': p.get('slots'), 'pair': p.get('pair'),
                'grid_error_us': num(p.get('grid_error_us'), 3)})
    return rec


def burst_record(b, cap):
    return {'record': 'burst', 'cap': cap, 't_us': num(b['t_us'], 1), 'us': num(b['us'], 1), 'mhz': b['mhz'],
            'channel': b['mhz'] - 2402, 'snr_db': num(b['snr_db'], 1)}


def show_bytes(hexdata, limit):
    if hexdata is None:
        return ''
    b = bytes.fromhex(hexdata)
    more = limit and len(b) > limit
    return ' [' + ' '.join(f'{v:02x}' for v in (b[:limit] if more else b)) + (' ...' if more else '') + ']'


def header_text(r, limit):
    s = f'{r["type"]} clk {r["clk6_1"]} lt {r["lt_addr"]} flow {r["flow"]} arqn {r["arqn"]} seqn {r["seqn"]}'
    if r['crc'] is not None or r['len'] is not None:
        if r['len'] is not None:
            s += f' len {r["len"]} llid {r["llid"]}'
        s += f' CRC {r["crc"]}'
        if r.get('crc_why'):
            s += f' ({r["crc_why"]})'
    if r.get('fhs'):
        f = r['fhs']
        s += f' addr {f["addr"]} class {f["class"]:06x} lt {f["lt_addr"]} clk27-2 {f["clk27_2"]:#09x}'
    elif r['data'] is not None:
        s += show_bytes(r['data'], limit)
    return s


def line(rec, limit=16):
    if rec['record'] == 'burst':
        return (f'cap {rec["cap"]} t {rec["t_us"]:9.1f} us ch {rec["channel"]:2d} ({rec["mhz"]} MHz) burst '
                f'{rec["us"]:.0f} us {rec["snr_db"]:+.1f} dB, no sync word of the given LAPs')
    s = (f'cap {rec["cap"]} t {rec["t_us"]:9.3f} us ch {rec["channel"]:2d} ({rec["mhz"]} MHz) LAP {rec["lap"]} '
         f'sync-err {rec["sync_errors"]} ')
    if 'readings' in rec:
        s += ' or '.join(header_text(r, limit) for r in rec['readings']) + ' (ambiguous)'
    elif 'clk6_1' in rec:
        s += header_text(rec, limit)
    else:
        s += rec['type']
    s += f' | {rec["snr_db"]:.1f} dB cfo {rec["cfo_khz"]:+.0f} kHz h {rec["h"]:.2f}'
    if rec['since_us'] is not None:
        s += f' | +{rec["since_us"]:.2f} us = {rec["slots"]:g} x 625 {rec["grid_error_us"]:+.2f}'
    return s


class Summary:
    def __init__(self):
        self.types = collections.Counter()
        self.crc = collections.Counter()
        self.errors = collections.defaultdict(list)
        self.captures = 0
        self.bursts = 0
        self.spiky = 0
        self.spikes = collections.Counter()

    def add_capture(self, records, spikes, bursts):
        self.captures += 1
        self.bursts += bursts
        if spikes:
            self.spiky += 1
            self.spikes.update(spikes)
        for r in records:
            if r['record'] == 'burst':
                continue
            self.types[r['type']] += 1
            if r.get('crc'):
                self.crc[r['crc']] += 1
            if r['slots'] is not None:
                self.errors[(r['slots'], r['pair'])].append(r['grid_error_us'])

    def record(self):
        timing = {}
        for (slots, pair), v in sorted(self.errors.items()):
            v = sorted(v)
            timing[f'{pair} {slots:g}'] = {'pair': pair, 'slots': slots, 'n': len(v), 'mean': num(sum(v) / len(v), 3),
                                  'sd': num(math.sqrt(sum((x - sum(v) / len(v)) ** 2 for x in v) / len(v)), 3),
                                  'min': v[0], 'p5': pick(v, 5), 'median': pick(v, 50), 'p95': pick(v, 95),
                                  'max': v[-1], 'histogram_us': histogram(v)}
        return {'record': 'summary', 'captures': self.captures, 'types': dict(self.types.most_common()),
                'crc': dict(self.crc), 'unexplained_bursts': self.bursts,
                'captures_with_spikes': self.spiky, 'spike_positions': dict(sorted(self.spikes.items())),
                'grid_error_by_slots': timing}

    def text(self):
        r = self.record()
        out = [f'{r["captures"]} captures, ' + (', '.join(f'{n} {t}' for t, n in r['types'].items()) or 'no packets')]
        if r['crc']:
            out.append('CRC: ' + ', '.join(f'{n} {c}' for c, n in r['crc'].items()))
        if r['unexplained_bursts']:
            out.append(f'{r["unexplained_bursts"]} bursts without a sync word of the given LAPs')
        if r['captures_with_spikes']:
            out.append(f'{r["captures_with_spikes"]} captures had a sample blanked every 256 (position in the block: '
                       + ', '.join(f'{k} x{n}' for k, n in r['spike_positions'].items()) + ')')
        if not r['grid_error_by_slots']:
            out.append('no packet pairs inside one capture')
        for t in r['grid_error_by_slots'].values():
            out.append(f'{t["pair"]} pairs {t["slots"]:g} x 625 us apart, error in us: n {t["n"]} mean {t["mean"]:+.3f} sd '
                       f'{t["sd"]:.3f} min {t["min"]:+.3f} p5 {t["p5"]:+.3f} median {t["median"]:+.3f} '
                       f'p95 {t["p95"]:+.3f} max {t["max"]:+.3f}')
            out.append('  ' + '  '.join(f'[{k}] {n}' for k, n in t['histogram_us'].items()))
        return '\n'.join(out)


def pick(v, pct):
    return v[min(len(v) - 1, int(round(pct / 100 * (len(v) - 1))))]


def histogram(v):
    # 1 us bins, labelled by their lower edge
    c = collections.Counter(math.floor(x) for x in v)
    return {f'{k:+d}': c[k] for k in sorted(c)}
