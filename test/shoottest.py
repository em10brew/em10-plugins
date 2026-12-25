#!/usr/bin/env python3
"""Whole shots in em10emu: a full press in P, a raw frame from a file as the
sensor (EMU_RAW), and the picture the firmware writes to the card.

  python3 shoottest.py [--photo PICTURE|RAW.orf] [shot...]

Shots run at the same time; exits 1 when a check fails. `plain` is compared with
the source picture. The others are compared with `plain`, through the same plugin
built for the host where it works on the picture: rawmono and filmsim take the
forced (e-Portrait) route, flat and hwcol the camera's one-pass route through the
YC stage's registers. `iauto` is a shot in iAUTO, with a short exposure and no
dark frame, and `lens` one with the simulated lens in MF. The pictures are left
in out/shot-*.jpg.

How em10emu develops a raw frame is a stand-in (emu/img.c), so this shows that a
plugin runs in a capture and what it does to the picture, not the camera's
colors. emurun.py picks the build."""
import io, os, subprocess, sys
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import numpy as np
from PIL import Image
import emurun
from emurun import BUILD, OUT, ROOT, symbols

sys.path.insert(0, str(ROOT / 'tools'))
import rawframe  # noqa: E402

HERE = Path(__file__).resolve().parent
W, H = 4608, 3456
PRESS = ['7.0 !pwr -1', '8.0 !pin 3d=0', '8.3 !pin 3d=1', '8.5 !pwr +1']
MF = 'o r r d d o r r o i'.split()        # control panel > focus mode > MF, close the panel

SHOTS = {   # plugins, settings, property 0x2A5, seconds
    'plain': ([], [], 0, 15),
    'filmsim': (['FILMSIM'], ['Look=Gold', 'Grain=Off'], 0, 18),
    'rawmono': (['RAWMONO'], ['RawMono=On', 'Tone=Normal'], 0, 16),
    'flat': (['FLAT'], ['FlatCol=-50%'], 0x19, 15),
    'hwcol': (['HWCOL'], ['Color=Red'], 0, 15),
    'iauto': ([], [], 0, 14),
    'lens': ([], [], 0, 29),
}


def picture():
    """hues at three strengths, a red square, a grey ramp and fine stripes"""
    yy, xx = np.mgrid[0:H, 0:W].astype(np.float32)
    hue, sat = xx / W * 6, 0.15 + 0.2 * np.floor(yy / (H * 0.2))
    k = lambda n: np.clip(np.abs((hue + n) % 6 - 3) - 1, 0, 1)
    rgb = (1 - sat[..., None] * (1 - np.stack([k(0), k(4), k(2)], -1))) * (0.75 - 0.3 * (yy / H)[..., None])
    rgb[int(H * 0.62):int(H * 0.8)] = (xx[0] / W)[None, :, None]
    rgb[int(H * 0.8):] = (0.35 + 0.2 * np.sign(np.sin(xx[0] / 6)))[None, :, None]
    rgb[int(H * 0.65):int(H * 0.95), int(W * 0.4):int(W * 0.6)] = (0.8, 0.15, 0.12)
    return np.rint(rgb * 255).astype(np.uint8)


def card(name, plugins, settings):
    img = OUT / f'shot-{name}.img'
    img.unlink(missing_ok=True)
    with open(img, 'wb') as f:
        f.truncate(1 << 30)
    subprocess.run(['mkfs.fat', '-F', '32', img], check=True, stdout=subprocess.DEVNULL)
    subprocess.run(['mmd', '-i', img, '::/PLUGINS'], check=True)
    for p in plugins:
        subprocess.run(['mcopy', '-i', img, BUILD / f'{p}.EMP', '::/PLUGINS/'], check=True)
        text = ''.join(f'{l}\r\n' for l in [f'{p}=On'] + [f'{p} {s}' for s in settings])
        subprocess.run(['mcopy', '-i', img, '-', '::/PLUGINS/SETTINGS.TXT'], input=text.encode(), check=True)
    return img


def shoot(name, raw):
    plugins, settings, extra, end = SHOTS[name]
    img = card(name, plugins, settings)
    pokes = [(6, symbols()['_picture_extra'], extra)] if extra else []
    env, keys, press = {'EMU_RAW': str(raw)}, [], PRESS
    if name == 'lens':
        env['EMU_LENS'] = '1'
        keys = [(10.5 + 0.8 * i, k) for i, k in enumerate(MF)]
        press = [f'{float(l.split()[0]) + 13:.1f} {l.split(" ", 1)[1]}' for l in PRESS]
    if name == 'iauto':
        env['EMU_DIAL'] = '0'
    _, log = emurun.run(f'shot-{name}', keys, img=img, pokes=pokes, end=end, env=env, script=press)
    out = OUT / f'shot-{name}.jpg'
    out.unlink(missing_ok=True)
    subprocess.run(['mcopy', '-n', '-i', img, '::/DCIM/100OLYMP/P1010001.JPG', out], capture_output=True)
    img.unlink()
    return (out.read_bytes() if out.exists() else b''), log


def ycc(jpeg):
    """Y (H, W), Cb and Cr (H, W/2) of a JPEG as floats"""
    im = Image.open(io.BytesIO(jpeg))
    im.draft('YCbCr', None)
    a = np.asarray(im.convert('YCbCr')).astype(np.float32)
    return a[..., 0], (a[:, 0::2, 1] + a[:, 1::2, 1]) / 2, (a[:, 0::2, 2] + a[:, 1::2, 2]) / 2


