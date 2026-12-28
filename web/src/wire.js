// SPDX-License-Identifier: AGPL-3.0-or-later
// Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md
// the line from this page over the board to the headphones, with the sound that is on its way: all of a piece over USB,
// cut into packets on the radio. It moves as the board takes the sound
const PIECE = 4096 // bytes in one bar: 23 ms
const STEP = 5 // px from bar to bar
const PACKET = 4 // bars between two breaks on the radio side

export class Wire {
  #canvas
  #sent = []
  #bars = []
  #count = 0
  #bytes = 0
  #peak = 0
  #due = false
  #calm = matchMedia('(prefers-reduced-motion: reduce)')
  #drawn = 0
  board = false
  phones = false

  constructor(canvas) {
    this.#canvas = canvas
    new ResizeObserver(() => this.draw()).observe(canvas)
    matchMedia('(prefers-color-scheme: dark)').addEventListener('change', () => this.draw())
  }

  // sound on its way to the board
  sound(bytes) {
    const x = new Int16Array(bytes.buffer, bytes.byteOffset, bytes.length >> 1)
    for (let i = 0; i < x.length; i += 8) this.#peak = Math.max(this.#peak, Math.abs(x[i]))
    this.#bytes += bytes.length
    while (this.#bytes >= PIECE) {
      this.#sent.push(this.#peak / 32768)
      this.#bytes -= PIECE
      this.#peak = 0
    }
  }

  // the board has taken `n` bytes of this run in all
  taken(n) {
    while ((this.#count + 1) * PIECE <= n && this.#sent.length) {
      this.#bars.unshift({ level: this.#sent.shift(), n: this.#count++ })
      if (this.#bars.length > 600) this.#bars.pop()
    }
    this.draw()
  }

  restart() {
    this.#sent = []
    this.#count = this.#bytes = this.#peak = 0
  }

  clear() {
    this.restart()
    this.#bars = []
    this.draw()
  }

  draw() {
    if (this.#due) return
    if (this.#calm.matches && performance.now() - this.#drawn < 500) return
    this.#due = true
    requestAnimationFrame(() => {
      this.#due = false
      this.#drawn = performance.now()
      this.#paint()
    })
  }

  #paint() {
    const c = this.#canvas
    const dpr = devicePixelRatio || 1
    const w = c.clientWidth
    const h = c.clientHeight
    if (c.width !== Math.round(w * dpr) || c.height !== Math.round(h * dpr)) {
      c.width = Math.round(w * dpr)
      c.height = Math.round(h * dpr)
    }
    const g = c.getContext('2d')
    const css = getComputedStyle(c)
    const [gold, line, board] = ['--gold', '--line', '--board'].map(k => css.getPropertyValue(k))
    const y = h / 2
    const r = Math.min(16, h / 5)
    const mid = w / 2
    g.setTransform(dpr, 0, 0, dpr, 0, 0)
    g.clearRect(0, 0, w, h)
    g.lineCap = 'round'
    const run = (from, to, on, dash) => {
      g.strokeStyle = on ? gold : line
      g.lineWidth = 6
      g.setLineDash(dash)
      g.beginPath()
      g.moveTo(from, y)
      g.lineTo(to, y)
      g.stroke()
      g.setLineDash([])
    }
    run(r, mid, this.board, [])
    const first = r * 2 + 6
    const last = this.phones && this.#bars.length ? first + this.#bars.length * STEP : 0
    if (last < w - r) run(Math.max(mid + r + 8, last), w - r, this.phones, [PACKET * STEP - 11, STEP + 11])
    g.strokeStyle = gold
    g.lineWidth = 3
    g.beginPath()
    this.#bars.forEach(({ level, n }, i) => {
      const x = first + i * STEP
      if (x > w - r * 2 - 4 || Math.abs(x - mid) < r + 5) return
      if (x > mid && (!this.phones || n % (PACKET + 1) === PACKET)) return
      if (x > mid && n % (PACKET + 1)) {
        // one packet: its bars hang together
        g.moveTo(x, y)
        g.lineTo(x + STEP, y)
      }
      const tall = Math.max(3, level * (h / 2 - 3))
      g.moveTo(x, y - tall)
      g.lineTo(x, y + tall)
    })
    g.stroke()
    for (const [x, on] of [[r, true], [mid, this.board], [w - r, this.phones]]) {
      g.beginPath()
      g.arc(x, y, r - 4, 0, 7)
      g.fillStyle = board
      g.fill()
      g.lineWidth = 8
      g.strokeStyle = on ? gold : line
      g.stroke()
    }
  }
}
