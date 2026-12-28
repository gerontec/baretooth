// SPDX-License-Identifier: AGPL-3.0-or-later
// Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md
import { execFileSync } from 'node:child_process'
import { existsSync, readFileSync, readdirSync, realpathSync } from 'node:fs'
import { join } from 'node:path'
import { defineConfig } from 'vite'
import { viteSingleFile } from 'vite-plugin-singlefile'

const REPO = 'https://github.com/pcider/baretooth'
const root = import.meta.dirname

function commit() {
  if (process.env.GITHUB_SHA) return process.env.GITHUB_SHA
  try {
    return execFileSync('git', ['rev-parse', 'HEAD'], { cwd: root, encoding: 'utf8' }).trim()
  } catch {
    return ''
  }
}

// licenses.txt: ours, and those of all that ends up in the page and in the firmware. One file: inside the page
function licences(single) {
  const RULE = '\n\n' + '='.repeat(100) + '\n\n'
  const read = f => readFileSync(join(root, '..', f), 'utf8').trim()
  const part = dir => {
    const p = JSON.parse(readFileSync(join(dir, 'package.json')))
    const files = readdirSync(dir).filter(f => /^(licen[cs]e|copying|notice)/i.test(f))
    const text = files.map(f => readFileSync(join(dir, f), 'utf8').trim()).join('\n\n')
    if (!text) throw new Error(`${p.name}: no licence text`)
    return `${p.name} ${p.version} (${p.license})\n\n${text}`
  }
  return {
    name: 'licences',
    enforce: 'post',
    generateBundle(_, bundle) {
      const dirs = new Set([realpathSync(join(root, 'node_modules/@fontsource/m-plus-rounded-1c'))]) // CSS is not in the list below
      for (const id of Object.values(bundle).flatMap(c => c.moduleIds ?? [])) {
        const m = /^\0?(.*node_modules\/(?:@[^/]+\/)?[^/]+)\//.exec(id)
        if (m) dirs.add(m[1])
      }
      const lib = 'components/softbr_a2dp/third_party/'
      const texts = ['BareTooth\n\n' + ['ADDITIONAL-PERMISSION.md', 'NOTICE', 'LICENSE'].map(read).join('\n\n')]
      texts.push('Soft-BR\n\n' + read(lib + 'softbr/NOTICE') + '\n\n' + read(lib + 'softbr/LICENSE'), 'SBC decoder\n\n' + read(lib + 'oi_sbc/LICENSE'))
      if (existsSync(join(root, 'public/firmware/licenses.txt'))) texts.push(read('web/public/firmware/licenses.txt'))
      const source = [...texts, ...[...dirs].sort().map(part)].join(RULE)
      if (single) bundle['index.html'].source = bundle['index.html'].source.replace('</body>', () => `<script type="text/plain" id="licences">${source.replaceAll('</script', '<\\/script')}</script>\n</body>`)
      else this.emitFile({ type: 'asset', fileName: 'licenses.txt', source })
    },
  }
}

// the page talks to the board and to its own files, to nothing else: the browser holds it to that
const policy = {
  name: 'policy',
  transformIndexHtml: () => [{
    tag: 'meta', injectTo: 'head-prepend',
    attrs: { 'http-equiv': 'Content-Security-Policy', content: "default-src 'none'; script-src 'self'; style-src 'self' 'unsafe-inline'; font-src 'self' data:; img-src 'self' blob: data:; connect-src 'self'; base-uri 'none'; form-action 'none'" },
  }],
}

// one file with all in it, the firmware too: works from a disk, without a server
const inline = {
  name: 'firmware-inline',
  transformIndexHtml(html) {
    const dir = join(root, 'public/firmware')
    const manifest = JSON.parse(readFileSync(join(dir, 'manifest.json')))
    const files = Object.fromEntries(manifest.builds.flatMap(b => b.parts).map(p => [p.path, readFileSync(join(dir, p.path)).toString('base64')]))
    const icon = `data:image/svg+xml;base64,${readFileSync(join(root, 'public/icon.svg')).toString('base64')}`
    return html.replace('./icon.svg', icon)
      .replace('</body>', () => `<script type="application/json" id="firmware">${JSON.stringify({ manifest, files })}</script>\n</body>`)
  },
}

export default defineConfig(({ command, mode }) => {
  const single = mode === 'single'
  const sha = commit()
  if (single && !existsSync(join(root, 'public/firmware/manifest.json'))) throw new Error('first: pnpm run firmware')
  return {
    base: './',
    define: { __SOURCE__: JSON.stringify(sha ? `${REPO}/tree/${sha}` : REPO) },
    build: { outDir: single ? 'dist-single' : 'dist', target: 'es2022', assetsInlineLimit: single ? 1e8 : 0, copyPublicDir: !single, chunkSizeWarningLimit: 1500 },
    plugins: single ? [inline, licences(true), viteSingleFile()] : [licences(false), ...(command === 'build' ? [policy] : [])],
  }
})
