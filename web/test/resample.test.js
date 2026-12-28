// SPDX-License-Identifier: AGPL-3.0-or-later
// Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md
import assert from 'node:assert/strict'
import test from 'node:test'
import { RATE, Resampler, toPcm } from '../src/resample.js'

const sine = (rate, hz, n) => Float32Array.from({ length: n }, (_, i) => 0.5 * Math.sin((2 * Math.PI * hz * i) / rate))

function run(from, hz, seconds, piece) {
  const r = new Resampler(from)
  const x = sine(from, hz, Math.round(from * seconds))
  const parts = []
  for (let i = 0; i < x.length; i += piece) parts.push(r.push([x.subarray(i, i + piece), x.subarray(i, i + piece)])[0].slice())
  parts.push(r.flush()[0].slice())
  return Float32Array.from(parts.flatMap(p => [...p]))
}

for (const from of [8000, 11025, 16000, 22050, 32000, 48000, 88200, 96000, 192000]) {
  test(`${from} Hz: right length, right sound`, () => {
    const hz = Math.min(997, from / 5)
    const y = run(from, hz, 0.5, 777)
    assert.ok(Math.abs(y.length - Math.round(from / 2) * RATE / from) <= 1, `${y.length} samples`)
    const want = sine(RATE, hz, y.length)
    let sig = 0
    let err = 0
    for (let i = 2000; i < y.length - 2000; i++) {
      sig += want[i] ** 2
      err += (y[i] - want[i]) ** 2
    }
    const snr = 10 * Math.log10(sig / err)
    assert.ok(snr > 85, `${snr.toFixed(1)} dB`)
  })
}

test('the size of the pieces makes no difference', () => {
  const a = run(48000, 440, 0.2, 128)
  const b = run(48000, 440, 0.2, 9600)
  assert.equal(a.length, b.length)
  assert.ok(a.every((v, i) => Math.abs(v - b[i]) < 1e-6))
})

test('what 44.1 kHz cannot hold is left out', () => {
  const y = run(96000, 30000, 0.2, 1000).subarray(2000, 6000)
  assert.ok(Math.max(...y.map(Math.abs)) < 1e-4)
})

test('16-bit sound at 44.1 kHz stays exactly the same', () => {
  const x = Int16Array.from({ length: 65536 }, (_, i) => i - 32768)
  const f = Float32Array.from(x, v => v / 32768)
  const out = toPcm(new Resampler(RATE).push([f, f]))
  assert.ok(x.every((v, i) => out[2 * i] === v && out[2 * i + 1] === v))
  assert.deepEqual([...toPcm([Float32Array.of(2, -2), Float32Array.of(0, 0)])], [32767, 0, -32768, 0])
})
