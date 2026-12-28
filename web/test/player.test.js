// SPDX-License-Identifier: AGPL-3.0-or-later
// Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md
import assert from 'node:assert/strict'
import test from 'node:test'
import { Board, NoPlayer, PortLost, concat } from '../src/board.js'
import { Player } from '../src/player.js'
import { simBoard } from './sim.js'

const RATE = 44100
const until = async (fn, what, ms = 8000) => {
  for (const end = Date.now() + ms; Date.now() < end; await new Promise(r => setTimeout(r, 5))) if (fn()) return
  assert.fail(`never: ${what}`)
}
// a "file" is { name, first, n }: n samples that count up from `first`, so that each place in the sound shows itself
const openFile = async f => {
  if (f.broken) throw new Error('not music')
  return {
    title: f.name, artist: 'A', album: 'B', duration: f.n / RATE, rate: RATE, picture: null,
    async *sound(start = 0) {
      for (let i = Math.round(start * RATE); i < f.n; i += 1152) {
        await null
        const x = Float32Array.from({ length: Math.min(1152, f.n - i) }, (_, k) => ((f.first + i + k) % 30000) / 32768)
        yield [x, x]
      }
    },
  }
}
const file = (name, first, seconds) => ({ name, first, n: Math.round(seconds * RATE) })
const samples = sound => {
  const b = concat(sound)
  return new Int16Array(b.buffer, 0, b.length / 2).filter((_, i) => i % 2 === 0)
}

async function setup(files, o = {}) {
  const sim = simBoard({ speed: 20, bonds: [{ addr: 'AA:00:00:00:00:01', name: 'Phones' }], ...o })
  const board = new Board(sim.port)
  await board.open()
  const player = new Player(openFile, 50)
  player.attach(board)
  assert.equal(await board.connect(), '')
  player.connected(true)
  await player.add(files)
  return { sim, board, player }
}

test('says who it is, or that there is no player', async () => {
  const { board } = await setup([])
  assert.equal(board.info.chip, 'esp32c3')
  assert.equal(board.state.state, 'connected')
  assert.equal(board.bonds[0].name, 'Phones')
  await board.close()
  const other = simBoard({ answers: false })
  await assert.rejects(new Board(other.port).open(300), NoPlayer)
  assert.equal(other.port.readable, null) // closed, so that the flasher can have it
})

test('opening a board does not restart it', async () => {
  const { sim, board } = await setup([])
  assert.equal(sim.restarts, 0)
  await board.close()
})

test('a port that is lost at once is said so, and is free again', async () => {
  const sim = simBoard({ dies: true })
  const t = Date.now()
  await assert.rejects(new Board(sim.port).open(), PortLost)
  assert.ok(Date.now() - t < 1000)
  await sim.port.open()
})

test('search and connect', async () => {
  const { board } = await setup([], { found: [{ addr: 'AA:00:00:00:00:02', name: 'Box' }] })
  assert.deepEqual((await board.search()).map(f => f.name), ['Box'])
  assert.equal(await board.connect('AA:00:00:00:00:02'), '')
  assert.equal(board.state.name, 'Box')
  board.forget('AA:00:00:00:00:01')
  await until(() => board.bonds.length === 1, 'forgotten')
  assert.equal(await board.connect('AA:00:00:00:00:09'), 'ESP_ERR_NOT_FOUND')
  await board.close()
})

test('plays one track after the other without a gap, then stops', async () => {
  const { sim, board, player } = await setup([file('one', 0, 7), file('two', 5, 6)])
  const seen = []
  player.on('track', t => seen.push(t.title))
  player.play()
  await until(() => seen.includes('two'), 'second track')
  assert.ok(player.position < 1)
  await until(() => !player.playing, 'the end')
  assert.equal(sim.streams.length, 1)
  const x = samples(sim.sound)
  assert.equal(x.length, 13 * RATE)
  assert.ok(x.every((v, i) => v === (i < 7 * RATE ? i : 5 + i - 7 * RATE) % 30000))
  assert.equal(sim.overrun, 0)
  assert.deepEqual(sim.tracks.map(t => [t.title, t.duration]), [['one', 7000], ['two', 6000]])
  assert.equal(player.track.title, 'one')
  assert.equal(player.position, 0)
  await board.close()
})

