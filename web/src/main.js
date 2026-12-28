// SPDX-License-Identifier: AGPL-3.0-or-later
// Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md
import { Board, NoPlayer, PortLost, USB_FILTERS } from './board.js'
import { openFile } from './decode.js'
import { firmware, install, portAgain, WrongChip } from './flash.js'
import { Player } from './player.js'
import { Wire } from './wire.js'

const $ = id => document.getElementById(id)
const player = new Player(openFile)
const wire = new Wire($('wire'))
let board = null
let port = null
let fw = null
let asked = false // a search or a connect of ours is running
let chosen = '' // the headphones we want: they are connected again after a restart

const show = (section, state) => ($(section).dataset.state = state)
const fail = (section, text = '') => {
  $(`${section}-error`).textContent = text
  $(`${section}-error`).hidden = !text
}
const clock = s => `${Math.floor(s / 60)}:${String(Math.floor(s % 60)).padStart(2, '0')}`
const chipName = c => c.toUpperCase().replace('ESP32', 'ESP32-')

function make(tag, props = {}, ...inside) {
  const el = Object.assign(document.createElement(tag), props)
  el.append(...inside)
  return el
}

// ---- board ----

async function select(filters = USB_FILTERS) {
  fail('board')
  let p
  try {
    p = await navigator.serial.requestPort({ filters })
  } catch (e) {
    if (e.name !== 'NotFoundError') fail('board', e.message)
    return // the list was closed
  }
  await use(p)
}

async function use(p) {
  port = p
  show('board', 'opening')
  try {
    meet(await started(p))
  } catch (e) {
    if (e instanceof NoPlayer) return show('board', 'empty')
    show('board', 'none')
    if (e instanceof PortLost) return fail('board', LOST())
    fail('board', 'The board could not be opened. Close other programs that use it (a serial monitor, an IDE), then select it again.')
  }
}

// Python's serial library (esptool, idf.py monitor, PlatformIO) leaves a Linux port so that a read with nothing to read
// gives 0 bytes, which Chromium takes for a pulled plug. Only a program on the computer can put that right
const LOST = () => /Linux/.test(navigator.platform) && !/Android/.test(navigator.userAgent)
  ? 'The browser lost the board as soon as it opened it. On Linux this happens after esptool or a serial monitor has used the port. Run "stty -F /dev/ttyACM0 min 1" in a terminal (with the name of your port), then select the board again.'
  : 'The board went away while it was opened. Check the cable, then select the board again.'

async function started(p, ms) {
  const b = new Board(p).on('log', onLog) // from the start: it also shows what another program says
  await b.open(ms)
  return b
}

function meet(b) {
  board = b
  port = b.port
  const { chip, version, error } = b.info
  $('board-chip').textContent = $('wire-board').textContent = chipName(chip)
  $('board-version').textContent = version
  offer()
  show('board', 'ready')
  wire.board = true
  wire.draw()
  b.on('state', onState).on('bonds', known).on('restart', onRestart).on('lost', () => gone('The board was unplugged.'))
    .on('key', onKey).on('volume', m => ($('volume').value = m.volume)).on('stats', onStats)
    .on('taken', n => wire.taken(n))
  player.attach(b)
  if (error) {
    fail('board', `Bluetooth did not start on this board (${error}). Press its reset button, or install the player again.`)
    return
  }
  onState(b.state)
  known()
  if (b.bonds.length && b.state.state === 'idle') connect(b.bonds[0]?.addr, b.bonds[0]?.name)
}

// a board with an older (or other) player than this page has
function offer() {
  $('update').hidden = !fw || !board || (fw.version === board.info.version && !board.info.error)
}

function gone(why = '') {
  board = null
  player.detach()
  wire.board = wire.phones = false
  wire.clear()
  $('wire-board').textContent = 'Board'
  show('board', 'none')
  show('phones', 'wait')
  fail('board', why)
  fail('phones')
  controls()
}

async function onRestart() {
  player.restarted()
  wire.clear()
  if (chosen) await connect(chosen, board?.bonds.find(b => b.addr === chosen)?.name)
}

async function release() {
  const b = board
  gone()
  await b?.close()
}

async function flash() {
  const p = board?.port ?? port
  if (board) await release()
  fail('board')
  show('board', 'installing')
  $('install-bar').removeAttribute('value')
  $('install-text').textContent = 'Getting the board ready'
  let chip = ''
  try {
    fw ??= await firmware()
    await install(p, fw, {
      chip: c => {
        chip = c
        $('install-text').textContent = `Installing the player on the ${c}. Leave the cable in.`
      },
      progress: x => ($('install-bar').value = x),
      log: onLog,
    })
    $('install-bar').value = 1
    $('install-text').textContent = 'Installed. The board starts'
    meet(await portAgain(p, q => started(q, 4000)))
  } catch (e) {
    onLog(String(e.stack ?? e))
    show('board', 'empty')
    if (e instanceof WrongChip) fail('board', `This is an ${e.message}. The player runs on the ESP32-C3, S3 and C6.`)
    else if (chip && $('install-bar').value === 1) fail('board', 'The player is installed, but the board has not started. Press its reset button, then select it again.')
    else fail('board', `Installing did not work: ${e.message}. Hold BOOT on the board, press RESET, let go of BOOT, and try again.`)
  }
}

