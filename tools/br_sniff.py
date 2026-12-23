#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
# Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md
# Bluetooth Classic Basic Rate sniffer for I/Q bursts from an ESP-SDR receiver, live or from saved .npy captures.
# Finds the sync words of the given LAPs (and GIAC), checks headers against the UAP, decodes payloads and measures
# the timing of packet pairs. See docs/br-sniff.md.
# usage: br_sniff.py --port /dev/cu.usbmodem1 --mhz 2441 --addr 00:11:22:33:44:55 [--count 100] [--save caps.npy]
#        br_sniff.py caps.npy [--mhz 2441 --rate 6] --addr 00:11:22:33:44:55 [--json]
import argparse
import json
import os
import sys
import time

import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from brsniff import air, esp_sdr, report, sniff  # noqa: E402


def parse_targets(args):
    targets = []
    for a in args.addr or []:
        parts = a.replace('-', ':').split(':')
        if len(parts) != 6:
            sys.exit(f'--addr {a}: expected six bytes like 00:11:22:33:44:55')
        b = [int(v, 16) for v in parts]
        targets.append({'lap': b[3] << 16 | b[4] << 8 | b[5], 'uap': b[2]})
    for a in args.lap or []:
        lap, _, uap = a.partition(':')
        targets.append({'lap': int(lap, 16) & 0xFFFFFF, 'uap': int(uap, 16) if uap else None})
    if not args.no_giac:
        targets.append({'lap': air.GIAC, 'uap': 0})
    if not targets:
        sys.exit('nothing to look for: give --addr or --lap, or leave GIAC on')
    return targets


def sidecar(path):
    meta = os.path.splitext(path)[0] + '.json'
    if os.path.exists(meta):
        with open(meta) as f:
            return json.load(f)
    return {}


def load(path):
    x = np.load(path, allow_pickle=False)
    if not np.iscomplexobj(x):
        if x.shape[-1] != 2:
            sys.exit(f'{path}: expected complex samples or (..., 2) I/Q pairs')
        x = x[..., 0] + 1j * x[..., 1]
    return x.reshape(-1, x.shape[-1])


def rate_of(args, meta):
    if args.rate is not None:
        return esp_sdr.RATES[args.rate]
    if args.fs is not None:
        return args.fs
    if 'fs_mhz' in meta:
        return meta['fs_mhz']
    sys.exit('sample rate unknown: give --rate (code) or --fs (MS/s)')


def files(args):
    for path in args.files:
        meta = sidecar(path)
        mhz = args.mhz if args.mhz is not None else meta.get('mhz')
        if mhz is None:
            sys.exit(f'{path}: centre frequency unknown, give --mhz')
        fs = rate_of(args, meta)
        for x in load(path):
            yield x, fs, mhz


def live(args):
    if args.mhz is None:
        sys.exit('--mhz is needed for a live capture')
    rate = 6 if args.rate is None else args.rate
    sdr = esp_sdr.Sdr(args.open_port(args.port))
    saved, meta = [], {'mhz': args.mhz, 'rate_code': rate, 'fs_mhz': esp_sdr.RATES[rate], 'samples': args.samples,
                       'bits': args.bits, 'capture_us': [], 'time': []}
    try:
        sdr.sync()
        info = sdr.setup(args.mhz, rate, args.gain)
        print(f'# {info["info"]}, {args.mhz} MHz, {esp_sdr.RATES[rate]:g} MS/s, gain {info["gain"]}', file=sys.stderr)
        n = 0
        while args.count == 0 or n < args.count:
            try:
                x, us = sdr.capture(args.samples, rate, args.bits)
            except esp_sdr.SdrError as e:
                if 'CRC32' not in str(e):
                    raise
                print(f'# capture {n}: {e}', file=sys.stderr)
                sdr.sync()
                continue
            n += 1
            if args.save:
                saved.append(x)
                meta['capture_us'].append(us)
                meta['time'].append(round(time.time(), 3))
            yield x, esp_sdr.RATES[rate], args.mhz
    except KeyboardInterrupt:
        pass
    finally:
        sdr.release()
        if args.save and saved:
            np.save(args.save, np.array(saved, dtype=np.complex64))
            with open(os.path.splitext(args.save)[0] + '.json', 'w') as f:
                json.dump(meta, f)
            print(f'# saved {len(saved)} captures to {args.save}', file=sys.stderr)


