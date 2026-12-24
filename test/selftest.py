#!/usr/bin/env python3
"""Run a plugin's capture callbacks on a test picture inside em10emu, and the
same plugin built for the host on the same picture; the two must match byte
for byte.

  python3 selftest.py [--plugin partcol|rawmono|filmsim] [--extra N] [PHOTO.jpg] [Setting=Option …]

--extra N sets property 0x2A5 to N before the plugins load, as choosing one
of the Picture Mode entries patch.py picture-modes adds does (0x10-0x17 the
splashes, 0x18 Raw Mono); the host build reports the same.

Raw plugins also get a 12-bit RGGB raw frame made from the picture (linear
light, black 256, an 8-photosite margin), the way the loader hands one over.

The emulator boots the patched firmware with build/ as the card's PLUGINS
folder, gets the picture into RAM (in the 0xFF padding at 0x7E8DA000, used
by nothing in the emulator runs), points the loader's self-test words at
it, and opens Setup > Homebrew, where the loader runs the plugins on it.
Writes out/emu.png, out/ref.png and out/in.png (Y Cb Cr 4:2:2 -> RGB).
Uses the newest patched/OLY_E_113_1400_adabitN.BIN unless EM10_BIN is set."""
import os, shutil, struct, subprocess, sys
from pathlib import Path
import numpy as np
from PIL import Image

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
BUILD = ROOT / 'plugins/build'
OUT = HERE / 'out'
W, H = 384, 288
ADDR = 0xBE8DA000
EXTRA_AT = 0.02
RAWADDR = 0xBE912000
MARGIN = 8
sys.path.insert(0, str(ROOT / 'emu'))
from core import Core  # noqa: E402

PLUGINS = {
    'partcol': ('PARTCOL', {'Color': ['Off', 'Red', 'Orange', 'Yellow', 'Green', 'Cyan', 'Blue', 'Purple', 'Magenta'],
                            'Range': ['Narrow', 'Normal', 'Wide'],
                            'Vivid': ['Off', 'Normal', 'High'],
                            'Filter': ['None', 'Yellow', 'Orange', 'Red', 'Green'],
                            'Tone': ['Low', 'Normal', 'High']},
                {'Color': 'Red', 'Range': 'Normal', 'Vivid': 'Normal', 'Tone': 'Normal'}, False),
    'filmsim': ('FILMSIM', {'Look': ['Off', 'Chrome', 'Gold', 'Bleach', 'Cross', 'Teal', 'Faded'],
                            'Grain': ['Off', 'Fine', 'Medium', 'Strong']},
                {'Look': 'Chrome', 'Grain': 'Fine'}, False),
    'rawmono': ('RAWMONO', {'RawMono': ['Off', 'On'], 'Tone': ['Low', 'Normal', 'High']},
                {'RawMono': 'On', 'Tone': 'Normal'}, True),
}


def mosaic(rgb):
    """12-bit RGGB raw of an sRGB picture with a MARGIN of edge photosites"""
    a = rgb.astype(np.float64) / 255
    lin = np.where(a <= 0.04045, a / 12.92, ((a + 0.055) / 1.055) ** 2.4)
    lin = np.pad(lin, ((MARGIN, MARGIN), (MARGIN, MARGIN), (0, 0)), mode='edge')
    h, w = lin.shape[:2]
    raw = np.empty((h, w))
    raw[0::2, 0::2] = lin[0::2, 0::2, 0]
    raw[0::2, 1::2] = lin[0::2, 1::2, 1]
    raw[1::2, 0::2] = lin[1::2, 0::2, 1]
    raw[1::2, 1::2] = lin[1::2, 1::2, 2]
    return np.rint(256 + raw * 3600).astype('<u2'), w, h


