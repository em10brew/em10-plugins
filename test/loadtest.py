#!/usr/bin/env python3
"""The loader's own work in em10emu: finding the plugins on the card, checking
them, switching them on and off, saving settings, and leaving off one that
stopped the camera.

  python3 loadtest.py [scenario...]

Runs the scenarios at the same time, prints each check and exits 1 when one
fails. out/load-*.png is the Homebrew page at the end of each run. Two of them
use a FAT card image, so the finding, reading and writing there is the
firmware's own SD driver and FAT layer (needs mtools and dosfstools).
Emulator time is not camera time: what is slow on a card does not show."""
import shutil, struct, subprocess, sys, zlib
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
from emurun import BUILD, HOMEBREW, OUT, folder, run, symbols, timeline

ALL = ['FILMSIM', 'FLAT', 'FOCUSBKT', 'HWCOL', 'HWKEY', 'KEYSTONE', 'NEGATIVE', 'PARTCOL', 'RAWEXPO', 'RAWMONO', 'SYSDUMP']
ON = ['FILMSIM', 'FLAT', 'HWCOL', 'RAWMONO']                # the others start switched off
LEAVE = ['m', 'm', (1, 'm')]                               # settings, list, then one file request
INFO = 32                                                  # struct em_info in the file


class Checks:
    def __init__(self, name):
        self.name, self.lines, self.ok = name, [], True

    def __call__(self, what, got, want):
        good = got == want
        self.ok &= good
        self.lines.append(f'  {"ok  " if good else "FAIL"} {what}' + ('' if good else f': {got!r}, expected {want!r}'))


def edit(src, dst, **f):
    """a copy of a plugin with fields of its em_info changed and the checksum right"""
    b = bytearray(Path(src).read_bytes())
    for key, v in f.items():
        at, size = {'id': (8, 12), 'name': (20, 20), 'firmware': (76, 16)}.get(key, (0, 0))
        if key == 'api':
            struct.pack_into('<I', b, 4, v)
        else:
            b[INFO + at:INFO + at + size] = v.encode().ljust(size, b'\0')
    struct.pack_into('<I', b, INFO, 0)
    struct.pack_into('<I', b, INFO, zlib.crc32(b))
    dst.write_bytes(b)
    return dst


def plog(sd):
    p = sd / 'PLUGINS/PLUGINS.LOG'
    return p.read_text(errors='replace') if p.exists() else ''


def outcome(text):
    """{file: 'loaded' or the reason} from PLUGINS.LOG"""
    out = {}
    for l in text.splitlines():
        name, _, rest = l.partition(': ')
        if name.upper().endswith('.EMP'):
            out[name] = 'loaded' if rest.startswith('loaded ') else rest
    return out


def settings(sd):
    p = sd / 'PLUGINS/SETTINGS.TXT'
    return [l for l in p.read_text(errors='replace').splitlines() if l] if p.exists() else []


def sane(ck, log):
    ck('no misaligned access', 'misaligned' in log, False)


def default(ck):
    """the files as they come, with an old LOAD.TXT still on the card"""
    sd = folder('load-default', ALL)
    (sd / 'PLUGINS/LOAD.TXT').write_text('HWKEY.EMP\r\n')
    c, log = run('load-default', timeline(HOMEBREW), sd)
    sane(ck, log)
    ck('loaded or off', outcome(plog(sd)), {f'{p}.EMP': 'loaded' if p in ON else 'switched off' for p in ALL})
    ck('all found, in name order', list(outcome(plog(sd))), [f'{p}.EMP' for p in ALL])
    ck('loaded count', c.u32(symbols()['_nplugins']), len(ON))


def everything(ck):
    """all of them on: more than the memory holds, and the page says which"""
    sd = folder('load-everything', ALL, [f'{p}=On' for p in ALL])
    c, log = run('load-everything', timeline(HOMEBREW + ['u', 'u']), sd)
    sane(ck, log)
    got = outcome(plog(sd))
    failed = [k for k, v in got.items() if v != 'loaded']
    ck('how many are left out', len(failed), 2)
    ck('for want of memory', {got[f] for f in failed}, {'not enough plugin memory left'})


