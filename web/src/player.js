// SPDX-License-Identifier: AGPL-3.0-or-later
// Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md
// the list of tracks and what plays of it. Sound of one track after the other goes to the board as one run, so there is
// no gap in between; a jump starts a new run
import { Emitter } from './board.js'
import { RATE, Resampler, toPcm } from './resample.js'

const AHEAD = 4 * RATE * 4 // bytes of sound kept ready: 4 s
const BYTES = 4 * RATE // a second
const LATE = 0.3 // s between leaving the board's buffer and being heard
const SETTLE = 2500 // ms between the headphones' connection and the first sound, which some would cut off

export class Player extends Emitter {
  tracks = []
  at = -1 // the track that plays
  playing = false
  #open
  #settle
  #phones = false // there is someone to play to
  #board = null
  #run = 0 // counts jumps: work for an older one stops
  #queue = []
  #queued = 0
  #marks = [] // { from: byte of the run, track, start: s }
  #given = 0
  #fed = false // all there is has been read
  #room = null
  #ready = 0
  #timer = 0
  #next = 1
  #live = false // the board has a run of ours
  position = 0

  constructor(openFile, settle = SETTLE) {
    super()
    this.#open = openFile
    this.#settle = settle
  }

  get track() {
    return this.tracks[this.at] ?? null
  }

