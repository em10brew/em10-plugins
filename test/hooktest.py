#!/usr/bin/env python3
"""Run the loader's API 5 paths in em10emu: the focus request (FOCUSBKT's
on_shot, api->focus_step and the exec_focus.cgi hook) and the Flat Picture
Mode's fixed adjustments.

  python3 hooktest.py [focus] [flat]

Nothing here needs a lens, a picture or Wi-Fi, none of which em10emu has:
the loader's self-test words (loader.c selftest_cmd) stand in for a finished
picture and for the HTTP server's call, and FILEFGND, woken by closing the
Homebrew page, carries them out. What the lens task does with the request is
the firmware's own code; with no lens mounted its answer is an error status,
which is still the whole way there and back. Writes out/hook-*.log and
out/hook-*.png, prints what it checked and exits 1 on a mismatch.
Uses the newest patched/OLY_E_113_1400_adabitN.BIN unless EM10_BIN is set."""
import os, shutil, struct, subprocess, sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
BUILD = ROOT / 'plugins/build'
OUT = HERE / 'out'
TEXT = 0xBE8DA000          # 0xFF padding nothing uses in the emulator runs
sys.path.insert(0, str(ROOT / 'emu'))
from core import Core  # noqa: E402

HOMEBREW = 'm d d d d r d d d d d d o'.split()   # MENU > Setup > Homebrew
SYM = {l.split()[2]: int(l.split()[0], 16) for l in (BUILD / 'loader.sym').read_text().splitlines()}
ok = True


def check(what, got, want):
    global ok
    good = got == want
    ok &= good
    print(f'  {"ok  " if good else "FAIL"} {what}: {got!r}' + ('' if good else f', expected {want!r}'))


def run(name, keys, pokes, plugins, settings, load=None):
    """keys: [(seconds, key)], pokes: [(seconds, symbol or address, value)]"""
    sd = OUT / f'hook-{name}-sd'
    shutil.rmtree(sd, ignore_errors=True)
    (sd / 'PLUGINS').mkdir(parents=True)
    for p in plugins:
        shutil.copy(BUILD / f'{p}.EMP', sd / 'PLUGINS')
    (sd / 'PLUGINS/LOAD.TXT').write_text(''.join(f'{p}.EMP\r\n' for p in plugins))
    (sd / 'PLUGINS/SETTINGS.TXT').write_text(''.join(f'{s}\r\n' for s in settings))
    script = OUT / f'hook-{name}.txt'
    script.write_text('10 :\n' + ''.join(f'{t:.1f} app key {k}\n' for t, k in keys))
    env = dict(os.environ, EMU_SD=str(sd), EMU_MISALIGN='stop')
    if pokes:
        env['EMU_POKE'] = ','.join(f'{(SYM[a] if isinstance(a, str) else a):08x}={v & 0xffffffff:x}@{t}' for t, a, v in pokes)
    if load:
        env['EMU_LOAD'] = load
    fw = os.environ.get('EM10_BIN') or max((ROOT / 'patched').glob('OLY_E_113_1400_adabit*.BIN'),
                                           key=lambda p: int(p.stem.rsplit('adabit', 1)[1] or 0))
    core = OUT / f'hook-{name}.core'
    end = max(t for t, _ in keys) + 4
    r = subprocess.run([ROOT / 'emu/em10emu', '-s', f'{end:.1f}', '-i', script, '-m', core, '-N',
                        ROOT / 'emu-state/nand.img', ROOT / 'patched/OLY_E_113_1400.dissected', fw],
                       env=env, capture_output=True, text=True, errors='replace')
    (OUT / f'hook-{name}.log').write_text(r.stdout + r.stderr)
    subprocess.run([sys.executable, ROOT / 'emu/shot.py', core, OUT / f'hook-{name}.png'], check=True)
    log = sd / 'PLUGINS/PLUGINS.LOG'
    print(f'{name}: {Path(fw).name}, emulator exit {r.returncode}')
    check('no misaligned access', 'misaligned' in r.stdout + r.stderr, False)
    return Core(core), log.read_text(errors='replace') if log.exists() else ''


