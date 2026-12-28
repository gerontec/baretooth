// SPDX-License-Identifier: AGPL-3.0-or-later
// Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md
// a board that runs examples/web_player, over its USB port
import * as proto from './proto.js'

export const USB_FILTERS = [{ usbVendorId: 0x303a }] // Espressif
const sleep = ms => new Promise(r => setTimeout(r, ms))
const u32 = n => n >>> 0

export class NoPlayer extends Error {} // the board runs something else
export class PortLost extends Error {} // the port went away while it was opened

export class Emitter {
  #on = {}
  on(type, fn) {
    ;(this.#on[type] ??= []).push(fn)
    return this
  }
  emit(type, data) {
    for (const fn of this.#on[type] ?? []) fn(data)
  }
}

export class Board extends Emitter {
  info = null // the board's hello
  state = { state: 'idle' }
  bonds = []
  log = []
  #port
  #reader = null
  #writer = null
  #closed = false
  #shut = null
  #loop = null
  #found = []
  #hello = null // the answer to ours, until all of it is here
  #waiting = new Map()
  #stream = 0
  #source = null
  #sent = 0
  #taken = 0
  #total = 0

  constructor(port) {
    super()
    this.#port = port
  }

  get port() {
    return this.#port
  }

  // opens the port and waits for the program on the board
  async open(ms = 5000) {
    await this.#port.open({ baudRate: 115200, bufferSize: 65536 })
    // in this order: RTS without DTR restarts the board, and both off at once can pass through that
    await this.#port.setSignals({ requestToSend: false }).catch(() => {})
    await this.#port.setSignals({ dataTerminalReady: false }).catch(() => {})
    this.#writer = this.#port.writable.getWriter()
    this.#loop = this.#read()
    const nonce = u32(Math.floor(Math.random() * 2 ** 32))
    const until = Date.now() + ms
    while (!this.#closed && Date.now() < until) {
      this.#send(proto.hello(nonce))
      const back = await this.#wait('hello', 400)
      if (back?.nonce === nonce) {
        this.info = back
        return back
      }
    }
    const lost = this.#closed
    await this.close()
    throw lost ? new PortLost('the port went away') : new NoPlayer('the board does not answer')
  }

  // the port is free again when this is through, also after it was lost
  close() {
    return (this.#shut ??= this.#end())
  }

  async #end() {
    this.#closed = true
    this.#source = null
    await this.#reader?.cancel().catch(() => {})
    await this.#loop
    try {
      this.#writer?.releaseLock()
    } catch {}
    await this.#port.close().catch(() => {})
  }

  async search(ms = 8000) {
    this.#found = []
    this.#send(proto.search(ms))
    const done = await this.#wait('done:scan', ms + 20000)
    if (!done) throw new Error('timeout')
    if (done.error) throw new Error(done.error)
    return this.#found
  }

  // '' when it worked, else what went wrong
  async connect(addr) {
    this.#send(addr ? proto.connect(addr) : proto.connectLast())
    const done = await this.#wait('done:connect', 75000)
    return done ? done.error : 'timeout'
  }

  cancel = () => this.#send(proto.cancel())
  disconnect = () => this.#send(proto.disconnect())
  forget = addr => this.#send(proto.forget(addr))
  volume = v => this.#send(proto.volume(v))
  play = () => this.#send(proto.play())
  pause = () => this.#send(proto.pause())
  track = (t, position) => this.#send(proto.track(t, position))

  // a new run of 16-bit stereo sound at `rate`; what waits on the board is dropped. source(max) gives the next bytes (up
  // to max), null when there are none yet, or 'end'
  stream(source, rate) {
    this.#stream = (this.#stream + 1) & 255
    this.#source = source
    this.#sent = this.#taken = this.#total = 0
    this.#send(proto.newStream(this.#stream, rate, 2))
    this.pump()
  }

  // sends as much as the board has room for. Also to be called when the source has something again
  pump() {
    const parts = []
    while (this.#source && this.info) {
      const room = this.info.buffer - u32(this.#sent - this.#taken)
      if (room < proto.MAX_DATA) break
      const data = this.#source(proto.MAX_DATA)
      if (data === 'end') {
        parts.push(proto.end(this.#stream))
        this.#source = null
      } else if (data?.length) {
        parts.push(proto.message('A', data, this.#stream))
        this.#sent = u32(this.#sent + data.length)
      } else break
    }
    if (parts.length) this.#send(concat(parts))
  }

  #send(data) {
    if (!this.#closed) this.#writer?.write(data).catch(e => this.#lose(e))
  }

  #wait(key, ms) {
    return new Promise(resolve => {
      const t = setTimeout(() => done(null), ms)
      const done = v => {
        clearTimeout(t)
        this.#waiting.delete(key)
        resolve(v)
      }
      this.#waiting.set(key, done)
    })
  }

  async #read() {
    const lines = new proto.Lines()
    while (!this.#closed && this.#port.readable) {
      try {
        this.#reader = this.#port.readable.getReader()
        for (;;) {
          const { value, done } = await this.#reader.read()
          if (done) break
          for (const line of lines.push(value)) this.#line(line)
        }
      } catch (e) {
        // a broken byte does not end the port, a pulled plug does: then `readable` is gone
        if (!this.#port.readable) return this.#lose(e)
        await sleep(10)
      } finally {
        this.#reader?.releaseLock()
        this.#reader = null
      }
    }
    if (!this.#closed) this.#lose(new Error('port closed'))
  }

  #lose() {
    if (this.#closed) return
    this.close()
    for (const done of [...this.#waiting.values()]) done(null)
    this.emit('lost')
  }

  #line({ credit, json, log }) {
    if (credit) {
      if (credit.stream !== this.#stream) return
      const more = u32(credit.taken - this.#taken)
      if (more === 0 || more > 0x7fffffff) return
      this.#taken = credit.taken
      this.#total += more
      this.pump()
      this.emit('taken', this.#total)
    } else if (json) this.#json(json)
    else {
      this.log.push(log)
      if (this.log.length > 500) this.log.splice(0, 100)
      this.emit('log', log)
    }
  }

  #greeted() {
    if (this.#hello) this.#waiting.get('hello')?.(this.#hello)
    this.#hello = null
  }

  #json(m) {
    if (m.t === 'hello') {
      // it says hello by itself after a restart (the reset button, a loose cable): then it plays nothing any more
      if (m.nonce === 0 && this.info) this.emit('restart')
      this.#hello = m
      if (m.error) this.#greeted()
    } else if (m.t === 'done') this.#waiting.get('done:' + m.op)?.(m)
    else if (m.t === 'found') this.#found.push(m)
    else if (m.t === 'bonds') {
      this.bonds = []
      this.emit('bonds')
    } else if (m.t === 'bond') {
      this.bonds[m.i] = m
      this.emit('bonds')
    } else if (m.t === 'state') {
      this.state = m
      this.emit('state', m)
      this.#greeted()
    } else if (m.t === 'step') {
      this.state = { ...this.state, state: m.state }
      this.emit('state', this.state)
    } else if (m.t === 'ended') {
      if (m.stream === this.#stream) this.emit('ended')
    } else this.emit(m.t, m) // key, volume, stats, busy
  }
}

export function concat(parts) {
  const out = new Uint8Array(parts.reduce((n, p) => n + p.length, 0))
  let at = 0
  for (const p of parts) {
    out.set(p, at)
    at += p.length
  }
  return out
}
