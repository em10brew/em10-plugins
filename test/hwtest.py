#!/usr/bin/env python3
"""The plugins that work in the image processor (HWCOL, HWKEY, FLAT), in
em10emu: the loader's hook on the color stage, run on a register image in
RAM, and what each plugin leaves there against the same code on the host.

  python3 hwtest.py

em10emu has no image processor, so the firmware never gets to that hook by
itself; the loader's self-test command 4 calls it. This checks the plugin's
code as the camera runs it, not what the registers do to a picture. SYSDUMP's
stages run too, through the picture hook, and have to write whole files."""
import struct, subprocess, sys
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import emurun
from emurun import HOMEBREW, OUT, ROOT, folder, symbols, timeline

HERE = Path(__file__).resolve().parent
JOB = 0xBE8DA000                    # {.., input at +4, .., registers at +0x10}
INPUT, REGS = JOB + 0x100, JOB + 0x800
TABLE = 0x7DF0E235                  # the firmware's identity curves, which it picks for an input of zeros
STOCK = [0x00011102] + [i * 0x01010101 & 0xffffffff for i in range(1, 0x29)] + [0x800000] * 34 + [
    0x0000ffff, 0xffff0000, 0x0000ffff, 0x12345678, 0]          # junk in the key, mode 0, as a fresh one

CASES = [  # plugin, settings by option, property 0x2A5
    ('hwcol', {'Color': 'Off'}, 0),
    ('hwcol', {'Color': 'Red'}, 0),
    ('hwcol', {'Color': 'Blue', 'Range': 'Wide', 'Vivid': 'On'}, 0),
    ('hwcol', {'Color': 'Off', 'Range': 'Narrow'}, 0x12),       # Splash Yellow
    ('hwkey', {'HwTest': '5'}, 0),
    ('hwkey', {'HwTest': '15'}, 0),
    ('flat', {'FlatCol': 'Menu'}, 0x19),
    ('flat', {'FlatCol': '-25%'}, 0x19),
    ('flat', {'FlatCol': '-50%'}, 0x19),
    ('flat', {'FlatCol': '-50%'}, 0),                           # not in Flat: hands off
]
OPTIONS = {
    'hwcol': {'Color': 'Off Red Orange Yellow Green Cyan Blue Purple Magenta'.split(),
              'Range': 'Narrow Normal Wide'.split(), 'Vivid': 'Off On'.split()},
    'hwkey': {'HwTest': ['Off'] + [str(i) for i in range(1, 16)]},
    'flat': {'FlatCol': ['Menu', '-25%', '-50%']},
}
DEFAULT = {'Range': 'Normal'}


def curves():
    """the table (x[16], y[16], slope[17], a pad byte, twice) as register words"""
    code = (emurun.firmware()[0] / '00.main-code-01.bin').read_bytes()
    t, out = code[TABLE - 0x7D991020:][:100], []
    for h in (0, 50):
        x, y, slope = t[h:h + 16], t[h + 16:h + 32], t[h + 32:h + 49]
        out += [slope[0] << 16] + [x[k] | y[k] << 8 | slope[k + 1] << 16 for k in range(16)]
    return out


def hw(i):
    name, chosen, extra = CASES[i]
    opts = OPTIONS[name]
    now = {k: chosen.get(k, DEFAULT.get(k, opts[k][0])) for k in opts}
    tag = f'hw-{i}'
    regs = struct.pack('<80I', *STOCK)
    (OUT / f'{tag}.in').write_bytes(regs + struct.pack('<34I', *curves()))
    exe = OUT / f'{tag}.ref'
    subprocess.run(['cc', '-O2', '-w', '-o', exe, HERE / 'hwref.c', *(ROOT / 'plugins' / name).glob('*.c')], check=True)
    subprocess.run([exe, OUT / f'{tag}.in', OUT / f'{tag}.out', str(extra)] + [str(opts[k].index(now[k])) for k in opts], check=True)
    want = struct.unpack('<80I', (OUT / f'{tag}.out').read_bytes())

    blob = bytearray(0x800)
    struct.pack_into('<I', blob, 4, INPUT)
    struct.pack_into('<I', blob, 0x10, REGS)
    (OUT / f'{tag}.job').write_bytes(bytes(blob) + regs)
    sym = symbols()
    keys = timeline(HOMEBREW + ['m', (1, 'm')])
    c, log = emurun.run(tag, keys, folder(tag, [name.upper()], [f'{name.upper()}=On'] + [f'{name.upper()} {k}={v}' for k, v in now.items()]),
                        load=f'{OUT / f"{tag}.job"}@{JOB:08x}',
                        pokes=[(20, sym['_picture_extra'], extra), (20, sym['_selftest_arg'], JOB), (20, sym['_selftest_cmd'], 4)])
    got = struct.unpack('<80I', c.read(REGS, 320))
    ran = c.u32(sym['_selftest_cmds']) == 1 and c.u32(sym['_nplugins']) == 1
    diff = [f'{k:#x}: {g:08x}, host {w:08x}' for k, (g, w) in enumerate(zip(got, want)) if g != w]
    ok = ran and not diff and 'misaligned' not in log
    touched = sum(a != b for a, b in zip(want, STOCK))
    return ok, (f'{"ok  " if ok else "FAIL"} {name} {now}' + (f' 0x2A5={extra:#x}' if extra else '')
                + f': {touched} registers changed' + ('' if ran else ', did not run') + ''.join('\n     ' + d for d in diff[:8]))


DUMPS = {'Info': ('SD_INFO.TXT', None), 'Boot': ('SD_BOOT.BIN', 0x300000), 'Rom': ('SD_ROM.BIN', 0x10010)}


def dump(stage):
    tag = f'hw-dump-{stage}'
    (OUT / f'{tag}.yuv').write_bytes(bytes(64 * 48 * 2))
    sym = symbols()
    sd = folder(tag, ['SYSDUMP'], ['SYSDUMP=On', f'SYSDUMP SysDump={stage}'])
    c, log = emurun.run(tag, timeline(HOMEBREW + ['m', (1, 'm')]), sd, load=f'{OUT / f"{tag}.yuv"}@{JOB:08x}', end=45,
                        pokes=[(0.05, sym['_selftest_w'], 64), (0.05, sym['_selftest_h'], 48), (0.05, sym['_selftest_addr'], JOB)])
    name, size = DUMPS[stage]
    f = sd / 'PLUGINS' / name
    text = (sd / 'PLUGINS/PLUGINS.LOG').read_text(errors='replace')
    ok = f.exists() and (size is None or f.stat().st_size == size) and f'sysdump: {stage.lower()} done' in text
    return ok, f'{"ok  " if ok else "FAIL"} sysdump {stage}: {name} {f.stat().st_size if f.exists() else "missing"}'


if __name__ == '__main__':
    OUT.mkdir(exist_ok=True)
    with ThreadPoolExecutor(8) as pool:
        res = list(pool.map(lambda j: j[0](j[1]), [(hw, i) for i in range(len(CASES))] + [(dump, s) for s in DUMPS]))
    print('\n'.join(t for _, t in res))
    sys.exit(0 if all(ok for ok, _ in res) else 1)
