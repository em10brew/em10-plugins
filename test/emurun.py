"""Boot a build in em10emu with a card, press keys, read back what happened.
Shared by loadtest.py, hooktest.py and selftest.py.

The build is the newest patched/OLY_E_113_1400_adabitN.BIN, or EM10_BIN. The
emulator takes its code from the unpacked blocks and not from the BIN, so both
have to be the same build: patched/adabitN.dissected-src/fw.dissected from
tools/loaderbuild.sh when there is one, else patched/OLY_E_113_1400.dissected,
or EM10_DIS."""
import os, shutil, subprocess, sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
BUILD = ROOT / 'plugins/build'
OUT = Path(__file__).resolve().parent / 'out'
sys.path.insert(0, str(ROOT / 'emu'))
from core import Core  # noqa: E402

HOMEBREW = 'm d d d d r d d d d d d o'.split()   # MENU > Setup > Homebrew


def firmware():
    fw = os.environ.get('EM10_BIN') or max((ROOT / 'patched').glob('OLY_E_113_1400_adabit[0-9]*.BIN'),
                                           key=lambda p: int(p.stem.rsplit('adabit', 1)[1]))
    dis = os.environ.get('EM10_DIS')
    if not dis:
        dis = ROOT / f'patched/{Path(fw).stem.rsplit("_", 1)[1]}.dissected-src/fw.dissected'
        if not dis.is_dir():
            dis = ROOT / 'patched/OLY_E_113_1400.dissected'
    text = (BUILD / 'loader.text').read_bytes()
    code = (Path(dis) / '00.main-code-01.bin').read_bytes()
    at = 0x7DCA0000 - 0x7D991020
    if code[at:at + len(text)] != text:
        sys.exit(f'{dis} does not have the loader in {BUILD} in it: run tools/loaderbuild.sh, or set EM10_DIS')
    return Path(dis), Path(fw)


def symbols():
    return {l.split()[2]: int(l.split()[0], 16) for l in (BUILD / 'loader.sym').read_text().splitlines()}


def timeline(keys, start=10.5, step=1.0):
    """a list of keys, some of them (seconds to wait, key), as (time, key)"""
    t, out = start, []
    for k in keys:
        if isinstance(k, tuple):
            t += k[0]
            k = k[1]
        out.append((t, k))
        t += step
    return out


def run(name, keys, sd=None, img=None, pokes=(), load=None, end=None, env=None, script=()):
    """keys: [(time, key)]; sd: a folder as the card, or img: a card image;
    pokes: [(time, address, value)], 16 at most; script: more console script
    lines, such as the shutter's. Returns (Core, log text)."""
    dis, fw = firmware()
    OUT.mkdir(exist_ok=True)
    typed = OUT / f'{name}.txt'
    lines = [*script, '10 :', *(f'{t:.1f} app key {k}' for t, k in keys)]
    typed.write_text(''.join(f'{l}\n' for l in sorted(lines, key=lambda l: float(l.split()[0]))))
    e = dict(os.environ, EMU_MISALIGN='stop', **(env or {}))
    if sd:
        e['EMU_SD'] = str(sd)
    if img:
        e['EMU_SDIMG'] = str(img)
    if pokes:
        assert len(pokes) <= 16
        e['EMU_POKE'] = ','.join(f'{a:08x}={v & 0xffffffff:x}@{t}' for t, a, v in pokes)
    if load:
        e['EMU_LOAD'] = load
    core = OUT / f'{name}.core'
    # the chip image is written to, so runs at the same time need their own
    nand = OUT / f'{name}.nand'
    subprocess.run(['cp', '--reflink=auto', str(ROOT / 'emu-state/nand.img'), str(nand)], check=True)
    end = end or (max((t for t, _ in keys), default=10.5) + 3)
    r = subprocess.run([ROOT / 'emu/em10emu', '-s', f'{end:.1f}', '-i', typed, '-m', core, '-N', nand, dis, fw],
                       env=e, capture_output=True, text=True, errors='replace')
    nand.unlink()
    (OUT / f'{name}.log').write_text(r.stdout + r.stderr)
    subprocess.run([sys.executable, ROOT / 'emu/shot.py', core, OUT / f'{name}.png'], check=True, capture_output=True)
    return Core(core), r.stdout + r.stderr


def folder(name, files, settings=None):
    """an empty card folder with these files in PLUGINS"""
    sd = OUT / f'{name}-sd'
    shutil.rmtree(sd, ignore_errors=True)
    (sd / 'PLUGINS').mkdir(parents=True)
    for f in files:
        shutil.copy(f if isinstance(f, Path) else BUILD / f'{f}.EMP', sd / 'PLUGINS')
    if settings:
        (sd / 'PLUGINS/SETTINGS.TXT').write_text(''.join(f'{s}\r\n' for s in settings))
    return sd