// ---- headphones ----

const WHY = {
  ESP_ERR_TIMEOUT: 'No answer. Check that they are on, close to the board, and not connected to another phone or computer.',
  ESP_ERR_NOT_ALLOWED: 'They are busy with another phone or computer. Disconnect them there, then try again.',
  ESP_FAIL: 'The connection broke off. Put them in pairing mode and try again.',
  ESP_ERR_NOT_FINISHED: '',
  timeout: 'The board did not answer. Press its reset button and try again.',
}

function busy(text) {
  fail('phones')
  $('phones-text').textContent = text
  show('phones', 'busy')
}

async function connect(addr, name) {
  if (!board) return
  const b = board
  busy(`Connecting to ${name || 'your headphones'}`)
  asked = true
  const error = await b.connect(addr)
  asked = false
  if (b !== board) return
  if (error) {
    show('phones', 'none')
    fail('phones', WHY[error] ?? `Connecting did not work (${error}).`)
    known()
  } else {
    chosen = b.state.addr
    $('found').replaceChildren()
  }
}

async function search() {
  const b = board
  busy('Searching for about ten seconds')
  let all = []
  let bad = ''
  asked = true
  try {
    all = await b.search()
  } catch {
    bad = 'The search did not work. Try again.'
  }
  asked = false
  if (b !== board) return
  show('phones', 'none')
  const sound = all.filter(d => d.audio)
  const list = (sound.length ? sound : all).sort((x, y) => y.rssi - x.rssi)
  if (bad || !list.length) fail('phones', bad || 'Nothing found. Headphones can only be found while they are in pairing mode.')
  $('found').replaceChildren(...list.map(d => row(d, 'Connect')))
}

function row(d, text, more) {
  const go = make('button', { className: 'plain', textContent: text, onclick: () => connect(d.addr, d.name) })
  return make('li', {}, make('span', { textContent: d.name || d.addr }), go, ...(more ? [more] : []))
}

function known() {
  const list = (board?.bonds ?? []).filter(Boolean)
  $('known').replaceChildren(...list.map(d => row(d, 'Connect', make('button', {
    className: 'plain', textContent: 'Forget', onclick: () => board.forget(d.addr),
  }))))
  $('phones-hint').textContent = list.length
    ? 'Connect headphones you have used before, or put new ones in pairing mode and search.'
    : 'Put your headphones or speaker in pairing mode, then search.'
}

function onState(s) {
  const on = s.state === 'connected' || s.state === 'streaming'
  if (on !== wire.phones) {
    wire.phones = on
    wire.draw()
    player.connected(on)
    if (on) $('volume').value = s.volume ?? $('volume').value
  }
  if (on) {
    $('phones-name').textContent = s.name || 'Headphones'
    show('phones', 'ready')
    fail('phones')
  } else if (s.state === 'connecting' && !asked) {
    busy(`Connecting to ${s.name || 'your headphones'}`) // begun before this page was opened
  } else if (s.state === 'idle' && !asked) {
    if ($('phones').dataset.state === 'ready' && chosen) fail('phones', 'The headphones have disconnected.')
    show('phones', 'none')
    $('quality').textContent = ''
  }
  $('wire-phones').textContent = on ? s.name || 'Headphones' : 'Headphones'
  controls()
}

function onKey({ key }) {
  if (key === 'play') player.play()
  else if (key === 'pause' || key === 'stop') player.pause()
  else if (key === 'next') player.next()
  else if (key === 'prev') player.previous()
}

let before = null
function onStats(m) {
  // SBC, joint stereo, 16 blocks of 8 bands: 13 bytes and two for each step of the bitpool, for 128 samples
  const rate = Math.round(((13 + 2 * m.bitpool) * 8 * 44.1) / 128)
  const lost = before ? m.dropped - before.dropped : 0
  $('quality').textContent = player.playing && board?.state.state === 'streaming'
    ? `gets ${rate} kbit/s${lost > 0 ? ', the connection is weak: move closer' : ''}` : ''
  before = m
  const rows = [
    ['Bitrate to the headphones', `${rate} kbit/s (bitpool ${m.bitpool})`], ['Packets sent', m.sent],
    ['Packets dropped', m.dropped], ['Times the sound ran out', m.underruns],
    ['Waiting on the board', `${Math.round((m.fill / 176400) * 1000)} ms`], ['Least free memory', `${Math.round(m.heap / 1024)} KB`],
  ]
  $('numbers').replaceChildren(...rows.flatMap(([k, v]) => [make('dt', { textContent: k }), make('dd', { textContent: v })]))
}

function onLog(line) {
  const log = $('log')
  const end = log.scrollTop + log.clientHeight > log.scrollHeight - 8
  log.append(line + '\n')
  while (log.childNodes.length > 400) log.firstChild.remove()
  if (end) log.scrollTop = log.scrollHeight
}

// ---- music ----

