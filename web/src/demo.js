// SPDX-License-Identifier: AGPL-3.0-or-later
// Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md
// a tune to try without a file of one's own: the start of the Prelude in C (BWV 846, J. S. Bach, 1722), on plucked
// strings made up here
const RATE = 44100
const BARS = [
  [60, 64, 67, 72, 76], [60, 62, 69, 74, 77], [59, 62, 67, 74, 77], [60, 64, 67, 72, 76],
  [60, 64, 69, 76, 81], [60, 62, 66, 69, 74], [59, 62, 67, 74, 79], [59, 60, 64, 67, 72],
  [57, 60, 64, 67, 72], [50, 57, 62, 66, 72], [55, 59, 62, 67, 71],
]
const NOTE = 0.2 // s

function pluck(out, at, midi, pan, gain) {
  const period = RATE / (440 * 2 ** ((midi - 69) / 12))
  const n = Math.floor(period - 0.5)
  const a = (1 - (period - 0.5 - n)) / (1 + (period - 0.5 - n)) // tunes between two samples
  const line = new Float32Array(n)
  let seed = midi * 7919 + at
  for (let i = 0; i < n; i++) {
    seed = (Math.imul(seed, 1103515245) + 12345) >>> 0
    line[i] = (seed / 2 ** 32) * 2 - 1
  }
  for (let k = 0; k < 2; k++) for (let i = 1; i < n; i++) line[i] = 0.5 * (line[i] + line[i - 1])
  let last = 0
  let xl = 0
  let yl = 0
  const len = Math.min(out[0].length - at, Math.floor(2.6 * RATE))
  for (let i = 0; i < len; i++) {
    const k = i % n
    const s = line[k]
    const x = 0.997 * 0.5 * (s + last)
    last = s
    yl = a * (x - yl) + xl
    xl = x
    line[k] = yl
    const v = s * gain * Math.min(1, (len - i) / 4000)
    out[0][at + i] += v * (1 - pan)
    out[1][at + i] += v * pan
  }
}

export function demo() {
  const total = BARS.length * 16 * NOTE + 3
  const out = [new Float32Array(Math.ceil(total * RATE)), new Float32Array(Math.ceil(total * RATE))]
  let t = 0.1
  const note = (midi, gain = 0.3) => {
    pluck(out, Math.round(t * RATE), midi, 0.3 + (0.4 * (midi - 48)) / 36, gain)
    t += NOTE
  }
  for (const [a, b, c, d, e] of BARS) for (let half = 0; half < 2; half++) for (const m of [a, b, c, d, e, c, d, e]) note(m)
  pluck(out, Math.round(t * RATE), 48, 0.4, 0.3)
  for (const m of [60, 64, 67, 72]) note(m)
  let peak = 0
  for (const ch of out) for (const v of ch) peak = Math.max(peak, Math.abs(v))
  const n = out[0].length
  const wav = new DataView(new ArrayBuffer(44 + 4 * n))
  const put = (at, s) => [...s].forEach((c, i) => wav.setUint8(at + i, c.charCodeAt(0)))
  put(0, 'RIFF')
  wav.setUint32(4, 36 + 4 * n, true)
  put(8, 'WAVEfmt ')
  wav.setUint32(16, 16, true)
  wav.setUint16(20, 1, true)
  wav.setUint16(22, 2, true)
  wav.setUint32(24, RATE, true)
  wav.setUint32(28, 4 * RATE, true)
  wav.setUint16(32, 4, true)
  wav.setUint16(34, 16, true)
  put(36, 'data')
  wav.setUint32(40, 4 * n, true)
  for (let i = 0; i < n; i++) for (let c = 0; c < 2; c++) wav.setInt16(44 + 4 * i + 2 * c, Math.round((out[c][i] / peak) * 0.7 * 32767), true)
  return new File([wav.buffer], 'Prelude in C (J. S. Bach).wav', { type: 'audio/wav' })
}