def main(argv=None, out=sys.stdout, open_port=esp_sdr.open_port):
    ap = argparse.ArgumentParser(description='Bluetooth Classic BR sniffer for ESP-SDR I/Q captures')
    ap.add_argument('files', nargs='*', help='saved captures (.npy, complex, one capture per row)')
    ap.add_argument('--port', help='serial port of the ESP-SDR receiver (live capture)')
    ap.add_argument('--mhz', type=int, help='centre frequency in MHz')
    ap.add_argument('--rate', type=int, choices=sorted(esp_sdr.RATES), help='rate code (6 = 16 MS/s, default live)')
    ap.add_argument('--fs', type=float, help='sample rate in MS/s of saved captures, instead of --rate')
    ap.add_argument('--samples', type=int, default=16380, help='samples per live capture')
    ap.add_argument('--count', type=int, default=10, help='live captures, 0 = until Ctrl-C')
    ap.add_argument('--gain', default='hw', help='hw (receiver AGC) or a manual gain index')
    ap.add_argument('--bits', type=int, choices=(8, 10), default=8, help='8: CAP16, 10: CAP20')
    ap.add_argument('--save', help='write the live captures to this .npy (and a .json beside it)')
    ap.add_argument('--addr', action='append', help='device address, e.g. 00:11:22:33:44:55 (LAP and UAP)')
    ap.add_argument('--lap', action='append', help='LAP in hex, optionally :UAP, e.g. 334455:22')
    ap.add_argument('--no-giac', action='store_true', help='do not look for the GIAC sync word')
    ap.add_argument('--max-errors', type=int, default=6, help='sync word bit errors accepted (default 6)')
    ap.add_argument('--lt-addr', type=int, action='append', help='LT_ADDR in use, settles ambiguous headers')
    ap.add_argument('--json', action='store_true', help='JSON lines instead of text')
    ap.add_argument('--bursts', action='store_true', help='also list bursts without a known sync word')
    ap.add_argument('--bytes', type=int, default=16, help='payload bytes shown per text line, 0 = all')
    args = ap.parse_args(argv)
    args.open_port = open_port
    if bool(args.port) == bool(args.files):
        ap.error('give either --port or capture files')
    targets = parse_targets(args)
    summary = report.Summary()
    try:
        for cap, (x, fs, mhz) in enumerate(live(args) if args.port else files(args)):
            packets, bursts, spikes = sniff.analyse(x, fs, mhz, targets, args.max_errors, args.lt_addr)
            sniff.pair_timing(packets)
            recs = [report.packet_record(p, cap) for p in packets]
            if args.bursts:
                recs += [report.burst_record(b, cap) for b in bursts]
                recs.sort(key=lambda r: r['t_us'])
            summary.add_capture(recs, spikes, len(bursts))
            for r in recs:
                print(json.dumps(r) if args.json else report.line(r, args.bytes), file=out, flush=True)
    except esp_sdr.SdrError as e:
        print(f'# receiver: {e}', file=sys.stderr)
        print(json.dumps(summary.record()) if args.json else summary.text(), file=out)
        return 1
    print(json.dumps(summary.record()) if args.json else summary.text(), file=out)
    return 0


if __name__ == '__main__':
    try:
        sys.exit(main())
    except BrokenPipeError:
        # the reader (head, a closed pipe) has gone: stop quietly
        os.dup2(os.open(os.devnull, os.O_WRONLY), sys.stdout.fileno())
        sys.exit(0)
