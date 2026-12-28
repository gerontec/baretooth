// SPDX-License-Identifier: AGPL-3.0-or-later
// Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md
// firmware.js <build folder>...: takes the player's firmware from its build folders (one for each chip) into
// public/firmware, with the manifest that the page and ESP Web Tools read
import { createHash } from 'node:crypto'
import { copyFileSync, mkdirSync, readFileSync, rmSync, writeFileSync } from 'node:fs'
import { basename, join } from 'node:path'

const FAMILY = { esp32c3: 'ESP32-C3', esp32s3: 'ESP32-S3', esp32c6: 'ESP32-C6' }
const out = join(import.meta.dirname, '../public/firmware')
const dirs = process.argv.slice(2)
if (!dirs.length) {
  console.error('usage: firmware.js <build folder>...')
  process.exit(1)
}
rmSync(out, { recursive: true, force: true })
let version = ''
const builds = dirs.map(dir => {
  const args = JSON.parse(readFileSync(join(dir, 'flasher_args.json')))
  const v = JSON.parse(readFileSync(join(dir, 'project_description.json'))).project_version
  const chip = args.extra_esptool_args.chip
  if (!FAMILY[chip]) throw new Error(`${dir}: ${chip}?`)
  if (version && v !== version) throw new Error(`${dir} is version ${v}, the others are ${version}`)
  version = v
  mkdirSync(join(out, chip), { recursive: true })
  const parts = Object.entries(args.flash_files).map(([at, file]) => {
    const data = readFileSync(join(dir, file))
    copyFileSync(join(dir, file), join(out, chip, basename(file)))
    return { path: `${chip}/${basename(file)}`, offset: parseInt(at, 16), size: data.length, sha256: createHash('sha256').update(data).digest('hex') }
  }).sort((a, b) => a.offset - b.offset)
  return { chipFamily: FAMILY[chip], parts }
})
copyFileSync(join(dirs[0], 'licenses.txt'), join(out, 'licenses.txt')) // the same for all chips
writeFileSync(join(out, 'manifest.json'), JSON.stringify({ name: 'BareTooth player', version, new_install_prompt_erase: false, builds }, null, 2) + '\n')
console.log(`BareTooth player ${version}: ${builds.map(b => b.chipFamily).join(', ')}`)
