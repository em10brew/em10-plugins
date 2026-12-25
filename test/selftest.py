#!/usr/bin/env python3
"""Run a plugin's capture callbacks on a test picture inside em10emu, and the
same plugin built for the host on the same picture; the two must match byte
for byte.

  python3 selftest.py                       every picture plugin, at the same time
  python3 selftest.py [--plugin NAME[+NAME]] [--extra N] [PHOTO.jpg] [Setting=Option ...]

NAME is a key of PLUGINS below; rawmono+filmsim loads both, and
the host runs them in the order given, which is the order the loader has to
get right: raw plugins first, whatever the files are called.

--extra N sets property 0x2A5 to N before the plugins load, as choosing one
of the Picture Mode entries patch.py picture-modes adds does (0x10-0x17 the
splashes, 0x18 Raw Mono); the host build reports the same.

Raw plugins also get a 12-bit RGGB raw frame made from the picture (linear
light, black 256, an 8-photosite margin), the way the loader hands one over.

The emulator boots with the plugins in the card's PLUGINS folder, gets the
picture into RAM (in the 0xFF padding at 0x7E8DA000, used by nothing in the
emulator runs), points the loader's self-test words at it, and opens Setup >
Homebrew, where the loader runs the plugins on it. Writes in.png, ref.png and
emu.png to out/self-NAME/ (Y Cb Cr 4:2:2 -> RGB). emurun.py picks the build."""
import os, subprocess, sys
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import numpy as np
from PIL import Image
import emurun
from emurun import HOMEBREW, ROOT, folder, symbols, timeline

HERE = Path(__file__).resolve().parent
W, H = 384, 288
ADDR = 0xBE8DA000
EXTRA_AT = 0.02
RAWADDR = 0xBE912000
MARGIN = 8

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
    'keystone': ('KEYSTONE', {'Keystone': ['Off', 'On'], 'Vertical': [str(n) for n in range(-30, 31, 2)],
                              'Horizontal': [str(n) for n in range(-30, 31, 2)]},
                 {'Keystone': 'On', 'Vertical': '10', 'Horizontal': '0'}, False),
    'negative': ('NEGATIVE', {'Film': ['Off', 'Color', 'B&W'], 'Contrast': ['Low', 'Normal', 'High'],
                              'Brightness': [str(n) for n in range(-5, 6)], 'Measure': ['Each', 'Hold']},
                 {'Film': 'Color', 'Contrast': 'Normal', 'Brightness': '0'}, False),
    'rawexpo': ('RAWEXPO', {'Raw check': ['Off', 'On'], 'Mark clipped': ['Off', 'On'],
                            'Histogram': ['Off', 'Small', 'Large'],
                            'Corner': ['Lower left', 'Lower right', 'Upper left', 'Upper right']},
                {'Raw check': 'On', 'Mark clipped': 'On', 'Histogram': 'Small'}, True),
    'template': ('TEMPLATE', {'Brighten': ['Off', 'On'], 'Amount': [str(n) for n in range(-50, 51, 5)]},
                 {'Brighten': 'On', 'Amount': '35'}, False),
}


def mosaic(rgb, push=0):
    """12-bit RGGB raw of an sRGB picture with a MARGIN of edge photosites, overexposed by push stops"""
    a = rgb.astype(np.float64) / 255
    lin = np.where(a <= 0.04045, a / 12.92, ((a + 0.055) / 1.055) ** 2.4)
    lin = np.pad(lin, ((MARGIN, MARGIN), (MARGIN, MARGIN), (0, 0)), mode='edge')
    h, w = lin.shape[:2]
    raw = np.empty((h, w))
    raw[0::2, 0::2] = lin[0::2, 0::2, 0]
    raw[0::2, 1::2] = lin[0::2, 1::2, 1]
    raw[1::2, 0::2] = lin[1::2, 0::2, 1]
    raw[1::2, 1::2] = lin[1::2, 1::2, 2]
    return np.minimum(np.rint(256 + raw * 3600 * 2 ** push), 4095).astype('<u2'), w, h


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