test('a jump starts at the right place', async () => {
  const { sim, board, player } = await setup([file('one', 0, 20), file('two', 100, 20)])
  player.play()
  await until(() => player.position > 1, 'playing')
  player.seek(12)
  await until(() => sim.streams.length === 2 && sim.sound.length > 5, 'second run')
  assert.equal(samples(sim.sound)[0], (12 * RATE) % 30000)
  assert.equal(sim.tracks.at(-1).position, 12000)
  await until(() => player.position > 12.5, 'going on')
  player.next()
  assert.equal(player.track.title, 'two')
  await until(() => sim.streams.length === 3 && sim.sound.length > 5, 'third run')
  assert.equal(samples(sim.sound)[0], 100)
  player.previous()
  assert.equal(player.track.title, 'one')
  await board.close()
})

test('without headphones nothing plays', async () => {
  const { sim, player, board } = await setup([file('one', 0, 9), file('two', 5, 9)])
  player.connected(false)
  player.pick(player.tracks[1].id)
  assert.equal(player.track.title, 'two')
  assert.equal(player.playing, false)
  player.play()
  assert.equal(player.playing, false)
  assert.equal(sim.streams.length, 0)
  player.connected(true)
  player.play()
  await until(() => sim.sound.length > 5, 'playing')
  assert.equal(samples(sim.sound)[0], 5)
  await board.close()
})

test('pause keeps the place', async () => {
  const { sim, board, player } = await setup([file('one', 0, 20)])
  player.play()
  await until(() => player.position > 1, 'playing')
  player.pause()
  await until(() => sim.state === 'connected', 'paused')
  const p = player.position
  await new Promise(r => setTimeout(r, 60))
  assert.ok(player.position - p < 0.5)
  player.play()
  await until(() => player.position > p + 1, 'going on')
  assert.equal(sim.streams.length, 1)
  player.pause()
  player.seek(3)
  assert.equal(player.position, 3)
  player.play()
  await until(() => sim.streams.length === 2 && sim.sound.length, 'new run')
  assert.equal(samples(sim.sound)[0], (3 * RATE) % 30000)
  await board.close()
})

test('a file that is no music is passed over', async () => {
  const { sim, board, player } = await setup([file('one', 0, 2), { name: 'x.txt', broken: true }, file('three', 7, 2)])
  assert.equal(player.tracks[1].error, 'not music')
  player.play()
  await until(() => player.track.title === 'three', 'third')
  await until(() => !player.playing, 'the end')
  assert.equal(samples(sim.sound).length, 4 * RATE)
  await board.close()
})

test('taking away the next track that was sent ahead', async () => {
  const { sim, board, player } = await setup([file('one', 0, 3), file('two', 50, 9), file('three', 90, 2)])
  player.play()
  await until(() => player.position > 1, 'playing')
  player.remove(player.tracks[1].id)
  await until(() => player.track.title === 'three', 'third')
  await until(() => !player.playing, 'the end')
  assert.ok(!sim.tracks.some(t => t.title === 'two'))
  await board.close()
})

test('files added at the end go on behind it', async () => {
  const { board, player } = await setup([file('one', 0, 3)])
  player.play()
  await until(() => player.position > 1, 'playing')
  await player.add([file('two', 3, 2)])
  await until(() => player.track.title === 'two', 'second')
  await until(() => !player.playing, 'the end')
  await board.close()
})

test('a restarted board and a pulled plug', async () => {
  const { sim, board, player } = await setup([file('one', 0, 20)])
  const seen = []
  board.on('restart', () => (seen.push('restart'), player.restarted())).on('lost', () => (seen.push('lost'), player.detach()))
  player.play()
  await until(() => player.position > 1, 'playing')
  const at = player.position
  sim.restart()
  await until(() => seen.length === 1, 'restart')
  assert.equal(player.playing, false)
  assert.ok(Math.abs(player.position - at) < 1)
  assert.equal(await board.connect(), '')
  player.play()
  await until(() => player.position > at + 1, 'going on after the restart')
  assert.equal(sim.streams.length, 2)
  sim.unplug()
  await until(() => seen[1] === 'lost', 'lost')
  player.play()
  assert.equal(player.playing, false)
})
