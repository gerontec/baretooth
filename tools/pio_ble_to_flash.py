# SPDX-License-Identifier: AGPL-3.0-or-later
# Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md
# PlatformIO, ESP32-C3 and S3: moves the controller's code for BLE connections, advertising and scans, which Soft-BR never
# runs, from IRAM to flash, as port/rwbt/linker.lf does in ESP-IDF builds. IRAM is heap on these chips: 16 KB and more.
# Not for firmware that also uses BLE and needs it as fast as before.
# use: extra_scripts = post:<path of this library>/tools/pio_ble_to_flash.py
import re
from pathlib import Path

ARCHIVE = '*libbtdm_app.a:'
OBJECTS = ('lld_con', 'lld_adv', 'lld_scan', 'lld_per_adv', 'lld_sync', 'lld_test', 'llm_scan', 'llc_con_upd')
IRAM = re.compile(r'^(\s*)\*\(\.iram1 \.iram1\.\*\)[ \t]*$', re.M)
# the first rule for program code in flash, inside the output section .flash.text
FLASH = re.compile(r'^(\s*\.flash\.text\s*:\s*\{.*?^)(\s*)(\*\()', re.M | re.S)


def moved(script):
    """The linker script with the objects' .iram1 sections in flash."""
    files = ' '.join(f'{ARCHIVE}{o}.*' for o in OBJECTS)
    script, n = IRAM.subn(lambda m: f'{m[1]}*(EXCLUDE_FILE({files}) .iram1 EXCLUDE_FILE({files}) .iram1.*)', script)
    if n != 1:
        raise RuntimeError(f'pio_ble_to_flash: the IRAM rule was found {n} times in the linker script, expected once')
    rules = ''.join(f'    {ARCHIVE}{o}.*(.iram1 .iram1.*)\n' for o in OBJECTS)
    script, n = FLASH.subn(lambda m: f'{m[1]}{rules}{m[2]}{m[3]}', script, count=1)
    if n != 1:
        raise RuntimeError('pio_ble_to_flash: no flash text section in the linker script')
    return script


def apply(env):
    mcu = env.BoardConfig().get('build.mcu')
    if mcu not in ('esp32c3', 'esp32s3') or env.get('ARDUINO_LIB_COMPILE_FLAG') == 'Build':
        return
    flags = list(env.get('LINKFLAGS', []))
    if 'sections.ld' not in flags:
        raise RuntimeError('pio_ble_to_flash: the build does not link with sections.ld')
    folders = [Path(env.subst(str(p))) for p in env.get('LIBPATH', [])]
    source = next((p / 'sections.ld' for p in folders if (p / 'sections.ld').is_file()), None)
    if source is None:
        raise RuntimeError('pio_ble_to_flash: sections.ld is in none of the library folders')
    target = Path(env.subst('$BUILD_DIR')) / 'softbr_sections.ld'
    target.parent.mkdir(parents=True, exist_ok=True)
    text = moved(source.read_text())
    if not target.is_file() or target.read_text() != text:
        target.write_text(text)
    env.Replace(LINKFLAGS=[str(target) if f == 'sections.ld' else f for f in flags])


try:
    Import('env')  # noqa: F821
except NameError:
    pass
else:
    apply(env)  # noqa: F821