def s32(c, addr):
    return struct.unpack('<i', struct.pack('<I', c.u32(addr)))[0]


def focus():
    reqs = [b'exec_focus.cgi?move=-7 HTTP/1.1\r\n', b'/exec_focus.cgi?com=x&move=12', b'get_nothing.cgi?move=3']
    blob = b''.join(r.ljust(0x40, b'\0') for r in reqs)
    (OUT / 'hook-focus.bin').write_bytes(blob)
    # each command is poked in, then MENU closes the Homebrew page (one file
    # request, so one pass of FILEFGND's loop head) and OK opens it again
    cmds = [(1, 0)] * 5 + [(3, TEXT), (3, TEXT + 0x40), (3, TEXT + 0x80), (2, 5)]
    t = 10.5
    keys = []
    for k in HOMEBREW:
        keys.append((t, k))
        t += 1
    pokes = []
    for cmd, arg in cmds:
        pokes += [(t, '_selftest_arg', arg)] * bool(arg) + [(t, '_selftest_cmd', cmd)]   # EMU_POKE takes 16
        keys += [(t + 0.5, 'm'), (t + 1.5, 'o')]
        t += 2.5                                        # the GUI stops taking keys near 55 s
    keys += [(t, 'm'), (t + 1, 'o'), (t + 2, 'm')]      # the last answers into the log
    c, log = run('focus', keys, pokes, ['FOCUSBKT'],
                 ['FOCUSBKT FcsBkt=Plus', 'FOCUSBKT Step=20', 'FOCUSBKT Shots=5'],
                 load=f'{OUT / "hook-focus.bin"}@{TEXT:08x}')
    print(log)
    check('commands run', c.u32(SYM['_selftest_cmds']), len(cmds))
    # the five pictures of a 5-shot series: four steps of 20, then back by 80; then focus_step(5)
    check('pulses asked for by plugins', s32(c, SYM['_focus_want']), 5)
    check('pulses asked for by the CGI', s32(c, SYM['_focus_want'] + 4), 5)
    check('passed on', (s32(c, SYM['_focus_sent']), s32(c, SYM['_focus_sent'] + 4)), (5, 5))
    check('CGI hook answers', [l.split('-> ')[1] for l in log.splitlines() if l.startswith('selftest 3')], ['1', '1', '0'])
    moves = [l.split(':')[0].split()[1] for l in log.splitlines() if l.startswith('focus ')]
    check('moves handed to the lens task', moves, ['20', '20', '20', '20', '-80', '-7', '12', '5'])
    check('answers from the lens task', c.u32(SYM['_focus_answers']), 8)


def flat():
    # MENU > Shooting Menu 1 > Picture Mode; three Ups from Natural wrap to
    # the last entry, Flat. The emulator's menu takes no keys after a Picture
    # Mode change, so nothing gets the log written: the loader's own record
    # of the mode-change notify is read from the core instead.
    t, keys = 10.5, []
    for k in 'm r d o u u u'.split():
        keys.append((t, k))
        t += 1
    keys.append((t + 3, 'o'))
    c, log = run('flat', keys, [], ['FLAT'], ['FLAT FlatCol=-25%'])
    check('property 0x2A5', c.u32(0x609B8164) >> 8 & 0xff, 0x19)
    check('seen by the loader', c.u32(SYM['_mode_seen']), 0x19)
    check('contrast, sharpness, saturation, tone', [s32(c, SYM['_mode_adj'] + 4 * i) for i in range(4)], [-2, -2, -2, 0])


which = sys.argv[1:] or ['focus', 'flat']
OUT.mkdir(exist_ok=True)
if 'focus' in which:
    focus()
if 'flat' in which:
    flat()
sys.exit(0 if ok else 1)