def pack12(raw):
    """the camera's raw format 0x107: 10 photosites per 16 bytes, five
    triplets (lo8 | mid nibbles | hi8) and a zero pad byte"""
    h, w = raw.shape
    groups = (w + 9) // 10
    v = np.zeros((h, groups * 10), np.uint16)
    v[:, :w] = raw
    v = v.reshape(h, groups, 5, 2).astype(np.uint32)
    p0, p1 = v[..., 0], v[..., 1]
    t = np.stack([p0 & 0xff, (p0 >> 8) | (p1 & 15) << 4, p1 >> 4], -1).astype(np.uint8)
    out = np.zeros((h, groups, 16), np.uint8)
    out[:, :, :15] = t.reshape(h, groups, 15)
    return out.tobytes()


def to_ycc(rgb):
    """RGB uint8 HxWx3 -> Y0 Cb Y1 Cr bytes, BT.601 full range"""
    r, g, b = (rgb[..., i].astype(np.float64) for i in range(3))
    y = 0.299 * r + 0.587 * g + 0.114 * b
    cb = -0.1687 * r - 0.3313 * g + 0.5 * b + 128
    cr = 0.5 * r - 0.4187 * g - 0.0813 * b + 128
    cb = (cb[:, 0::2] + cb[:, 1::2]) / 2
    cr = (cr[:, 0::2] + cr[:, 1::2]) / 2
    out = np.empty((rgb.shape[0], rgb.shape[1] * 2), np.uint8)
    c = lambda a: np.clip(np.rint(a), 0, 255).astype(np.uint8)
    out[:, 0::4], out[:, 1::4], out[:, 2::4], out[:, 3::4] = c(y[:, 0::2]), c(cb), c(y[:, 1::2]), c(cr)
    return out.tobytes()


def to_rgb(buf):
    a = np.frombuffer(buf, np.uint8).reshape(H, W * 2).astype(np.float64)
    y = np.empty((H, W))
    y[:, 0::2], y[:, 1::2] = a[:, 0::4], a[:, 2::4]
    cb = np.repeat(a[:, 1::4], 2, axis=1) - 128
    cr = np.repeat(a[:, 3::4], 2, axis=1) - 128
    rgb = np.stack([y + 1.402 * cr, y - 0.344 * cb - 0.714 * cr, y + 1.772 * cb], -1)
    return Image.fromarray(np.clip(np.rint(rgb), 0, 255).astype(np.uint8))


def test_picture(photo):
    if photo:
        im = Image.open(photo).convert('RGB')
        s = max(W / im.width, H / im.height)
        im = im.resize((round(im.width * s), round(im.height * s)), Image.LANCZOS)
        l, t = (im.width - W) // 2, (im.height - H) // 2
        return np.asarray(im.crop((l, t, l + W, t + H)))
    # hue wheel over the top, grey ramp and skin/sky patches below
    yy, xx = np.mgrid[0:H, 0:W]
    hue = xx / W * 6
    sat = np.clip(1 - yy / (H * 0.7), 0, 1)
    k = lambda n: np.clip(np.abs((hue + n) % 6 - 3) - 1, 0, 1)
    rgb = np.stack([k(0), k(4), k(2)], -1) * sat[..., None] + (1 - sat[..., None]) * 0.6
    rgb[int(H * 0.8):] = (xx[int(H * 0.8):] / W)[..., None]
    return (rgb * 255).astype(np.uint8)


