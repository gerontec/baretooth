// SPDX-License-Identifier: AGPL-3.0-or-later
// Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md
// the built page with a simulated board (test/sim.js) in place of the browser's serial ports
import { readFileSync } from 'node:fs'
import { join } from 'node:path'
import { expect, test } from '@playwright/test'

const sim = readFileSync(join(import.meta.dirname, '../test/sim.js'), 'utf8').replace(/^export /gm, '')
const file = name => join(import.meta.dirname, 'files', name)
const PHONES = { addr: 'AA:BB:CC:00:00:01', name: 'Test Phones' }

async function open(page, o = {}, granted = false) {
  const errors = []
  page.on('pageerror', e => errors.push(e.message))
  page.on('console', m => m.type() === 'error' && errors.push(m.text()))
  await page.addInitScript(`{ ${sim}
    const sim = window.sim = simBoard(${JSON.stringify(o)})
    Object.defineProperty(navigator, 'serial', { value: {
      getPorts: async () => ${granted} ? [sim.port] : [], requestPort: async () => sim.port,
    } })
  }`)
  await page.goto('/')
  return errors
}

// the loudest frequency in what the board got, and how many samples there were
const heard = page => page.evaluate(() => {
  const n = sim.sound.reduce((n, p) => n + p.length, 0)
  const all = new Uint8Array(n)
  let at = 0
  for (const p of sim.sound) { all.set(p, at); at += p.length }
  const x = new Int16Array(all.buffer)
  let turns = 0
  const from = 20000, to = 20000 + 44100
  for (let i = from + 1; i < to; i++) if (x[2 * i] >= 0 && x[2 * i - 2] < 0) turns++
  return { samples: x.length / 2, hz: turns, apart: x.reduce((m, v, i) => (i % 2 ? m : Math.max(m, Math.abs(v - x[i + 1]))), 0) }
})

test('from an empty page to music, and back @phone', async ({ page }) => {
  const errors = await open(page, { speed: 4, found: [PHONES, { addr: 'AA:BB:CC:00:00:02', name: 'A phone', audio: false }] })
  await expect(page.getByRole('button', { name: 'Play' })).toBeHidden()
  await page.getByRole('button', { name: 'Select board' }).click()
  await expect(page.locator('#board')).toContainText('ESP32-C3')
  await page.getByRole('button', { name: 'Search', exact: true }).click()
  await expect(page.locator('#found li')).toHaveCount(1)
  await page.locator('#found').getByRole('button', { name: 'Connect' }).click()
  await expect(page.locator('#phones-name')).toHaveText('Test Phones')
  await page.locator('#files').setInputFiles([file('tone.mp3'), file('tone.flac')])
  await expect(page.locator('#tracks li')).toHaveText([/The Sines: Four Forty.*0:06/, /Eight Eighty.*0:05/])
  await expect(page.locator('#cover')).toHaveCSS('background-image', /blob:/)
  const start = Date.now()
  await page.getByRole('button', { name: 'Play', exact: true }).click()
  await page.waitForFunction(() => sim.playing)
  expect(Date.now() - start).toBeLessThan(3500)
  await expect(page.locator('#title')).toHaveText('Eight Eighty')
  await expect(page.locator('#quality')).toHaveText(/229 kbit\/s/)
  await expect(page.getByRole('button', { name: 'Play', exact: true })).toBeVisible() // the end
  const got = await heard(page)
  expect(got.hz).toBe(440)
  expect(got.apart).toBeLessThan(5) // left and right are the same, but Firefox adds its own dither to each when it decodes MP3
  expect(Math.abs(got.samples - 11 * 44100)).toBeLessThan(4000)
  expect(await page.evaluate(() => sim.overrun)).toBe(0)
  expect(await page.evaluate(() => sim.tracks.map(t => t.title))).toEqual(['Four Forty', 'Eight Eighty'])
  expect(await page.evaluate(() => document.documentElement.scrollWidth <= innerWidth)).toBe(true)
  await page.getByRole('button', { name: 'Disconnect board' }).click()
  await expect(page.getByRole('button', { name: 'Select board' })).toBeVisible()
  expect(errors).toEqual([])
})

test('a known board and known headphones come back by themselves', async ({ page }) => {
  await open(page, { bonds: [PHONES] }, true)
  await expect(page.locator('#phones-name')).toHaveText('Test Phones')
})

test('the page is opened while the board is still connecting', async ({ page }) => {
  await open(page, { bonds: [PHONES] })
  await page.evaluate(() => sim.already('connecting'))
  await page.getByRole('button', { name: 'Select board' }).click()
  await expect(page.locator('#phones-text')).toHaveText('Connecting to your headphones')
  await page.evaluate(() => sim.already('idle'))
  await expect(page.getByRole('button', { name: 'Search', exact: true })).toBeVisible()
  await page.locator('#files').setInputFiles([file('tone.mp3'), file('tone.flac')])
  await page.locator('#tracks .pick').nth(1).click()
  await expect(page.locator('#title')).toHaveText('Eight Eighty')
  await expect(page.locator('#play')).not.toHaveClass(/playing/)
})