let cover = ''
function onTrack(t) {
  $('now').hidden = !t
  if (!t) return
  $('title').textContent = t.title
  $('artist').textContent = [t.artist, t.album].filter(Boolean).join(', ')
  URL.revokeObjectURL(cover)
  cover = t.picture ? URL.createObjectURL(t.picture) : ''
  if (cover) $('cover').style.backgroundImage = `url("${cover}")`
  else $('cover').removeAttribute('style')
  onPosition(player.position)
  tracks()
}

let dragging = false
function onPosition(s) {
  const all = player.track?.duration || 0
  if (!dragging) {
    $('seek').max = all || 1
    $('seek').value = s
  }
  const at = dragging ? +$('seek').value : s
  $('time').textContent = `${clock(Math.min(at, all))} / ${clock(all)}`
  $('seek').setAttribute('aria-valuetext', `${clock(at)} of ${clock(all)}`)
}

function tracks() {
  $('tracks').replaceChildren(...player.tracks.map(t => {
    const pick = make('button', { className: 'pick', disabled: !!t.error, onclick: () => player.pick(t.id) },
      make('span', { textContent: t.error ? `${t.title}: ${t.error}` : [t.artist, t.title].filter(Boolean).join(': ') }),
      make('span', { className: 'length', textContent: t.duration ? clock(t.duration) : '' }))
    const drop = make('button', { className: 'drop', textContent: '×', onclick: () => player.remove(t.id) })
    drop.setAttribute('aria-label', `Remove ${t.title}`)
    const li = make('li', { className: t.error ? 'off' : t === player.track ? 'now-on' : '' }, pick, drop)
    if (t === player.track) li.setAttribute('aria-current', 'true')
    return li
  }))
  $('music-hint').hidden = player.tracks.length > 0
  show('music', player.tracks.some(t => t.duration) ? 'ready' : 'none')
}

function controls() {
  const can = !!player.track && wire.phones
  for (const id of ['play', 'prev', 'next', 'seek']) $(id).disabled = !can
  $('volume').disabled = !wire.phones
  $('play').title = can ? '' : 'Connect headphones first'
}

async function add(files) {
  if (!files.length) return
  const first = !player.track
  const all = player.add(files)
  if (first) onTrack(player.track)
  await all
  if (first) onTrack(player.track)
  controls()
}

player.on('list', () => (tracks(), onTrack(player.track), controls()))
  .on('track', t => (wire.restart(), onTrack(t), controls()))
  .on('position', onPosition)
  .on('sound', b => wire.sound(b))
  .on('playing', on => {
    $('play').classList.toggle('playing', on)
    $('play').setAttribute('aria-label', on ? 'Pause' : 'Play')
  })

$('select').onclick = e => select(e.altKey ? [] : USB_FILTERS)
document.querySelector('[data-do=other]').onclick = () => select()
$('install').onclick = $('update').onclick = flash
$('release').onclick = release
$('search').onclick = search
$('cancel').onclick = () => board?.cancel()
$('leave').onclick = () => {
  chosen = ''
  board?.disconnect()
}
$('play').onclick = () => player.toggle()
$('prev').onclick = () => player.previous()
$('next').onclick = () => player.next()
$('volume').oninput = e => board?.volume(+e.target.value)
$('seek').oninput = () => {
  dragging = true
  onPosition(player.position)
}
$('seek').onchange = e => {
  dragging = false
  player.seek(+e.target.value)
}
$('add').onclick = () => $('files').click()
$('files').onchange = e => {
  add([...e.target.files])
  e.target.value = ''
}
$('demo').onclick = async e => {
  e.target.disabled = true
  const { demo } = await import('./demo.js')
  await add([demo()])
  player.pick(player.tracks.at(-1).id)
}

let over = 0
addEventListener('dragenter', e => {
  if (e.dataTransfer?.types.includes('Files')) document.body.classList.toggle('dropping', ++over > 0)
})
addEventListener('dragleave', () => {
  over = Math.max(0, over - 1)
  document.body.classList.toggle('dropping', over > 0)
})
addEventListener('dragover', e => e.preventDefault())
addEventListener('drop', e => {
  e.preventDefault()
  over = 0
  document.body.classList.remove('dropping')
  add([...e.dataTransfer.files])
})
addEventListener('keydown', e => {
  if (e.key !== ' ' || e.target.closest('button, input, summary, a, pre') || $('play').disabled) return
  e.preventDefault()
  player.toggle()
})

show('board', 'none')
show('phones', 'wait')
show('music', 'none')
controls()
$('source').href = __SOURCE__
if ($('licences')) $('licences-link').href = URL.createObjectURL(new Blob([$('licences').textContent], { type: 'text/plain;charset=utf-8' }))
firmware().then(f => (fw = f, offer()), () => {}) // or later, when it is wanted
if (!navigator.serial) {
  $('unsupported').hidden = false
  $('select').disabled = true
} else {
  // a board that was chosen here before
  navigator.serial.getPorts().then(ports => {
    const mine = ports.filter(p => p.getInfo().usbVendorId === USB_FILTERS[0].usbVendorId)
    if (mine.length === 1) use(mine[0])
  }, () => {})
}
