// SPDX-License-Identifier: AGPL-3.0-or-later
// Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md
import assert from 'node:assert/strict'
import { execFileSync } from 'node:child_process'
import { mkdtempSync, writeFileSync } from 'node:fs'
import { tmpdir } from 'node:os'
import { join } from 'node:path'
import test from 'node:test'
import * as p from '../src/proto.js'

const root = new URL('../../examples/web_player/', import.meta.url).pathname

test('the board reads every message as it was meant', () => {
  execFileSync('sh', [join(root, 'test/run.sh')])
  const pcm = Uint8Array.from({ length: 1024 }, (_, i) => i)
  const all = [
    p.hello(0xdeadbeef), p.search(8000), p.cancel(), p.connect('AA:BB:CC:DD:EE:01'), p.connectLast(), p.disconnect(),
    p.forget('00:11:22:33:44:55'), p.volume(300), p.volume(64), p.play(), p.pause(), p.newStream(9, 44100, 2),
    p.message('A', pcm, 9), p.end(9), p.track({ title: 'é', artist: '', album: 'B', duration: 1.5 }, 0.25),
  ]
  const file = join(mkdtempSync(join(tmpdir(), 'wp-')), 'messages')
  writeFileSync(file, Buffer.concat([...all.slice(0, 5), Buffer.from('BTnoise'), ...all.slice(5)]))
  const seen = execFileSync(join(root, 'test/build/test_web_proto'), [file], { encoding: 'utf8' }).trim().split('\n')
  assert.deepEqual(seen, [
    'H 0 4 efbeadde', 'S 0 2 401f', 'X 0 0 ', 'C 0 6 01eeddccbbaa', 'L 0 0 ', 'D 0 0 ', 'F 0 6 554433221100',
    'V 0 1 7f', 'V 0 1 40', 'P 0 0 ', 'U 0 0 ', 'N 9 5 44ac000002',
    'A 9 1024 ' + Buffer.from(pcm.subarray(0, 48)).toString('hex'), 'E 9 0 ', 'I 0 14 dc050000fa000000c3a900004200',
    'skipped 7',
  ])
})

test('long titles are cut between characters', () => {
  const m = p.track({ title: '音'.repeat(100), artist: 'x\0y', album: 'z'.repeat(300) })
  const [title, artist, album] = Buffer.from(m.subarray(16)).toString('utf8').split('\0')
  assert.equal(title, '音'.repeat(42))
  assert.equal(artist, 'x y')
  assert.equal(album.length, 127)
})

test('lines come together from any pieces', () => {
  const text = 'I (12) boot\r\n\n@c 3 4096\n\n@{"t":"found","name":"caf\u00e9 \\"1\\""}\n@{broken\n\x1b[0;32mI (5) x: y\x1b[0m\n@c 3'
  const want = [
    { log: 'I (12) boot' }, { credit: { stream: 3, taken: 4096 } }, { json: { t: 'found', name: 'café "1"' } },
    { log: '@{broken' }, { log: 'I (5) x: y' },
  ]
  const all = new TextEncoder().encode(text)
  for (const step of [1, 2, 3, 7, 1000]) {
    const l = new p.Lines()
    const got = []
    for (let i = 0; i < all.length; i += step) got.push(...l.push(all.subarray(i, i + step)))
    assert.deepEqual(got, want)
    assert.deepEqual(l.push(new TextEncoder().encode(' 5000\n')), [{ credit: { stream: 3, taken: 5000 } }])
  }
})
