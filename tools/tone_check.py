#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
# Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md
# checks a recorded test tone (examples/a2dp_tone into a sink, recorded with tools/sink_capture.py): the frequency
# second by second, signal to noise and distortion, and breaks: 5 ms blocks that are silent or do not follow a sine
# (a lost or repeated piece of audio). --marks: the file sink_capture.py --marks wrote; breaks where blocks were lost
# between the board and the computer are counted apart. needs numpy.
# usage: tone_check.py IN.wav [--skip SECONDS] [--freq HZ] [--list N] [--marks FILE]
import argparse
import sys
import wave

import numpy as np


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('wav')
    ap.add_argument('--skip', type=float, default=3.0, help='seconds left out at the start (default 3)')
    ap.add_argument('--freq', type=float, default=440.0, help='the tone, Hz (default 440)')
    ap.add_argument('--list', type=int, default=10, help='breaks to list (default 10)')
    ap.add_argument('--marks', help='blocks lost on the way to the computer (sink_capture.py --marks)')
    a = ap.parse_args()

    with wave.open(a.wav, 'rb') as w:
        rate, ch, n = w.getframerate(), w.getnchannels(), w.getnframes()
        x = np.frombuffer(w.readframes(n), dtype='<i2').reshape(-1, ch).astype(np.float64)
    left = x[:, 0]
    s0 = int(a.skip * rate)
    sig = left[s0:]
    print(f'{a.wav}: {rate} Hz, {ch} channel(s), {n / rate:.1f} s, checked from {a.skip:.1f} s ({len(sig) / rate:.1f} s)')
    if len(sig) < rate:
        print('too short')
        return 1
    if ch == 2:
        print(f'channels differ by at most {int(np.max(np.abs(x[s0:, 0] - x[s0:, 1])))}')

    # frequency per second: zero crossings, refined by the FFT peak of the whole
    secs = len(sig) // rate
    per_s = []
    for i in range(secs):
        b = sig[i * rate:(i + 1) * rate]
        z = np.nonzero((b[:-1] < 0) & (b[1:] >= 0))[0]
        if len(z) >= 2:
            fr = z - b[z] / (b[z + 1] - b[z])  # crossing positions between samples
            per_s.append((len(fr) - 1) * rate / (fr[-1] - fr[0]))
    win = np.hanning(len(sig))
    spec = np.abs(np.fft.rfft(sig * win))
    k = int(np.argmax(spec[1:])) + 1
    if 1 <= k < len(spec) - 1:  # parabolic peak
        y0, y1, y2 = np.log(spec[k - 1] + 1e-12), np.log(spec[k] + 1e-12), np.log(spec[k + 1] + 1e-12)
        k = k + 0.5 * (y0 - y2) / (y0 - 2 * y1 + y2)
    f_peak = k * rate / len(sig)
    print(f'frequency: {f_peak:.3f} Hz (FFT); per second {min(per_s):.2f} .. {max(per_s):.2f} Hz')

    # SINAD: the tone's bins against everything else from 20 Hz to the Nyquist frequency
    p = spec ** 2
    bins = np.arange(len(p)) * rate / len(sig)
    near = np.abs(bins - f_peak) <= 5.0
    band = bins >= 20.0
    sinad = 10 * np.log10(p[near & band].sum() / max(p[band & ~near].sum(), 1e-12))
    amp = np.sqrt(2) * np.sqrt(np.mean(sig ** 2))
    print(f'amplitude {amp:.0f} of 32767, SINAD {sinad:.1f} dB')

    # the same per 100 ms, against a sine fitted to each: breaks and the sink's clock correction do not count here
    m = rate // 10
    blocks = sig[:len(sig) // m * m].reshape(-1, m)
    t = 2 * np.pi * f_peak * np.arange(m) / rate
    basis = np.stack([np.sin(t), np.cos(t), np.ones(m), t * np.sin(t), t * np.cos(t)], axis=1)
    fit = basis @ np.linalg.lstsq(basis, blocks.T, rcond=None)[0]
    rest = np.mean((blocks.T - fit) ** 2, axis=0)
    each = 10 * np.log10(np.mean(fit ** 2, axis=0) / np.maximum(rest, 1e-3) + 1e-12)
    print(f'per 100 ms: SINAD {np.median(each):.1f} dB in the middle, {np.percentile(each, 10):.1f} dB in the worst tenth')

    # breaks: fit a sine at f_peak to each 5 ms block; silent or badly fitting blocks are breaks
    blk = int(0.005 * rate)
    t = np.arange(blk) / rate
    basis = np.stack([np.sin(2 * np.pi * f_peak * t), np.cos(2 * np.pi * f_peak * t), np.ones(blk)], axis=1)
    bad = []
    nb = len(sig) // blk
    for i in range(nb):
        b = sig[i * blk:(i + 1) * blk]
        c, *_ = np.linalg.lstsq(basis, b, rcond=None)
        a_fit = np.hypot(c[0], c[1])
        res = np.sqrt(np.mean((b - basis @ c) ** 2))
        if a_fit < 0.25 * amp:
            bad.append((i, 'silent', a_fit, res))
        elif res > 0.05 * a_fit:
            bad.append((i, 'broken', a_fit, res))
    runs = []
    for i, kind, a_fit, res in bad:
        if runs and runs[-1][1] == i - 1 and runs[-1][2] == kind:
            runs[-1][1] = i
        else:
            runs.append([i, i, kind])
    usb = []
    if a.marks:
        with open(a.marks) as f:
            for ln in f:
                what, at, length = ln.split()
                if what == 'lost':
                    usb.append((float(at), float(at) + float(length)))

    def on_usb(r):
        t0 = a.skip + r[0] * blk / rate - 0.006
        t1 = a.skip + (r[1] + 1) * blk / rate + 0.006
        return any(u0 < t1 and u1 > t0 for u0, u1 in usb)

    if a.marks:
        n_usb = sum(1 for r in runs if on_usb(r))
        print(f'{len(usb)} losses on the way to the computer, {n_usb} of the breaks below at them')
        runs = [r for r in runs if not on_usb(r)]
    silent_ms = sum((r[1] - r[0] + 1) * 5 for r in runs if r[2] == 'silent')
    print(f'breaks: {len(runs)} ({sum(1 for r in runs if r[2] == "silent")} silent, {silent_ms} ms in all; '
          f'{sum(1 for r in runs if r[2] == "broken")} with the waveform broken) in {nb} blocks of 5 ms')
    for r in runs[:a.list]:
        print(f'  at {a.skip + r[0] * blk / rate:8.3f} s: {r[2]}, {(r[1] - r[0] + 1) * 5} ms')
    return 0 if not runs else 2


if __name__ == '__main__':
    sys.exit(main())