def bad(ck):
    """files that must not run"""
    sd = folder('load-bad', ['HWCOL'])
    d = sd / 'PLUGINS'
    b = bytearray((BUILD / 'FLAT.EMP').read_bytes())
    b[-200] ^= 1
    (d / 'FLIPPED.EMP').write_bytes(b)
    b = (BUILD / 'FILMSIM.EMP').read_bytes()
    (d / 'SHORT.EMP').write_bytes(b[:-700])
    (d / 'STUB.EMP').write_bytes((BUILD / 'PARTCOL.EMP').read_bytes()[:1000])
    (d / 'LONG.EMP').write_bytes((BUILD / 'RAWMONO.EMP').read_bytes() + b'x' * 900)
    (d / 'EMPTY.EMP').write_bytes(b'')
    (d / 'TEXT.EMP').write_text('hello\n')
    edit(BUILD / 'FLAT.EMP', d / 'OTHERFW.EMP', id='OTHERFW', firmware='E-M10 1.3')
    edit(BUILD / 'FLAT.EMP', d / 'NEWAPI.EMP', id='NEWAPI', api=99)
    shutil.copy(BUILD / 'HWCOL.EMP', d / 'HWCOL2.EMP')
    edit(BUILD / 'FLAT.EMP', d / 'lower.emp', id='LOWER')
    (d / '._HWCOL.EMP').write_bytes(bytes.fromhex('00051607') + bytes(4092))    # macOS leaves these
    (d / 'FOLDER.EMP').mkdir()
    (d / 'NOTES.TXT').write_text('not a plugin')
    c, log = run('load-bad', timeline(HOMEBREW + ['u', 'u', 'u', 'u', 'u']), sd)
    sane(ck, log)
    ck('outcomes', outcome(plog(sd)), {
        'EMPTY.EMP': 'it is not a plugin file', 'FLIPPED.EMP': 'the file is damaged',
        'HWCOL.EMP': 'loaded', 'HWCOL2.EMP': 'another file on the card is the same plugin',
        'LONG.EMP': 'the file is damaged', 'lower.emp': 'loaded',
        'NEWAPI.EMP': 'it needs a newer plugin loader', 'OTHERFW.EMP': 'it is for other firmware',
        'SHORT.EMP': 'the file is damaged', 'STUB.EMP': 'the file is damaged', 'TEXT.EMP': 'it is not a plugin file'})


def toggle(ck):
    """off on the page, gone after a restart, on again, and nobody's settings lost"""
    saved = ['PARTCOL Color=Red', 'HWCOL Color=Blue', 'HWCOL Range=Wide', 'GONE Knob=3', 'GONE=Off']
    sd = folder('load-toggle', ALL, saved)
    # HWCOL is the 4th card; its first row is Load at start, above Color
    c, log = run('load-toggle', timeline(HOMEBREW + ['d', 'd', 'd', 'o', 'u', 'r']), sd)
    shutil.copy(OUT / 'load-toggle.png', OUT / 'load-toggle-off.png')
    c, log = run('load-toggle', timeline(HOMEBREW + ['d', 'd', 'd', 'o', 'u', 'r'] + LEAVE), sd)
    sane(ck, log)
    s = settings(sd)
    ck('HWCOL=Off is saved', 'HWCOL=Off' in s, True)
    ck('settings kept', [l for l in saved if l not in s], [])
    ck('no line twice', len(s), len(set(s)))
    c, log = run('load-toggle', timeline(HOMEBREW), sd)
    ck('off after a restart', outcome(plog(sd))['HWCOL.EMP'], 'switched off')
    c, log = run('load-toggle', timeline(HOMEBREW + ['d', 'd', 'd', 'o', 'r'] + LEAVE), sd)
    s = settings(sd)
    ck('HWCOL=Off is gone', 'HWCOL=Off' in s, False)
    ck('its settings are not', [l for l in saved if l not in s], [])
    c, log = run('load-toggle', timeline(HOMEBREW + ['d', 'd', 'd', 'o']), sd)
    ck('on after a restart', outcome(plog(sd))['HWCOL.EMP'], 'loaded')


def crash(ck):
    """a plugin whose em_main never returns, with others on both sides of it"""
    b = bytearray((BUILD / 'FLAT.EMP').read_bytes())
    entry, = struct.unpack_from('<I', b, 24)
    b[32 + entry:32 + entry + 2] = bytes.fromhex('ca00')              # bra to itself
    hang = OUT / 'HANG.EMP'
    hang.write_bytes(b)
    edit(hang, hang, id='HANG', name='Hangs')
    sd = folder('load-crash', ['FILMSIM', 'HWCOL', hang])
    c, log = run('load-crash', [], sd, end=4)
    ck('the camera stopped in it', c.u32(symbols()['_nplugins']), 1)
    ck('STARTING.TXT names it', (sd / 'PLUGINS/STARTING.TXT').read_text().split(), ['HANG.EMP'])
    c, log = run('load-crash', timeline(HOMEBREW + ['d', 'o']), sd)
    ck('second start', outcome(plog(sd)), {'FILMSIM.EMP': 'loaded', 'HWCOL.EMP': 'loaded',
                                         'HANG.EMP': 'left off: the camera stopped while starting it'})
    ck('STARTING.TXT is blank', (sd / 'PLUGINS/STARTING.TXT').read_text().split(), [])
    ck('remembered', 'HANG=Crashed' in settings(sd), True)
    c, log = run('load-crash', timeline(HOMEBREW + ['d', 'o', 'r'] + LEAVE), sd)
    ck('third start still leaves it off', outcome(plog(sd))['HANG.EMP'][:8], 'left off')
    ck('switched on again by hand', [l for l in settings(sd) if l.startswith('HANG')], ['HANG=On'])