def main():
    args = sys.argv[1:]
    name = 'partcol'
    extra = 0
    while args[:1] in (['--plugin'], ['--extra']):
        if args[0] == '--plugin':
            name = args[1]
        else:
            extra = int(args[1], 0)
        args = args[2:]
    emp, SETTINGS, defaults, wants_raw = PLUGINS[name]
    photo = next((a for a in args if '=' not in a), None)
    chosen = dict(defaults, **dict(a.split('=', 1) for a in args if '=' in a))
    values = [SETTINGS[k].index(chosen.get(k, SETTINGS[k][0])) for k in SETTINGS]
    OUT.mkdir(exist_ok=True)
    pic = test_picture(photo)
    ycc = to_ycc(pic)
    (OUT / 'in.yuv').write_bytes(ycc)
    to_rgb(ycc).save(OUT / 'in.png')
    rawargs = ['-', '0', '0', '0', '0']
    if wants_raw:
        raw, rw, rh = mosaic(pic)
        (OUT / 'in.raw').write_bytes(pack12(raw))
        rawargs = [str(OUT / 'in.raw'), str(rw), str(rh), str(MARGIN), str(MARGIN)]

    subprocess.run(['cc', '-O2', '-o', OUT / 'ref', HERE / 'ref.c', *sorted((ROOT / 'plugins' / name).glob('*.c'))], check=True)
    os.environ['EM10_EXTRA'] = str(extra)
    subprocess.run([OUT / 'ref', OUT / 'in.yuv', str(W), str(H), OUT / 'ref.yuv', *rawargs] + [str(v) for v in values], check=True)
    ref = (OUT / 'ref.yuv').read_bytes()
    to_rgb(ref).save(OUT / 'ref.png')

    sd = OUT / 'sd'
    shutil.rmtree(sd, ignore_errors=True)
    (sd / 'PLUGINS').mkdir(parents=True)
    shutil.copy(BUILD / f'{emp}.EMP', sd / 'PLUGINS')
    (sd / 'PLUGINS/LOAD.TXT').write_text(f'{emp}.EMP\r\n')
    (sd / 'PLUGINS/SETTINGS.TXT').write_text(
        ''.join(f'{emp} {k}={SETTINGS[k][v]}\r\n' for k, v in zip(SETTINGS, values)))
    sym = {l.split()[2]: int(l.split()[0], 16) for l in (BUILD / 'loader.sym').read_text().splitlines()}
    words = [('_selftest_w', W), ('_selftest_h', H), ('_selftest_addr', ADDR)]
    loads = f'{OUT / "in.yuv"}@{ADDR:08x}'
    if wants_raw:
        d = [RAWADDR, 0, 0x107 | rw << 16, rw | rh << 16, W | H << 16, 0, (MARGIN + W // 2) | (MARGIN + H // 2) << 16]
        words = [(sym['_selftest_raw'] + 4 * i, v) for i, v in enumerate(d) if v] + words
        loads += f',{OUT / "in.raw"}@{RAWADDR:08x}'
    poke = ','.join(f'{(sym[n] if isinstance(n, str) else n):08x}={v:x}@0.05' for n, v in words)
    if extra:
        # property 0x2A5 is the byte at 0x609B8165; set it after the settings
        # are restored (0.012 s) and before the boot-time mode notify, where
        # the loader reads it (0.028 s)
        poke += f',609b8164={extra << 8:x}@{EXTRA_AT}'
    keys = 'm d d d d r d d d d d d o'.split()
    script = OUT / 'keys.txt'
    script.write_text('10 :\n' + ''.join(f'{10.5 + i:.1f} app key {k}\n' for i, k in enumerate(keys)))
    env = dict(os.environ, EMU_SD=str(sd), EMU_LOAD=loads, EMU_POKE=poke)
    core = OUT / 'core'
    fw = os.environ.get('EM10_BIN') or max((ROOT / 'patched').glob('OLY_E_113_1400_adabit*.BIN'),
                                           key=lambda p: int(p.stem.rsplit('adabit', 1)[1] or 0))
    log = subprocess.run([ROOT / 'emu/em10emu', '-s', '40', '-i', script, '-m', core, '-N', ROOT / 'emu-state/nand.img',
                          ROOT / 'patched/OLY_E_113_1400.dissected', fw],
                         env=env, capture_output=True, text=True, errors='replace')
    (OUT / 'emu.log').write_text(log.stdout + log.stderr)
    c = Core(core)
    done = c.u32(sym['_selftest_done'])
    emu = c.read(ADDR, W * H * 2)
    to_rgb(emu).save(OUT / 'emu.png')
    diff = sum(a != b for a, b in zip(emu, ref))
    changed = sum(a != b for a, b in zip(ref, ycc))
    print(f'firmware {Path(fw).name}')
    print(f'settings {dict(zip(SETTINGS, (SETTINGS[k][v] for k, v in zip(SETTINGS, values))))}')
    print(f'self-test ran: {bool(done)}; bytes changed by the plugin: {changed}; emulator vs host: {diff} differ')
    sys.exit(0 if done and diff == 0 and changed else 1)


main()
