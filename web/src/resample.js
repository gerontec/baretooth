// SPDX-License-Identifier: AGPL-3.0-or-later
// Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md
// any sample rate to 44.1 kHz: a windowed sinc, one set of weights for each position between two samples
export const RATE = 44100
const HALF = 32 // zero crossings on each side
const BETA = 9 // Kaiser window: about -90 dB beside the pass band

const gcd = (a, b) => (b ? gcd(b, a % b) : a)

function bessel(x) {
  let sum = 1
  let t = 1
  for (let k = 1; t > 1e-12 * sum; k++) sum += t *= (x / (2 * k)) ** 2
  return sum
}

function weights(up, down) {
  const cut = Math.min(1, up / down) * 0.95
  const half = Math.ceil(HALF / cut)
  const table = []
  for (let p = 0; p < up; p++) {
    const w = new Float32Array(2 * half)
    let sum = 0
    for (let i = 0; i < 2 * half; i++) {
      const x = i - half + 1 - p / up
      const r = x / half
      const win = Math.abs(r) < 1 ? bessel(BETA * Math.sqrt(1 - r * r)) / bessel(BETA) : 0
      const s = x === 0 ? cut : Math.sin(Math.PI * x * cut) / (Math.PI * x)
      sum += w[i] = s * win
    }
    for (let i = 0; i < 2 * half; i++) w[i] /= sum
    table.push(w)
  }
  return table
}

// push([left, right]) as often as there is sound, then flush(). Both return [left, right] at 44.1 kHz
export class Resampler {
  constructor(from) {
    const g = gcd(from, RATE)
    this.up = RATE / g
    this.down = from / g
    this.same = from === RATE
    if (this.same) return
    this.table = weights(this.up, this.down)
    this.half = this.table[0].length / 2
    this.kept = [new Float32Array(this.half - 1), new Float32Array(this.half - 1)]
    this.at = 0 // the next output sample, in 1/up of an input sample after kept[half - 1]
    this.in = 0
    this.out = 0
  }

  push(ch) {
    if (this.same) return ch
    this.in += ch[0].length
    return this.#run(ch)
  }

  flush() {
    if (this.same) return [new Float32Array(0), new Float32Array(0)]
    const tail = this.#run([new Float32Array(this.half), new Float32Array(this.half)])
    const want = Math.max(0, Math.round((this.in * this.up) / this.down) - (this.out - tail[0].length))
    return tail.map(x => x.subarray(0, want))
  }

  #run(ch) {
    const { up, down, half, table } = this
    const buf = this.kept.map((k, i) => {
      const b = new Float32Array(k.length + ch[i].length)
      b.set(k)
      b.set(ch[i], k.length)
      return b
    })
    const spare = buf[0].length - 2 * half + 1 // places where all weights have a sample
    const n = spare > 0 ? Math.max(0, Math.ceil((spare * up - this.at) / down)) : 0
    const out = [new Float32Array(n), new Float32Array(n)]
    let at = this.at
    for (let k = 0; k < n; k++, at += down) {
      const from = Math.floor(at / up)
      const w = table[at % up]
      let l = 0
      let r = 0
      for (let i = 0; i < w.length; i++) {
        l += w[i] * buf[0][from + i]
        r += w[i] * buf[1][from + i]
      }
      out[0][k] = l
      out[1][k] = r
    }
    const drop = Math.min(Math.floor(at / up), buf[0].length)
    this.at = at - drop * up
    this.kept = buf.map(b => b.slice(drop))
    this.out += n
    return out
  }
}

// [left, right] to 16-bit PCM, left and right in turns. 16-bit files come through unchanged
export function toPcm([l, r]) {
  const out = new Int16Array(2 * l.length)
  for (let i = 0; i < l.length; i++) {
    out[2 * i] = Math.max(-32768, Math.min(32767, Math.round(l[i] * 32768)))
    out[2 * i + 1] = Math.max(-32768, Math.min(32767, Math.round(r[i] * 32768)))
  }
  return out
}