def numbers(ck):
    """API 8: a number setting and on_setting, on the template"""
    sd = folder('load-numbers', ['TEMPLATE'], ['TEMPLATE Brighten=On', 'TEMPLATE Amount=-20'])
    c, log = run('load-numbers', timeline(HOMEBREW + ['o', 'd', 'r'] + LEAVE), sd)
    sane(ck, log)
    ck('one step up, saved', settings(sd), ['TEMPLATE Brighten=On', 'TEMPLATE Amount=-15'])
    for start, key, want in ((50, 'r', 50), (-50, 'l', -50)):
        sd = folder('load-numbers', ['TEMPLATE'], [f'TEMPLATE Amount={start}'])
        c, log = run('load-numbers', timeline(HOMEBREW + ['o', 'd', key] + LEAVE), sd)
        ck(f'stops at {want}', f'TEMPLATE Amount={want}' in (settings(sd) or [f'TEMPLATE Amount={start}']), True)
    sd = folder('load-numbers', ['TEMPLATE'], ['TEMPLATE Brighten=On', 'TEMPLATE Amount=-20'])
    run('load-numbers', timeline(HOMEBREW + ['o', 'd', 'r']), sd)


def clash(ck):
    """two plugins on the same registers"""
    sd = folder('load-clash', ['HWCOL', 'HWKEY'], ['HWKEY=On', 'HWKEY HwTest=3', 'HWCOL Color=Red'])
    c, log = run('load-clash', timeline(HOMEBREW), sd)
    ck('both loaded', set(outcome(plog(sd)).values()), {'loaded'})


def many(ck):
    """20 plugins and 40 files: 16 load, 32 are listed"""
    sd = folder('load-many', [])
    for i in range(40):
        edit(BUILD / 'FLAT.EMP', sd / f'PLUGINS/P{i:02}.EMP', id=f'P{i:02}', name=f'Plugin {i}')
    (sd / 'PLUGINS/SETTINGS.TXT').write_text(''.join(f'P{i:02}=Off\r\n' for i in range(20, 40)))
    c, log = run('load-many', timeline(HOMEBREW + ['u', 'u', 'u']), sd)
    sane(ck, log)
    got = list(outcome(plog(sd)).values())
    ck('loaded', got.count('loaded'), 16)
    ck('over the limit', got.count('16 plugins are loaded already'), 4)
    ck('listed', len(got), 32)
    ck('the rest is mentioned', '8 more left out' in plog(sd), True)


def older(ck):
    """plugins from before API 8 (EM10_OLD: a folder of them), with no em_info"""
    import os
    old = Path(os.environ.get('EM10_OLD', '/nonexistent'))
    files = sorted(old.glob('*.EMP'))
    if not files:
        ck.lines.append('  skip EM10_OLD is not set')
        return
    sd = folder('load-older', files, ['PARTCOL=Off'])
    c, log = run('load-older', timeline(HOMEBREW + ['o']), sd)
    sane(ck, log)
    ck('outcomes', outcome(plog(sd)), {f.name: 'switched off' if f.stem == 'PARTCOL' else 'loaded' for f in files})


def nothing(ck):
    """an empty PLUGINS folder, and none at all"""
    sd = folder('load-nothing', [])
    run('load-nothing', timeline(HOMEBREW), sd)
    ck('no plugins is not an error', '0 plugins on the card' in plog(sd), True)
    shutil.rmtree(sd / 'PLUGINS')
    c, log = run('load-nothing', timeline(HOMEBREW), sd)
    sane(ck, log)
    ck('it looked', c.u32(symbols()['_load_tries']) > 0, True)


