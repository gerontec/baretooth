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

// licenses.txt: ours, and those of every package that ends up in the page
function licences() {
  const part = dir => {
    const p = JSON.parse(readFileSync(join(dir, 'package.json')))
    const files = readdirSync(dir).filter(f => /^(licen[cs]e|copying|notice)/i.test(f))
    const text = files.map(f => readFileSync(join(dir, f), 'utf8').trim()).join('\n\n')
    if (!text) throw new Error(`${p.name}: no licence text`)
    return `${p.name} ${p.version} (${p.license})\n\n${text}\n`
  }
  return {
    name: 'licences',
    generateBundle(_, bundle) {
      const dirs = new Set([realpathSync(join(root, 'node_modules/@fontsource/m-plus-rounded-1c'))]) // CSS is not in the list below
      for (const id of Object.values(bundle).flatMap(c => c.moduleIds ?? [])) {
        const m = /^\0?(.*node_modules\/(?:@[^/]+\/)?[^/]+)\//.exec(id)
        if (m) dirs.add(m[1])
      }
      const own = ['ADDITIONAL-PERMISSION.md', 'NOTICE', 'LICENSE'].map(f => readFileSync(join(root, '..', f), 'utf8').trim())
      const rule = '\n\n' + '='.repeat(100) + '\n\n'
      this.emitFile({ type: 'asset', fileName: 'licenses.txt', source: ['BareTooth\n\n' + own.join('\n\n'), ...[...dirs].sort().map(part)].join(rule) })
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
    return html.replace('./icon.svg', icon).replace('./licenses.txt', `${REPO}/blob/main/NOTICE`)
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
    plugins: single ? [inline, viteSingleFile()] : [licences(), ...(command === 'build' ? [policy] : [])],
  }
})