def one(names, extra=0, photo=None, chosen=None, push=0):
    """(passed, what to print)"""
    tag = 'self-' + '+'.join(names) + ''.join(f'-{v}'.replace(' ', '') for v in (chosen or {}).values())
    out = emurun.OUT / tag
    out.mkdir(parents=True, exist_ok=True)
    pic = test_picture(photo)
    ycc = to_ycc(pic)
    (out / 'in.yuv').write_bytes(ycc)
    to_rgb(ycc).save(out / 'in.png')
    raw, rw, rh = mosaic(pic, push)
    (out / 'in.raw').write_bytes(pack12(raw))
    wants_raw = any(PLUGINS[n][3] for n in names)

    lines, card, src = [], [], out / 'in.yuv'
    for n in names:
        emp, sets, defaults, is_raw = PLUGINS[n]
        now = {k: (chosen or {}).get(k, defaults.get(k, sets[k][0])) for k in sets}
        lines.append(f'  {n} {now}')
        card += [f'{emp}=On'] + [f'{emp} {k}={v}' for k, v in now.items()]
        ref = out / f'ref-{n}'
        subprocess.run(['cc', '-O2', '-w', '-o', ref, HERE / 'ref.c', *sorted((ROOT / 'plugins' / n).glob('*.c'))], check=True)
        rawargs = [str(out / 'in.raw'), str(rw), str(rh), str(MARGIN), str(MARGIN)] if is_raw else ['-', '0', '0', '0', '0']
        dst = out / f'ref-{n}.yuv'
        subprocess.run([ref, src, str(W), str(H), dst, *rawargs] + [str(sets[k].index(now[k])) for k in sets],
                       check=True, env=dict(os.environ, EM10_EXTRA=str(extra)))
        src = dst
    ref = src.read_bytes()
    to_rgb(ref).save(out / 'ref.png')

    sym = symbols()
    words = [(sym['_selftest_w'], W), (sym['_selftest_h'], H), (sym['_selftest_addr'], ADDR)]
    loads = f'{out / "in.yuv"}@{ADDR:08x}'
    if wants_raw:
        d = [RAWADDR, 0, 0x107 | rw << 16, rw | rh << 16, W | H << 16, 0, (MARGIN + W // 2) | (MARGIN + H // 2) << 16]
        words = [(sym['_selftest_raw'] + 4 * i, v) for i, v in enumerate(d) if v] + words
        loads += f',{out / "in.raw"}@{RAWADDR:08x}'
    pokes = [(0.05, a, v) for a, v in words]
    if extra:
        # what the mode-change notify leaves for the plugins
        pokes.append((9, sym['_picture_extra'], extra))
    c, log = emurun.run(tag, timeline(HOMEBREW), folder(tag, [PLUGINS[n][0] for n in names], card),
                        pokes=pokes, load=loads, end=40)
    emu = c.read(ADDR, W * H * 2)
    to_rgb(emu).save(out / 'emu.png')
    diff = sum(a != b for a, b in zip(emu, ref))
    changed = sum(a != b for a, b in zip(ref, ycc))
    done = bool(c.u32(sym['_selftest_done']))
    ok = done and diff == 0 and changed > 0 and 'misaligned' not in log
    lines.insert(0, f'{"ok  " if ok else "FAIL"} {"+".join(names)}' + (f' (0x2A5 = {extra:#x})' if extra else ''))
    lines.append(f'  ran: {done}; bytes the plugin changes: {changed}; emulator and host differ in: {diff}')
    return ok, '\n'.join(lines)


def main():
    args = sys.argv[1:]
    names, extra = None, 0
    while args[:1] in (['--plugin'], ['--extra']):
        if args[0] == '--plugin':
            names = args[1].split('+')
        else:
            extra = int(args[1], 0)
        args = args[2:]
    print(f'firmware {emurun.firmware()[1].name}')
    if names:
        jobs = [(names, extra, next((a for a in args if '=' not in a), None), dict(a.split('=', 1) for a in args if '=' in a))]
    else:
        jobs = [(['partcol'],), (['filmsim'],), (['rawmono'],), (['template'],), (['rawmono', 'filmsim'],)]
        jobs += [(['keystone'],), (['keystone'], 0, None, {'Vertical': '-20', 'Horizontal': '14'}),
                             (['negative'],), (['negative'], 0, None, {'Film': 'B&W', 'Contrast': 'High', 'Brightness': '3'}),
                             (['rawexpo'],), (['rawexpo'], 0, None, {'Histogram': 'Large', 'Corner': 'Upper right'}, 1)]
    with ThreadPoolExecutor(6) as pool:
        results = list(pool.map(lambda j: one(*j), jobs))
    print('\n'.join(t for _, t in results))
    sys.exit(0 if all(ok for ok, _ in results) else 1)


main()