def fat_image(name, files, text=()):
    img = OUT / f'{name}.img'
    img.unlink(missing_ok=True)
    sh = lambda *a: subprocess.run([str(x) for x in a], check=True, capture_output=True)
    sh('truncate', '-s', '64M', img)
    sh('mkfs.fat', '-F', '32', '-n', 'EM10', img)
    sh('mmd', '-i', img, '::PLUGINS')
    for src, dst in files:
        sh('mcopy', '-i', img, src, f'::PLUGINS/{dst}')
    for body, dst in text:
        t = OUT / f'{name}.tmp'
        t.write_text(body)
        sh('mcopy', '-i', img, t, f'::PLUGINS/{dst}')
    return img


def mtype(img, name):
    return subprocess.run(['mtype', '-i', str(img), f'::PLUGINS/{name}'], capture_output=True, text=True,
                          errors='replace').stdout


def fat(ck):
    """the same on the firmware's own FAT layer, with a long name and a deleted file"""
    img = fat_image('load-fat', [(BUILD / f'{p}.EMP', f'{p}.EMP') for p in ALL]
                    + [(edit(BUILD / 'FLAT.EMP', OUT / 'long.EMP', id='LONGNAME', name='Long file name'), 'My own plugin.emp')],
                    [('HWCOL Color=Magenta\r\nOLD Key=Value\r\n' + 'JUNK\r\n' * 200, 'SETTINGS.TXT'), ('x' * 5000, 'PLUGINS.LOG')])
    subprocess.run(['mdel', '-i', str(img), '::PLUGINS/FOCUSBKT.EMP'], check=True)
    c, log = run('load-fat', timeline(HOMEBREW + ['d', 'd', 'o', 'u', 'r'] + LEAVE + [(1, 'm'), (1, 'm')]), img=img)
    sane(ck, log)
    text = mtype(img, 'PLUGINS.LOG')
    want = {f'{p}.EMP': 'loaded' if p in ON else 'switched off' for p in ALL if p != 'FOCUSBKT'}
    ck('outcomes', outcome(text), dict(want, **{'My own plugin.emp': 'rename the file: up to 8 letters, no spaces'}))
    ck('nothing left of the longer log', 'xxx' in text, False)
    s = [l for l in mtype(img, 'SETTINGS.TXT').splitlines() if l]
    ck('HWCOL=Off is saved', 'HWCOL=Off' in s, True)
    ck('settings kept', 'HWCOL Color=Magenta' in s and 'OLD Key=Value' in s, True)
    ck('nothing left of the longer file', 'JUNK' in ''.join(s), False)
    ck('the card is still clean', subprocess.run(['fsck.fat', '-n', str(img)], capture_output=True).returncode, 0)
    c, log = run('load-fat', timeline(HOMEBREW + ['m', (1, 'm')]), img=img)
    ck('off after a restart', outcome(mtype(img, 'PLUGINS.LOG'))['HWCOL.EMP'], 'switched off')


def fatcrash(ck):
    """the crash guard on the firmware's own FAT layer: power lost in em_main"""
    crash_file = OUT / 'HANGF.EMP'
    b = bytearray((BUILD / 'FLAT.EMP').read_bytes())
    entry, = struct.unpack_from('<I', b, 24)
    b[32 + entry:32 + entry + 2] = bytes.fromhex('ca00')
    crash_file.write_bytes(b)
    edit(crash_file, crash_file, id='HANG', name='Hangs')
    img = fat_image('load-fatcrash', [(BUILD / 'FILMSIM.EMP', 'FILMSIM.EMP'), (crash_file, 'HANG.EMP')])
    run('load-fatcrash', [], img=img, end=8)
    ck('STARTING.TXT names it', mtype(img, 'STARTING.TXT').split(), ['HANG.EMP'])
    c, log = run('load-fatcrash', timeline(HOMEBREW + ['m', (1, 'm')]), img=img)
    ck('second start leaves it off', outcome(mtype(img, 'PLUGINS.LOG')).get('HANG.EMP', '')[:8], 'left off')


SCENARIOS = [default, everything, bad, toggle, crash, numbers, clash, many, older, nothing, fat, fatcrash]


def one(f):
    ck = Checks(f.__name__)
    try:
        f(ck)
    except Exception as e:
        ck.ok = False
        ck.lines.append(f'  FAIL {type(e).__name__}: {e}')
    return ck


if __name__ == '__main__':
    pick = [f for f in SCENARIOS if not sys.argv[1:] or f.__name__ in sys.argv[1:]]
    OUT.mkdir(exist_ok=True)
    good = True
    with ThreadPoolExecutor(8) as pool:
        for f, ck in zip(pick, pool.map(one, pick)):
            print(f'{ck.name}: {f.__doc__}')
            print('\n'.join(ck.lines))
            good &= ck.ok
    print('all passed' if good else 'FAILED')
    sys.exit(0 if good else 1)