test('the buttons on the headphones, volume, seek and the space bar', async ({ page }) => {
  await open(page, { bonds: [PHONES] }, true)
  await expect(page.locator('#phones-name')).toHaveText('Test Phones')
  await page.getByRole('button', { name: 'Try the demo tune' }).click()
  await expect(page.locator('#tracks li')).toContainText('Prelude in C')
  await page.waitForFunction(() => sim.playing) // at once, as the button says
  await page.evaluate(() => sim.say({ t: 'key', key: 'pause' }))
  await page.waitForFunction(() => !sim.playing)
  await page.evaluate(() => sim.say({ t: 'key', key: 'play' }))
  await page.waitForFunction(() => sim.playing)
  await page.evaluate(() => sim.say({ t: 'key', key: 'pause' }))
  await page.waitForFunction(() => !sim.playing)
  await page.locator('h1').click()
  await page.keyboard.press(' ')
  await page.waitForFunction(() => sim.playing)
  await page.locator('#seek').fill('20')
  await page.waitForFunction(() => sim.tracks.at(-1).position === 20000 && sim.streams.length === 2)
  await expect(page.locator('#time')).toHaveText(/0:2\d \/ 0:3\d/)
  await page.locator('#volume').fill('100')
  await page.waitForFunction(() => sim.volume === 100)
  await page.evaluate(() => sim.say({ t: 'volume', volume: 30 }))
  await expect(page.locator('#volume')).toHaveValue('30')
})

test('a board without the player', async ({ page }) => {
  await open(page, { answers: false })
  await page.getByRole('button', { name: 'Select board' }).click()
  await expect(page.getByRole('button', { name: 'Install player' })).toBeVisible({ timeout: 8000 })
  expect(await page.evaluate(() => sim.port.readable)).toBe(null)
})

test('a port that Python has left in a bad state', async ({ page }) => {
  await page.addInitScript(() => Object.defineProperty(navigator, 'platform', { value: 'Linux x86_64' }))
  await open(page, { dies: true })
  await page.getByRole('button', { name: 'Select board' }).click()
  await expect(page.locator('#board-error')).toContainText('stty -F /dev/ttyACM0 min 1')
  await expect(page.getByRole('button', { name: 'Select board' })).toBeVisible()
})

test('what goes wrong is said', async ({ page }) => {
  await open(page, { found: [PHONES], connectError: 'ESP_ERR_NOT_ALLOWED' })
  await page.getByRole('button', { name: 'Select board' }).click()
  await page.getByRole('button', { name: 'Search', exact: true }).click()
  await page.locator('#found').getByRole('button', { name: 'Connect' }).click()
  await expect(page.locator('#phones-error')).toContainText('busy with another phone')
  await page.locator('#files').setInputFiles({ name: 'notes.mp3', mimeType: 'audio/mpeg', buffer: Buffer.from('no music in here') })
  await expect(page.locator('#tracks li')).toContainText('notes: not a music file')
  await page.evaluate(() => sim.unplug())
  await expect(page.locator('#board-error')).toHaveText('The board was unplugged.')
  await expect(page.getByRole('button', { name: 'Select board' })).toBeVisible()
})

test('names from other devices stay text', async ({ page }) => {
  await open(page, { found: [{ addr: 'AA:BB:CC:00:00:03', name: '<img src=x onerror=alert(1)>' }] })
  await page.getByRole('button', { name: 'Select board' }).click()
  await page.getByRole('button', { name: 'Search', exact: true }).click()
  await expect(page.locator('#found li span')).toHaveText('<img src=x onerror=alert(1)>')
  await expect(page.locator('#found img')).toHaveCount(0)
})

test('a browser without serial ports', async ({ page }) => {
  await page.addInitScript(() => Object.defineProperty(navigator, 'serial', { value: undefined }))
  await page.goto('/')
  await expect(page.locator('#unsupported')).toBeVisible()
  await expect(page.getByRole('button', { name: 'Select board' })).toBeDisabled()
})

test('the firmware for all three chips is there', async ({ page, request }) => {
  await page.goto('/')
  const m = await (await request.get('/firmware/manifest.json')).json()
  expect(m.builds.map(b => b.chipFamily).sort()).toEqual(['ESP32-C3', 'ESP32-C6', 'ESP32-S3'])
  for (const p of m.builds.flatMap(b => b.parts)) expect((await (await request.get('/firmware/' + p.path)).body()).length).toBe(p.size)
})