def pack(p):
    out = np.empty((H, W * 2), np.uint8)
    out[:, 0::4], out[:, 2::4], out[:, 1::4], out[:, 3::4] = (np.rint(x) for x in (p[0][:, 0::2], p[0][:, 1::2], p[1], p[2]))
    return out


def host(plugin, plain, values, tables, raw=None):
    """what the plugin's host build makes of the plain shot, coded with the
    quantizer tables of the picture it is compared with"""
    base = OUT / f'shot-ref-{plugin}'
    src, dst = base.with_suffix('.in'), base.with_suffix('.out')
    src.write_bytes(pack(plain).tobytes())
    subprocess.run(['cc', '-O2', '-w', '-o', base, HERE / 'ref.c', *sorted((ROOT / 'plugins' / plugin).glob('*.c'))], check=True)
    rawargs = [raw, rawframe.MEM, rawframe.ROWS, rawframe.AT, rawframe.AT] if raw else ['-', 0, 0, 0, 0]
    subprocess.run([str(a) for a in (base, src, W, H, dst, *rawargs, *values)], check=True, stderr=subprocess.DEVNULL)
    a = np.fromfile(dst, np.uint8).reshape(H, W * 2)
    for f in (base, src, dst):
        f.unlink()
    p = np.empty((H, W, 3), np.uint8)
    p[:, 0::2, 0], p[:, 1::2, 0] = a[:, 0::4], a[:, 2::4]
    p[..., 1], p[..., 2] = (np.repeat(a[:, k::4], 2, axis=1) for k in (1, 3))
    b = io.BytesIO()
    Image.fromarray(p, 'YCbCr').save(b, 'JPEG', qtables=tables, subsampling=1)
    return ycc(b.getvalue())


def far(a, b):
    return max(float(np.abs(x - y).mean()) for x, y in zip(a, b))


def looks(name, pic, plain, source, tables, raw):
    """(what was measured, whether it is right)"""
    chroma = lambda p: float((np.abs(p[1] - 128) + np.abs(p[2] - 128)).mean())
    if name in ('plain', 'iauto', 'lens'):
        d = far(pic, source)
        return f'mean difference from the source picture {d:.2f}', d < 4
    if name in ('filmsim', 'rawmono'):
        values = [2, 0] if name == 'filmsim' else [1, 1]
        d, moved = far(pic, host(name, plain, values, tables, raw if name == 'rawmono' else None)), far(pic, plain)
        return f'mean difference from the host build {d:.2f}, from the plain shot {moved:.2f}', d < 0.5 and moved > 5
    if name == 'flat':
        r = chroma(pic) / chroma(plain)
        return f'chroma {r:.2f} of the plain shot, luma differs by {far(pic[:1], plain[:1]):.2f}', 0.4 < r < 0.6 and far(pic[:1], plain[:1]) < 1
    grey = (np.abs(pic[1] - 128) < 3) & (np.abs(pic[2] - 128) < 3)
    red = (plain[2] > 170) & (plain[1] < 128)
    left = float(1 - grey.mean())
    kept = float(1 - grey[red].mean()) if red.any() else 1.0
    return f'{left:.1%} of the picture in color, {kept:.0%} of the strong reds', left < 0.5 and kept > 0.9


def main():
    args = sys.argv[1:]
    photo = None
    if args[:1] == ['--photo']:
        photo, args = args[1], args[2:]
    names = args or list(SHOTS)
    print(f'firmware {emurun.firmware()[1].name}')
    OUT.mkdir(exist_ok=True)
    raw, src = OUT / 'shot.raw', OUT / 'shot-source.png'
    if not photo:
        Image.fromarray(picture()).save(src, compress_level=1)
        photo = src
    rawframe.make(photo, raw)
    todo = names if 'plain' in names else ['plain'] + names
    with ThreadPoolExecutor(3) as pool:
        got = dict(zip(todo, pool.map(lambda n: shoot(n, raw), todo)))
    if not got['plain'][0]:
        sys.exit('FAIL plain: no picture on the card, see out/shot-plain.log')
    plain = ycc(got['plain'][0])
    orf = str(photo).lower().endswith('.orf')
    source = plain
    if not orf:
        im = Image.open(photo).convert('RGB')
        s = max(W / im.width, H / im.height)
        im = im.resize((max(W, round(im.width * s)), max(H, round(im.height * s))), Image.BILINEAR)
        l, t = (im.width - W) // 2, (im.height - H) // 2
        b = io.BytesIO()
        im.crop((l, t, l + W, t + H)).save(b, 'JPEG', quality=98, subsampling=1)
        source = ycc(b.getvalue())
    bad = 0
    for n in names:
        jpeg, log = got[n]
        if not jpeg:
            print(f'FAIL {n}: no picture on the card, see out/shot-{n}.log')
            bad += 1
            continue
        im = Image.open(io.BytesIO(jpeg))
        size = im.size
        thumb = Image.open(io.BytesIO(jpeg[0x41A0:0xA400])).convert('L')
        what, ok = looks(n, ycc(jpeg), plain, source, im.quantization, raw)
        ok = ok and size == (W, H) and thumb.size == (160, 120) and np.asarray(thumb).std() > 5 and 'misaligned' not in log
        bad += not ok
        print(f'{"ok  " if ok else "FAIL"} {n}: {size[0]}x{size[1]}, {len(jpeg)} bytes; {what}')
    raw.unlink()
    src.unlink(missing_ok=True)
    sys.exit(1 if bad else 0)


if __name__ == '__main__':
    main()
