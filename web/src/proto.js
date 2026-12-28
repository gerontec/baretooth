// SPDX-License-Identifier: AGPL-3.0-or-later
// Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md
// the messages between this page and the board. examples/web_player/main/web_proto.h describes them
export const PROTOCOL = 1
export const MAX_DATA = 1024
const HEAD = 8
const NONE = new Uint8Array(0)

export function crc16(b, n) {
  let c = 0xffff
  for (let i = 0; i < n; i++) {
    c ^= b[i] << 8
    for (let k = 0; k < 8; k++) c = (c & 0x8000 ? (c << 1) ^ 0x1021 : c << 1) & 0xffff
  }
  return c
}

export function message(type, data = NONE, stream = 0) {
  if (data.length > MAX_DATA) throw new RangeError('message too long')
  const m = new Uint8Array(HEAD + data.length)
  m.set([0x42, 0x54, type.charCodeAt(0), stream, data.length & 255, data.length >> 8])
  const c = crc16(m, 6)
  m[6] = c & 255
  m[7] = c >> 8
  m.set(data, HEAD)
  return m
}

const bytes = (...parts) => {
  const out = []
  for (const [size, v] of parts) for (let i = 0; i < size; i++) out.push((v >>> (8 * i)) & 255)
  return Uint8Array.from(out)
}

// 'AA:BB:CC:DD:EE:FF' as the library keeps it: the last byte first
export const address = text => Uint8Array.from(text.split(':').reverse(), x => parseInt(x, 16))

export const hello = nonce => message('H', bytes([4, nonce]))
export const search = ms => message('S', bytes([2, ms]))
export const cancel = () => message('X')
export const connect = addr => message('C', address(addr))
export const connectLast = () => message('L')
export const disconnect = () => message('D')
export const forget = addr => message('F', address(addr))
export const volume = v => message('V', bytes([1, Math.max(0, Math.min(127, Math.round(v)))]))
export const play = () => message('P')
export const pause = () => message('U')
export const newStream = (stream, rate, channels) => message('N', bytes([4, rate], [1, channels]), stream)
export const end = stream => message('E', NONE, stream)

// a headphone display shows 127 bytes at most; never cut inside a character
function text(s) {
  const b = new TextEncoder().encode(String(s ?? '').replace(/\0/g, ' '))
  let n = Math.min(b.length, 127)
  while (n > 0 && n < b.length && (b[n] & 0xc0) === 0x80) n--
  return [...b.subarray(0, n), 0]
}

export function track({ title, artist, album, duration = 0 }, position = 0) {
  const ms = s => Math.max(0, Math.round(s * 1000)) || 0
  return message('I', Uint8Array.from([...bytes([4, ms(duration)], [4, ms(position)]), ...text(title), ...text(artist), ...text(album)]))
}

// bytes from the board, in any pieces, to { credit }, { json } and { log }
export class Lines {
  #rest = ''
  #decode = new TextDecoder()

  push(chunk) {
    const out = []
    const lines = (this.#rest + this.#decode.decode(chunk, { stream: true })).split('\n')
    this.#rest = lines.pop().slice(-4096)
    for (const raw of lines) {
      const line = raw.replace(/\r$/, '')
      if (!line) continue
      const c = /^@c (\d+) (\d+)$/.exec(line)
      if (c) out.push({ credit: { stream: +c[1], taken: +c[2] } })
      else if (line.startsWith('@{')) {
        try {
          out.push({ json: JSON.parse(line.slice(1)) })
        } catch {
          out.push({ log: line })
        }
      } else out.push({ log: line.replace(/\x1b\[[0-9;]*m/g, '') })
    }
    return out
  }
}
