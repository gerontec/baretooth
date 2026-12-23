# SPDX-License-Identifier: AGPL-3.0-or-later
# Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md
# I/Q to bits: one 8 MS/s baseband per 1 MHz channel, sync word search, GFSK bit decisions at 1 Msym/s.
import math
from functools import lru_cache

import numpy as np

SPS = 8                     # samples per symbol of every channel, whatever the capture rate
SPIKE_PERIOD = 256          # ESP-SDR's DMA block
SEARCH_H = 0.4              # between Classic's 0.32 and the 0.5 of LE radios, so either finds the sync word
METRIC_MIN = 0.6            # noise rarely reaches it (0.66 at a band edge once), and what does is checked bit by bit
MAX_OFFSET_MHZ = 0.35       # further off, the packet belongs to the next channel
WINDOW = 5                  # symbols seen by one bit decision
BEFORE = 8                  # symbols at the end of a channel array that precede its sample 0


def blank_spikes(x, period=SPIKE_PERIOD):
    # zeroes the positions within the DMA block that stand out in most blocks of the capture. A zeroed sample costs a
    # symbol 1/16 of its energy at 16 MS/s, an interpolated one can be wrong by twice the signal near the band edge.
    n = len(x) // period * period
    if n < 8 * period:
        return x, []
    # a jump marks its neighbours too (at half its size), so only its peak counts
    jump = np.abs(x - (np.roll(x, 1) + np.roll(x, -1)) / 2)
    bad = np.zeros(period, dtype=bool)
    for v, peaks in ((np.abs(x), False), (jump, True)):
        typical = np.median(v[:n].reshape(-1, period), axis=0)
        high = typical > 3 * np.median(typical) + 1e-9
        if peaks:
            high &= (typical >= np.roll(typical, 1)) & (typical >= np.roll(typical, -1))
        bad |= high
    at = np.flatnonzero(bad)
    if len(at) == 0 or len(at) > 12:
        return x, []
    x = x.copy()
    x[np.isin(np.arange(len(x)) % period, at)] = 0
    return x, at.tolist()


def remove_dc(x):
    # the median does not move with a burst (a circle around the DC point), the mean of a whole capture does
    med = np.median(x.real) + 1j * np.median(x.imag)
    d = np.abs(x - med)
    near = d <= 2 * np.median(d) + 1e-9
    return x - x[near].mean()


def capture_span(us):
    # a whole number of microseconds that is a multiple of 15 and a good FFT size, so that every rate code gives a
    # whole number of samples and 1 MHz is a whole number of bins
    d = 15 * math.ceil(us / 15)
    while True:
        m = d
        for p in (2, 3, 5):
            while m % p == 0:
                m //= p
        if m == 1:
            return d
        d += 15


def spectrum(x, fs_mhz):
    span = capture_span(len(x) / fs_mhz + 8)
    n = round(fs_mhz * span)
    return np.fft.fft(x, n) / n, span


def channel(spec, span, offset_mhz, passband=0.65, stopband=0.95, delay_us=0.0):
    # the signal around offset_mhz moved to 0 Hz, at 8 MS/s; sample n is the instant n / 8 + delay_us
    m = round(offset_mhz * span)
    top = min(int(stopband * span), 4 * span - 1)
    k = np.arange(-top, top + 1)
    f = k / span
    roll = np.clip((stopband - np.abs(f)) / (stopband - passband), 0, 1)
    inside = np.abs(k + m) < len(spec) / 2
    bins = np.zeros(SPS * span, dtype=complex)
    bins[k] = spec[(k + m) % len(spec)] * np.sin(roll * np.pi / 2) ** 2 * inside * np.exp(2j * np.pi * f * delay_us)
    y = np.fft.ifft(bins) * len(bins)
    rest = offset_mhz - m / span
    if abs(rest) < 1e-9:
        return y
    # the end of y is the time just before sample 0, and has to turn with it
    n = np.arange(len(y))
    n[-BEFORE * SPS:] -= len(y)
    return y * np.exp(-2j * np.pi * rest * n / SPS)


@lru_cache(maxsize=1)
def pulse():
    # phase step per sample of one bit, in units of pi * h: Gaussian (BT 0.5) filtered rectangle, 3 symbols long
    s = math.sqrt(2 * math.log(2)) / math.pi
    t = (np.arange(3 * SPS) + 0.5) / SPS - 1
    g = np.array([math.erf(v / s) - math.erf((v - 1) / s) for v in t])
    return g / g.sum()


def phase_of(bits, h):
    # phase at each sample of a bit sequence (bit 0 starts at sample 0), bits outside it left out
    up = np.zeros((*np.shape(bits), SPS))
    up[..., 0] = 2.0 * np.asarray(bits) - 1
    up = up.reshape(*np.shape(bits)[:-1], -1)
    flat = up.reshape(-1, up.shape[-1])
    step = np.array([np.convolve(row, pulse())[SPS:SPS + up.shape[-1]] for row in flat]).reshape(up.shape)
    return np.pi * h * (np.cumsum(step, axis=-1) - step)


