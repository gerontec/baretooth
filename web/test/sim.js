// SPDX-License-Identifier: AGPL-3.0-or-later
// Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md
// a board that runs examples/web_player, without the board: a serial port for tests, in Node and in the browser. Plays
// `speed` times as fast as real sound
export function simBoard({ speed = 1, buffer = 49152, answers = true, bonds = [], found = [], chip = 'esp32c3', version = '0.3.0+sim', connectError = '', dies = false } = {}) {
  const sim = { state: 'idle', playing: false, sound: [], streams: [], messages: [], tracks: [], overrun: 0, volume: 64, opens: 0, restarts: 0 }
  let out = null
  let busy = false
  const lines = { dataTerminalReady: true, requestToSend: true }
  let timer = 0
  let stats = 0
  let rest = new Uint8Array(0)
  let ring = 0
  let taken = 0
  let stream = 0
  let ended = false
  let last = 0
  let peer = { addr: '00:00:00:00:00:00', name: '' }
  const enc = new TextEncoder()
  const line = s => out?.enqueue(enc.encode(`\n${s}\n`))
  const say = o => line('@' + JSON.stringify(o))
  const state = s => {
    sim.state = s
    say({ t: 'step', state: s })
    say({ t: 'state', state: s, addr: peer.addr, name: peer.name, rate: s === 'idle' ? 0 : 44100, volume: sim.volume, avrcp: true, reason: 0 })
  }
  const sayBonds = () => {
    say({ t: 'bonds', n: bonds.length })
    bonds.forEach((b, i) => say({ t: 'bond', i, ...b }))
  }
  const hello = nonce => {
    say({ t: 'hello', nonce, proto: 1, version, chip, buffer, error: '' })
    sayBonds()
    state(sim.state)
  }
  const connect = who => {
    state('connecting')
    setTimeout(() => {
      if (connectError || !who) {
        state('idle')
        return say({ t: 'done', op: 'connect', error: connectError || 'ESP_ERR_NOT_FOUND' })
      }
      peer = who
      bonds = [who, ...bonds.filter(b => b.addr !== who.addr)]
      state('connected')
      say({ t: 'done', op: 'connect', error: '' })
      sayBonds()
    }, 300 / speed)
  }
  const address = d => [...d].reverse().map(x => x.toString(16).padStart(2, '0').toUpperCase()).join(':')

  function on(type, s, d) {
    sim.messages.push(type)
    const v = new DataView(d.buffer, d.byteOffset, d.length)
    if (type === 'H' && answers) hello(v.getUint32(0, true))
    else if (type === 'S') {
      setTimeout(() => {
        found.forEach(f => say({ t: 'found', rssi: -60, audio: true, ...f }))
        say({ t: 'done', op: 'scan', n: found.length, error: '' })
      }, 500 / speed)
    } else if (type === 'C') connect([...found, ...bonds].find(f => f.addr === address(d)))
    else if (type === 'L') connect(bonds[0])
    else if (type === 'D') state('idle')
    else if (type === 'F') {
      bonds = bonds.filter(b => b.addr !== address(d))
      sayBonds()
    } else if (type === 'V') sim.volume = d[0]
    else if (type === 'P') sim.playing = true
    else if (type === 'U') sim.playing = false
    else if (type === 'N') {
      stream = s
      ring = taken = 0
      ended = false
      sim.sound = []
      sim.streams.push(sim.sound)
    } else if (type === 'A' && s === stream) {
      if (ring + d.length > buffer) sim.overrun += d.length
      else {
        ring += d.length
        sim.sound.push(d.slice())
      }
    } else if (type === 'E' && s === stream) ended = true
    else if (type === 'I') {
      const [title, artist, album] = new TextDecoder().decode(d.subarray(8)).split('\0')
      sim.tracks.push({ duration: v.getUint32(0, true), position: v.getUint32(4, true), title, artist, album })
    }
    if (type === 'P' && sim.state === 'connected') state('streaming')
    if (type === 'U' && sim.state === 'streaming') state('connected')
  }

  function read(chunk) {
    const all = new Uint8Array(rest.length + chunk.length)
    all.set(rest)
    all.set(chunk, rest.length)
    let at = 0
    while (all.length - at >= 8) {
      const len = all[at + 4] | (all[at + 5] << 8)
      if (all[at] !== 0x42 || all[at + 1] !== 0x54) throw new Error('no message here')
      if (all.length - at < 8 + len) break
      on(String.fromCharCode(all[at + 2]), all[at + 3], all.slice(at + 8, at + 8 + len))
      at += 8 + len
    }
    rest = all.slice(at)
  }

  function tick() {
    const now = performance.now()
    const passed = now - last
    last = now
    if (sim.state !== 'streaming' || !sim.playing) return
    const n = Math.min(ring, 4 * Math.round((44100 * speed * passed) / 1000))
    ring -= n
    taken += n
    if (n) line(`@c ${stream} ${taken}`)
    if (ring === 0 && ended) {
      ended = false
      setTimeout(() => say({ t: 'ended', stream }), 100 / speed)
    }
  }

  sim.say = say
  sim.already = s => (out ? state(s) : (sim.state = s))
  sim.restart = () => {
    sim.playing = false
    ring = taken = 0
    state('idle')
    hello(0)
  }
  sim.unplug = () => {
    clearInterval(timer)
    clearInterval(stats)
    sim.port.readable = null
    out?.error(new Error('gone'))
    out = null
  }
  sim.port = {
    readable: null,
    writable: null,
    getInfo: () => ({ usbVendorId: 0x303a, usbProductId: 0x1001 }),
    // as an ESP32's USB port has it: RTS without DTR restarts the chip, and both off at once passes through that
    async setSignals(s) {
      if (s.dataTerminalReady === false && lines.requestToSend) sim.restarts++
      Object.assign(lines, s)
    },
    async open() {
      if (out || busy) throw new Error('already open')
      busy = true
      lines.dataTerminalReady = lines.requestToSend = true
      sim.opens++
      this.readable = new ReadableStream({ start: c => void (out = c), cancel: () => void (out = null) })
      this.writable = new WritableStream({ write: read })
      if (dies) {
        this.readable = null
        out.error(new Error('The device has been lost.'))
        return
      }
      last = performance.now()
      timer = setInterval(tick, 5)
      let n = 0
      timer.unref?.()
      stats = setInterval(() => say({ t: 'stats', bitpool: 35, sent: (n += 34), dropped: 0, underruns: 0, fill: ring, overrun: sim.overrun, heap: 60000 }), 500)
      stats.unref?.()
    },
    async close() {
      clearInterval(timer)
      clearInterval(stats)
      out = null
      this.readable = this.writable = null
      await new Promise(r => setTimeout(r, 30))
      busy = false
    },
  }
  return sim
}
