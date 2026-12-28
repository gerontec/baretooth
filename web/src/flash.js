// SPDX-License-Identifier: AGPL-3.0-or-later
// Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md
// puts the player's firmware on a board
const VENDOR = 0x303a
export const CHIPS = ['ESP32-C3', 'ESP32-S3', 'ESP32-C6']
const sleep = ms => new Promise(r => setTimeout(r, ms))

// what there is to install: { version, builds: [{ chipFamily, parts: [{ path, offset }] }] }, as ESP Web Tools has it
export async function firmware(base = new URL('firmware/', document.baseURI)) {
  const inline = document.getElementById('firmware')
  if (inline) {
    const all = JSON.parse(inline.textContent)
    return { ...all.manifest, get: async path => Uint8Array.from(atob(all.files[path]), c => c.charCodeAt(0)) }
  }
  const manifest = await get(new URL('manifest.json', base)).then(r => r.json())
  return { ...manifest, get: path => get(new URL(path, base)).then(async r => new Uint8Array(await r.arrayBuffer())) }
}

async function get(url) {
  const r = await fetch(url)
  if (!r.ok) throw new Error(`${url.pathname}: ${r.status}`)
  return r
}

export class WrongChip extends Error {}

// on: { chip(name), progress(0..1), log(line) }. The port is closed when this returns
export async function install(port, fw, on) {
  const { ESPLoader, Transport } = await import('esptool-js')
  const transport = new Transport(port)
  const line = s => on.log?.(String(s))
  const loader = new ESPLoader({ transport, baudrate: 921600, terminal: { clean() {}, writeLine: line, write: line } })
  try {
    await loader.main(port.getInfo().usbVendorId === VENDOR ? 'usb_reset' : 'default_reset')
    const chip = loader.chip.CHIP_NAME
    on.chip?.(chip)
    const build = fw.builds.find(b => b.chipFamily === chip)
    if (!build) throw new WrongChip(chip)
    const files = await Promise.all(build.parts.map(async p => ({ data: await fw.get(p.path), address: p.offset })))
    const all = files.reduce((n, f) => n + f.data.length, 0)
    await loader.writeFlash({
      fileArray: files, flashMode: 'keep', flashFreq: 'keep', flashSize: 'keep', eraseAll: false, compress: true,
      reportProgress: (i, done, total) => {
        const before = files.slice(0, i).reduce((n, f) => n + f.data.length, 0)
        on.progress?.((before + files[i].data.length * (total ? done / total : 1)) / all)
      },
    })
    if (chip === 'ESP32-C6') {
      // entered over USB, its loader would start itself again: clear "download" and restart (LP_AON_SYS_CFG_REG). The
      // answer to this gets lost in the restart
      await Promise.race([loader.writeReg(0x600b1034, 0x80000000, 0xc0000000).catch(() => {}), sleep(500)])
    } else {
      // an earlier program may have told the S3 to stay in its loader (RTC_CNTL_OPTION1_REG)
      if (chip === 'ESP32-S3') await loader.writeReg(0x6000812c, 0, 1).catch(() => {})
      await loader.after('hard_reset')
    }
    return chip
  } finally {
    await transport.disconnect().catch(() => {})
  }
}

// the port of the same board after its restart: the same object, or a new one when it left the USB for a moment
export async function portAgain(port, tryOpen, ms = 12000) {
  const { usbVendorId, usbProductId } = port.getInfo()
  const until = Date.now() + ms
  let last
  while (Date.now() < until) {
    const all = await navigator.serial.getPorts()
    const same = all.filter(p => p.getInfo().usbVendorId === usbVendorId && p.getInfo().usbProductId === usbProductId)
    for (const p of new Set([port, ...same])) {
      try {
        return await tryOpen(p)
      } catch (e) {
        last = e
      }
    }
    await sleep(500)
  }
  throw last
}