  attach(board) {
    this.#board = board
    this.#live = false
    board.on('taken', n => this.#taken(n)).on('ended', () => this.#ended())
  }

  detach() {
    this.#board = null
    this.#phones = false
    this.#stop()
    this.#set(false)
  }

  // the headphones are there (or not any more)
  connected(yes) {
    this.#phones = yes
    if (yes) this.#ready = Date.now() + this.#settle
    else this.pause()
  }

  // the board has forgotten what it was sent
  restarted() {
    this.pause()
    this.#stop()
  }

  async add(files) {
    const fresh = [...files].map(file => ({ id: this.#next++, file, title: file.name.replace(/\.[^.]+$/, ''), artist: '', album: '', duration: 0, error: '' }))
    this.tracks.push(...fresh)
    if (this.at < 0 && fresh.length) this.at = this.tracks.indexOf(fresh[0])
    this.emit('list')
    for (const t of fresh) {
      await this.#load(t)
      this.emit('list')
    }
    this.#more()
    return fresh
  }

  async #load(t) {
    if (t.media || t.error) return
    try {
      t.media = await this.#open(t.file)
      const { title, artist, album, duration, picture } = t.media
      Object.assign(t, { title, artist, album, duration, picture })
    } catch (e) {
      t.error = e.message
    }
  }

  remove(id) {
    const i = this.tracks.findIndex(t => t.id === id)
    if (i < 0) return
    const current = i === this.at
    this.tracks.splice(i, 1)
    if (i < this.at || this.at >= this.tracks.length) this.at--
    if (this.at < 0 && this.tracks.length) this.at = 0
    if (current) {
      const on = this.playing && this.tracks.length > 0
      this.#stop()
      this.position = 0
      if (on) this.#jump(this.at, 0)
      else this.#set(false)
    } else if (this.#fed || this.#marks.some(m => m.track.id === id)) this.#again()
    this.emit('list')
  }

  // what comes after this track has changed after it was sent ahead
  #again() {
    if (this.#live) this.#jump(this.at, this.position)
  }

  play() {
    if (!this.#phones || !this.track || this.track.error || this.playing) return
    this.#set(true)
    if (!this.#live) this.#jump(this.at, this.position)
    else this.#start()
  }

  pause() {
    clearTimeout(this.#timer)
    if (!this.playing) return
    this.#set(false)
    this.#board?.pause()
  }

  toggle() {
    if (this.playing) this.pause()
    else this.play()
  }

  pick(id) {
    const i = this.tracks.findIndex(t => t.id === id)
    if (i < 0) return
    this.#set(this.#phones)
    this.#jump(i, 0)
  }

  next() {
    const i = this.#after(this.at)
    if (i >= 0) this.#jump(i, 0)
  }

  previous() {
    if (this.position > 3) return this.seek(0)
    let i = this.at - 1
    while (i >= 0 && this.tracks[i].error) i--
    this.#jump(Math.max(i, 0), 0)
  }

  seek(s) {
    if (this.track) this.#jump(this.at, Math.max(0, Math.min(s, Math.max(0, this.track.duration - 0.5))))
  }

  #after(i) {
    do i++
    while (this.tracks[i]?.error)
    return i < this.tracks.length ? i : -1
  }

  #set(playing) {
    if (this.playing === playing) return
    this.playing = playing
    this.emit('playing', playing)
  }

  #stop() {
    this.#run++
    this.#queue = []
    this.#queued = 0
    this.#marks = []
    this.#given = 0
    this.#fed = false
    this.#live = false
    clearTimeout(this.#timer)
    this.#room?.()
  }

  #jump(i, from) {
    this.#stop()
    this.at = i
    this.position = from
    this.emit('track', this.track)
    if (!this.track || !this.#board) return
    // a paused board is not sent anything: Play starts the run
    if (!this.playing) return
    this.#live = true
    this.#read(this.#run, i, from)
    this.#board.stream(max => this.#give(max), RATE)
    this.#start()
  }

  #start() {
    const wait = this.#ready - Date.now()
    clearTimeout(this.#timer)
    if (wait <= 0) this.#board?.play()
    else this.#timer = setTimeout(() => this.#board?.play(), wait)
  }

  // reads on, up to AHEAD, as long as this run counts
  async #read(run, i, from) {
    let track = this.tracks[i]
    let written = 0
    const put = ch => {
      if (!ch[0].length) return
      const pcm = toPcm(ch)
      this.#queue.push(new Uint8Array(pcm.buffer))
      this.#queued += pcm.byteLength
      written += pcm.byteLength
      this.#board?.pump()
    }
    while (track) {
      await this.#load(track)
      if (run !== this.#run) return
      if (!track.error) {
        this.#marks.push({ from: written, track, start: from })
        if (this.#marks.length === 1) this.#tell(this.#marks[0])
        try {
          const to44 = new Resampler(track.media.rate)
          for await (const ch of track.media.sound(from)) {
            if (run !== this.#run) return
            put(to44.push(ch))
            while (this.#queued > AHEAD && run === this.#run) await new Promise(r => (this.#room = r))
            if (run !== this.#run) return
          }
          put(to44.flush())
        } catch (e) {
          if (run !== this.#run) return
          track.error = `stopped: ${e.message}`
          this.emit('list')
        }
      }
      from = 0
      const n = this.#after(this.tracks.indexOf(track))
      track = n < 0 ? null : this.tracks[n]
    }
    this.#fed = true
    this.#board?.pump()
  }

  // files added while the last track plays go on behind it
  #more() {
    if (this.#fed && this.#live && this.playing) this.#again()
  }

  #give(max) {
    const q = this.#queue[0]
    if (!q) return this.#fed ? 'end' : null
    const out = q.subarray(0, max)
    if (out.length === q.length) this.#queue.shift()
    else this.#queue[0] = q.subarray(max)
    this.#queued -= out.length
    this.#given += out.length
    this.emit('sound', out)
    if (this.#queued < AHEAD / 2) {
      this.#room?.()
      this.#room = null
    }
    return out
  }

  #tell({ track, start }) {
    this.#board?.track(track, start)
  }

  #taken(n) {
    const heard = Math.max(0, n / BYTES - LATE)
    while (this.#marks.length > 1 && heard * BYTES >= this.#marks[1].from) {
      this.#marks.shift()
      const m = this.#marks[0]
      this.at = this.tracks.indexOf(m.track)
      this.#tell(m)
      this.emit('track', m.track)
    }
    const m = this.#marks[0]
    if (!m) return
    this.position = m.start + Math.max(0, heard - m.from / BYTES)
    this.emit('position', this.position)
  }

  #ended() {
    this.#board?.pause()
    this.#stop()
    this.position = 0
    const first = this.tracks.findIndex(t => !t.error)
    this.at = first < 0 ? this.at : first
    this.#set(false)
    this.emit('track', this.track)
  }
}
