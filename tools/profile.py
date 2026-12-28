#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
# Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md
"""Where the processor's time goes: reads what a build with CONFIG_SOFTBR_PROFILER=y prints ("PROF", "PS" lines) and
shows shares of the time by part, by task and by function, with the functions the compiler has put in line.

    tools/profile.py build/app.elf log.txt [--top 40] [--callers memcpy] [--lines e0_run] [--json now.json]
    tools/profile.py build/app.elf log.txt --compare before.json

The log is what `idf.py monitor` or any serial program has saved. Needs the chip's toolchain (IDF's export.sh). A share
of p % has an error of about sqrt(p * (100 - p) / samples): with 36,000 samples 0.05 % at 1 %, 0.26 % at 50 %. The
processor's cycle counter, which stands still while it waits, is a second measure of how busy it was; it should say 1 to
2 % more than the samples, since the profiler does not see its own interrupt."""
import argparse, bisect, collections, glob, json, os, re, subprocess, sys

IDLE = r'^(prvIdleTask|esp_vApplicationIdleHook|vApplicationIdleHook|esp_cpu_wait_for_intr|rv_utils_wait_for_intr)$'


def run(*cmd, **kw):
    return subprocess.run(cmd, capture_output=True, text=True, check=True, **kw).stdout


def symbols(elf, tool):
    out = []
    for l in run(tool + 'nm', '-C', '-n', '-S', elf).splitlines():
        m = re.match(r'([0-9a-f]+) (?:([0-9a-f]+) )?([A-Za-z]) (.+)', l)
        if m and m[3] in 'tTwW' and not m[4].startswith(('.L', '$', '_iram', '_text')):
            out.append((int(m[1], 16), int(m[2] or '0', 16), m[4]))
    return sorted(out)


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('elf'); p.add_argument('log'); p.add_argument('--top', type=int, default=40)
    p.add_argument('--callers', action='append', default=[], help='who called this function (tasks only)')
    p.add_argument('--lines', action='append', default=[], help='the source lines of this function')
    p.add_argument('--json', help='save the shares for a later --compare')
    p.add_argument('--compare', help='a file of --json: the change since then')
    a = p.parse_args()
    tool = 'riscv32-esp-elf-'
    text = open(a.log, errors='replace').read().replace('\r', '\n')
    # a window: its size, its tasks' names, then its samples
    samples, tasks, heads = [], {}, []
    for l in text.split('\n'):
        l = re.sub(r'\x1b\[[0-9;]*m', '', l).strip()
        if m := re.match(r'PROF window \d+ of \d+: (\d+) samples in (\d+) ms, (\d+) cycles(?: at (\d+) MHz)?', l):
            heads.append((int(m[1]), int(m[2]), int(m[3]) / 1000 / int(m[4] or 160))); tasks = {0xff: 'interrupt'}
        elif m := re.match(r'PROF task (\d+) (.+)', l):
            tasks[int(m[1])] = m[2]
        elif m := re.match(r'PS [0-9a-f]+((?: [0-9a-f]+,[0-9a-f]+,[0-9a-f]+)+)$', l):
            for s in m[1].split():
                w, pc, ra = (int(x, 16) for x in s.split(','))
                samples.append((tasks.get(w, f'task {w}'), pc, ra))
    if not samples:
        sys.exit('no samples in ' + a.log)
    n = len(samples)

    syms = symbols(a.elf, tool)
    chip = 'esp32c6' if b'esp32c6' in open(a.elf, 'rb').read() else 'esp32c3'
    roms = sorted(glob.glob(os.path.expanduser(os.environ.get('ESP_ROM_ELF_DIR', '')) + f'/{chip}_rev*_rom.elf'))
    rom = symbols(roms[-1], tool) if roms else []

    def find(tab, pc):
        i = bisect.bisect_right(tab, (pc, 1 << 40, '')) - 1
        if i < 0: return None
        at, size, name = tab[i]
        return name if pc < at + max(size, 4) or (size == 0 and pc - at < 0x1000) else None

    def func(pc):
        return find(syms, pc) or (rom and find(rom, pc)) or (f'ROM {pc & ~0xff:#x}' if pc < 0x40060000 else f'? {pc & ~0xff:#x}')

    pcs = sorted({pc for _, pc, _ in samples})
    # the chain of functions in line at each address, innermost first
    chain = {}
    out = run(tool + 'addr2line', '-e', a.elf, '-f', '-i', '-C', '-a', input='\n'.join(hex(x) for x in pcs)).splitlines()
    cur = None
    i = 0
    while i < len(out):
        if out[i].startswith('0x'):
            cur = int(out[i], 16); chain[cur] = []; i += 1; continue
        chain[cur].append((out[i], out[i + 1])); i += 2

    def part(pc, who):
        f = func(pc)
        if re.search(IDLE, f) or who.startswith('IDLE'): return 'idle'
        if who == 'prof': return 'the profiler'
        path = chain[pc][-1][1] if chain.get(pc) else ''
        base = os.path.basename(path.split(':')[0])
        if base.startswith(('br_crypto', 'br_aes')): return 'encryption (br_crypto, br_aes)'
        if base.startswith(('br_air', 'br_fast', 'br_bits', 'br_hop', 'br_proto')): return 'packets and hopping (br_air, br_fast, br_hop)'
        if base.startswith(('br_engine', 'br_slave', 'br_sco')): return 'link engine (br_engine, br_slave, br_sco)'
        if base.startswith('sbc_enc'): return 'SBC encoder'
        if 'oi_sbc' in path or base.startswith('sbc_dec'): return 'SBC decoder'
        if base.startswith(('br_c3', 'softbr_port', 'br_c6', 'sbr_')) or '/port/' in path: return 'radio port (br_c3_radio, br_c6_*)'
        if base.startswith('btc_'): return 'host (btc_*)'
        if '/softbr_a2dp/src/' in path: return "the library's interface, sink and voice (src/)"
        if '/examples/' in path or '/main/' in path: return 'the application'
        if pc < 0x40060000 and not path.startswith('/'): return "ROM (the controller's and C library)"
        if 'freertos' in path or 'portasm' in path or 'vectors' in path: return 'FreeRTOS and interrupt entry'
        if '/esp-idf' in path or '/idf' in path or '/components/' in path: return 'ESP-IDF'
        return "the controller's library, others"

    pct = lambda c: 100.0 * c / n
    want, ms, busy = (sum(h[i] for h in heads) for i in range(3))
    print(f'{n} samples of {want} in {len(heads)} windows ({ms / 1000:.1f} s), {chip}')
    idle = sum(part(pc, w) == 'idle' for w, pc, _ in samples)
    print(f'busy {100 - pct(idle):.1f} % by the samples, {100 * busy / ms:.1f} % by the cycle counter')
    def table(title, counter, top):
        print(f'\n{title}')
        for k, c in counter.most_common(top): print(f'{pct(c):7.2f} %  {k}')
    parts = collections.Counter(part(pc, w) for w, pc, _ in samples)
    table('By part', parts, 30)
    table('By task', collections.Counter(w for w, _, _ in samples), 30)
    funcs = collections.Counter((func(pc), 'interrupt' if w == 'interrupt' else w) for w, pc, _ in samples if part(pc, w) != 'idle')
    print('\nBy function, with the code in line in it')
    for (f, w), c in funcs.most_common(a.top): print(f'{pct(c):7.2f} %  {f[:60]:60s} {w}')
    inner = collections.Counter((chain[pc][0][0] if chain.get(pc) and chain[pc][0][0] != '??' else func(pc)) for w, pc, _ in samples if part(pc, w) != 'idle')
    table('By innermost function (code in line counted where it was written)', inner, a.top)
    for name in a.callers:
        table(f'Callers of {name}', collections.Counter(func(ra) + ' <- ' + w for w, pc, ra in samples if func(pc) == name and ra), 15)
    for name in a.lines:
        c = collections.Counter()
        for w, pc, _ in samples:
            for f, where in chain.get(pc, []):
                if f == name or func(pc) == name:
                    c[re.sub(r'.*/', '', where.split(' ')[0])] += 1; break
        table(f'Lines of {name}', c, 40)
    now = {'chip': chip, 'samples': n, 'busy': 100 * busy / ms, 'parts': {k: pct(c) for k, c in parts.items()},
           'functions': {f'{f}  [{w}]': pct(c) for (f, w), c in funcs.items()}}
    if a.compare:
        old = json.load(open(a.compare))
        noise = lambda p, q: 3 * ((p * (100 - p) / n + q * (100 - q) / old['samples']) ** 0.5) # three standard deviations
        print(f"\nSince {a.compare}: busy {old['busy']:.1f} -> {now['busy']:.1f} % by the cycle counter; changes above the noise")
        for what in 'parts', 'functions':
            d = [(now[what].get(k, 0.0), old[what].get(k, 0.0), k) for k in {**now[what], **old[what]}]
            d = [x for x in d if abs(x[0] - x[1]) > max(0.1, noise(x[0], x[1]))]
            for p, q, k in sorted(d, key=lambda x: x[0] - x[1]): print(f'{p - q:+8.2f}  {q:6.2f} -> {p:6.2f} %  {k}')
            print()
    if a.json:
        with open(a.json, 'w') as f: json.dump(now, f, indent=1)


main()