@lru_cache(maxsize=64)
def templates(h):
    n = WINDOW + 2
    bits = (np.arange(1 << n)[:, None] >> np.arange(n)) & 1
    wave = np.exp(1j * phase_of(bits, h))[:, SPS:-SPS]
    return bits[:, n // 2] == 1, np.conj(wave).T


def bit_metrics(y, first, count, h):
    # for each symbol: how much better a 1 explains the surrounding symbols than a 0 (phase unknown)
    ones, bank = templates(round(h, 2))
    side = WINDOW // 2 * SPS
    # y is one period of an inverse FFT with silence at its end: what precedes sample 0 is found there
    seen = y[np.arange(first * SPS - side, (first + count) * SPS + side) % len(y)]
    rows = np.lib.stride_tricks.sliding_window_view(seen, WINDOW * SPS)[::SPS]
    score = np.abs(rows @ bank)
    return score[:, ones].max(axis=1) - score[:, ~ones].max(axis=1)


def smooth(v, n):
    n = min(n, len(v))
    if n < 2:
        return v
    c = np.cumsum(np.concatenate(([0], v)))
    lo = np.clip(np.arange(len(v)) - n // 2, 0, len(v))
    hi = np.clip(np.arange(len(v)) + n - n // 2, 0, len(v))
    return (c[hi] - c[lo]) / (hi - lo)


def fit(y, bits, h):
    # compares y with the waveform of (mostly right) bits from sample 0 on. Returns y without its slow frequency
    # error, that error in MHz per symbol, a better h, and how much later than sample 0 the first bit starts in us.
    n = len(bits) * SPS
    z = y[:n] * np.exp(-1j * phase_of(bits, h))
    sym = z.reshape(-1, SPS).mean(axis=1)
    step = sym[1:] * np.conj(sym[:-1])
    turn = np.angle(smooth(step, 48))
    turn = np.concatenate((turn[:1], turn))
    path = np.cumsum(turn) - turn / 2
    # past the bits the last frequency goes on, so that the next part of a packet starts close to right. The end of
    # y is what came just before sample 0 (one period of an inverse FFT), so it continues the first frequency back.
    at = (np.arange(len(y)) + 0.5) / SPS - 0.5
    at[-BEFORE * SPS:] -= len(y) / SPS
    phase = (np.interp(at, np.arange(len(path)), path) + np.maximum(at - (len(path) - 1), 0) * turn[-1]
             + np.minimum(at, 0) * turn[0])
    out = y * np.exp(-1j * phase)
    slow = np.exp(-1j * phase[:n])
    # what is left of the phase follows the unit phase when h is off, and its slope when the timing is
    z = z * slow
    left = np.angle(z * np.conj(smooth(z, 12 * SPS + 1)))
    unit = phase_of(bits, 1.0)
    slope = np.gradient(unit) * SPS * h
    regress = np.array([unit - smooth(unit, 12 * SPS + 1), -(slope - smooth(slope, 12 * SPS + 1))])
    dh, late = np.linalg.solve(regress @ regress.T, regress @ left)
    return out, turn / (2 * np.pi), float(np.clip(h + dh, 0.15, 0.8)), float(np.clip(late, -0.5, 0.5))


def residual_snr(y, bits, h):
    # signal to everything that is not the remodulated packet, in dB per 1 MHz
    n = len(bits) * SPS
    z = y[:n] * np.exp(-1j * phase_of(bits, h))
    ref = smooth(z, 8 * SPS + 1)
    err = np.mean(np.abs(z - ref) ** 2)
    sig = np.mean(np.abs(ref) ** 2)
    return 10 * math.log10(max(sig, 1e-12) / max(err / noise_bandwidth(), 1e-12))


@lru_cache(maxsize=1)
def noise_bandwidth(passband=0.65, stopband=0.95):
    # MHz of the default channel filter; the 3/8 is the mean of sin^4 over its slopes
    return 2 * passband + 2 * (stopband - passband) * 3 / 8


def symbol_turns(word_bits):
    # phase turn over each symbol for h = 1; what follows a sync word starts with the opposite bit
    return np.diff(phase_of(np.append(word_bits, 1 - word_bits[-1]), 1.0)[::SPS])


def search_metric(phasors, word_bits):
    # |mean over the 64 symbols of (one-symbol phase turn) x (expected turn, conjugate)| for every start sample
    want = symbol_turns(word_bits) * SEARCH_H
    n = phasors.shape[-1]
    kernel = np.zeros(n, dtype=complex)
    kernel[np.arange(1, 65) * SPS] = np.exp(1j * want)
    return np.fft.ifft(np.fft.fft(phasors, axis=-1) * np.conj(np.fft.fft(kernel)), axis=-1) / 64


def turns(y):
    d = np.zeros_like(y)
    d[..., SPS:] = y[..., SPS:] * np.conj(y[..., :-SPS])
    return d / np.maximum(np.abs(d), 1e-12)


def burst_end(power, start, level, floor):
    # sample at which a burst of this level, on from `start`, ends; None when it runs past the end of the capture
    slow = smooth(power, 16 * SPS)
    half = (level + floor) / 2
    low = np.flatnonzero(slow[start:] < half)
    if len(low) == 0:
        return None
    mid = start + low[0]
    a, b = max(mid - 24 * SPS, start), min(mid + 24 * SPS, len(power))
    # best place for a single step from level to floor
    gain = np.cumsum(power[a:b] - half)
    return a + int(np.argmax(gain)) + 1
