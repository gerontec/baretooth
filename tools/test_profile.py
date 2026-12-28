#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
# Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md
"""Test of profile.py with a made-up program and log: python3 tools/test_profile.py"""
import json, os, subprocess, sys, tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
NM = '''42000000 00000010 T app_main
42000100 00000020 t e0_run
42000200 00000010 T prvIdleTask
42000300 00000010 T memcpy
'''
# addr2line -i: the innermost function first, then the one it is in line in
LINES = {0x42000004: [('app_main', '/x/main/main.c:3')], 0x42000104: [('e0_next1', '/x/br_ll/br_crypto.c:9'), ('e0_run', '/x/br_ll/br_crypto.c:40')],
         0x42000110: [('e0_run', '/x/br_ll/br_crypto.c:41')], 0x42000204: [('prvIdleTask', '/idf/freertos/tasks.c:1')],
         0x42000304: [('memcpy', '/libc/memcpy.c:1')]}


def log(e0, idle):
    s = ['ff,42000110,0'] + ['1,42000104,42000008'] * (e0 - 1) + ['0,42000204,0'] * idle + ['2,42000304,42000008'] * 5
    out = [f'I (1) other: text\r', f'\x1b[0mPROF window 1 of 1: {len(s)} samples in 1000 ms, {(e0 + 5) * 160000000 // len(s)} cycles at 160 MHz',
           'PROF task 0 IDLE', 'PROF task 1 radio', 'PROF task 2 main']
    return '\n'.join(out + [f'PS {i:x} ' + ' '.join(s[i:i + 6]) for i in range(0, len(s), 6)] + ['PROF end 1']) + '\n'


with tempfile.TemporaryDirectory() as d:
    def put(name, text):
        with open(os.path.join(d, name), 'w') as f: f.write(text)
        return os.path.join(d, name)
    os.chmod(put('riscv32-esp-elf-nm', f'#!/bin/sh\ncat <<E\n{NM}E\n'), 0o755)
    os.chmod(put('riscv32-esp-elf-addr2line', f'#!{sys.executable}\nimport sys\nL = {LINES!r}\nfor l in sys.stdin:\n'
                 '    a = int(l, 16); print(f"0x{a:08x}")\n    for f, w in L[a]: print(f); print(w)\n'), 0o755)
    env = {**os.environ, 'PATH': d + ':' + os.environ['PATH'], 'ESP_ROM_ELF_DIR': d}
    elf = put('app.elf', 'esp32c6')
    def run(*a):
        return subprocess.run([sys.executable, '-B', HERE + '/profile.py', elf, *a], capture_output=True, text=True, check=True, env=env).stdout
    old = run(put('old.txt', log(45, 50)), '--json', d + '/old.json', '--callers', 'memcpy', '--lines', 'e0_run')
    for want in ('100 samples of 100', 'busy 50.0 % by the samples, 50.0 % by the cycle counter', '45.00 %  encryption', '50.00 %  idle',
                 '44.00 %  radio', '1.00 %  interrupt', '5.00 %  app_main <- main', '44.00 %  br_crypto.c:9', '44.00 %  e0_next1'):
        assert want in old, f'"{want}" is missing in\n{old}'
    with open(d + '/old.json') as f: assert json.load(f)['functions']['e0_run  [radio]'] == 44.0
    new = run(put('new.txt', log(5, 90)), '--compare', d + '/old.json')
    assert '-40.00' in new and 'busy 50.0 -> 10.0 %' in new, new
    assert 'memcpy  [' not in new.split('Since')[1], 'a change that is none\n' + new
print('profile.py: ok')
