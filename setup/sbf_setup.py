"""Sega Bass Fishing PC port - setup.

Builds a playable sbf.exe from the player's own disc:
  1. checks the disc is Sega Bass Fishing (USA, MK-51006 V1.000), unmodified
  2. copies the game program (1ST_READ.BIN) and save module out of it
  3. translates their SH-4 code to C (dcrecomp's static recompiler)
  4. compiles everything with the bundled Zig C compiler
  5. puts sbf.exe, the DLLs, settings.ini and a README in the output folder

Lines starting with "@@" are for the setup window: "@@STEP n/N text",
"@@PCT n", "@@DONE path", "@@FAIL message". Everything is also logged.

Run: python sbf_setup.py --disc <game.cue|game.gdi> --out <folder>
"""
import argparse
import concurrent.futures as cf
import hashlib
import os
import shutil
import subprocess
import sys
import time
import traceback

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)                       # the package folder
sys.path.insert(0, HERE)
import sbf_disc                                    # noqa: E402

SRC_DC = os.path.join(ROOT, 'source', 'dcrecomp')
SRC_SBF = os.path.join(ROOT, 'source', 'sbf')
DEPS = os.path.join(ROOT, 'deps')
ZIG = os.path.join(ROOT, 'tools', 'zig', 'zig.exe')
STEPS = 6
LOG = None


def log(msg):
    line = msg.rstrip('\n')
    print(line, flush=True)
    if LOG:
        LOG.write(line + '\n')
        LOG.flush()


def step(n, text):
    log('@@STEP %d/%d %s' % (n, STEPS, text))


def pct(p):
    log('@@PCT %d' % p)


class SetupError(Exception):
    pass


# ---------------------------------------------------------------- 1. disc
def check_disc(path):
    try:
        d = sbf_disc.open_disc(path)
    except sbf_disc.DiscError as e:
        raise SetupError(str(e))
    ip = sbf_disc.ip_header(d)
    log('Disc header: %s / %s / area %s / %s' % (ip['title'], ip['product'], ip['area'], ip['hardware']))
    if 'SEGA BASS FISHING' not in ip['title'] or 'MK-51006' not in ip['product']:
        raise SetupError("This isn't Sega Bass Fishing (USA).\nThe disc says: %s (%s)" % (ip['title'] or '?', ip['product'] or '?'))
    if 'V1.000' not in ip['product']:
        raise SetupError("This is Sega Bass Fishing, but version %s. Only the USA release, version 1.000, is supported." % ip['version'])

    want = {}
    for line in open(os.path.join(HERE, 'disc_manifest.txt')):
        if line.startswith('#') or not line.strip():
            continue
        name, size, sha = line.split()
        want[name] = (int(size), sha)
    files = sbf_disc.walk(d)
    have = {n: (l, s) for n, l, s in files}
    missing = sorted(set(want) - set(have))
    bad = []
    done = 0
    total = sum(v[0] for v in want.values())
    for name in sorted(want):
        if name not in have:
            continue
        lba, size = have[name]
        data = sbf_disc.read_file(d, lba, size)
        if size != want[name][0] or hashlib.sha1(data).hexdigest() != want[name][1]:
            bad.append(name)
        done += size
        pct(done * 100 // max(total, 1))
    extra = sorted(set(have) - set(want))
    log('Files on disc: %d, checked: %d, different: %d, missing: %d, extra: %d'
        % (len(have), len(want), len(bad), len(missing), len(extra)))
    if missing or bad or extra:
        detail = ', '.join((bad + missing + extra)[:6])
        raise SetupError("This disc image is Sega Bass Fishing (USA) but its files don't match the original release "
                         "(modified, patched or damaged): %s%s.\n\nUse a clean dump of the original disc."
                         % (detail, '...' if len(bad + missing + extra) > 6 else ''))
    return d


# ------------------------------------------------------- 2-3. extract, translate
def extract(d, out, work):
    have = {n: (l, s) for n, l, s in sbf_disc.walk(d)}
    os.makedirs(os.path.join(out, 'extracted'), exist_ok=True)
    os.makedirs(os.path.join(work, 'bin'), exist_ok=True)
    first = sbf_disc.read_file(d, *have['1ST_READ.BIN'])
    bup = sbf_disc.read_file(d, *have['BUPPGM.BIN'])
    # The game runs 1ST_READ.BIN; sbf.exe loads it from here at start-up.
    open(os.path.join(out, 'extracted', '1ST_READ.BIN'), 'wb').write(first)
    # The recompiler wants the code image from 0x8C020000 (1ST_READ is loaded at 0x8C010000).
    open(os.path.join(work, 'bin', 'GAME_8C020000.BIN'), 'wb').write(first[0x10000:])
    open(os.path.join(work, 'bin', 'BUPPGM_8C700000.BIN'), 'wb').write(bup)


def run(cmd, what, cwd=None):
    log('> ' + ' '.join('"%s"' % c if ' ' in c else c for c in cmd))
    p = subprocess.run(cmd, cwd=cwd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                       creationflags=getattr(subprocess, 'CREATE_NO_WINDOW', 0))
    text = p.stdout.decode('utf-8', 'replace')
    if LOG:
        LOG.write(text)
    if p.returncode != 0:
        tail = '\n'.join(text.strip().splitlines()[-12:])
        raise SetupError('%s failed (exit code %d):\n%s' % (what, p.returncode, tail))
    return text


def translate(work):
    py = sys.executable
    rc = os.path.join(SRC_DC, 'tools', 'static_recompile.py')
    src, inc = os.path.join(work, 'src', 'game'), os.path.join(work, 'include', 'game')
    for p in (src, inc):
        shutil.rmtree(p, ignore_errors=True)
        os.makedirs(p)
    run([py, '-I', rc, '--base', '0x8C020000', '--entries', os.path.join(SRC_SBF, 'entries.txt'),
         '--mids', os.path.join(SRC_SBF, 'mids.txt'), os.path.join(work, 'bin', 'GAME_8C020000.BIN'), src, inc],
        'Translating the game code')
    pct(60)
    run([py, '-I', rc, '--base', '0x8C700000', '--entries', os.path.join(SRC_SBF, 'bup_entries.txt'),
         '--module', 'bup', '--setjmp', '0x8C0BB060', os.path.join(work, 'bin', 'BUPPGM_8C700000.BIN'), src, inc],
        'Translating the save module')
    pct(80)
    make_stubs(src, inc)
    pct(100)


def make_stubs(src, inc):
    """Branches into data get an empty function (same as tools/generate_stubs.py)."""
    import re
    fre = re.compile(r'\bfunc_(8C[0-9A-Fa-f]{6})\b')
    hdr = os.path.join(inc, 'game_functions.h')
    declared = {('func_' + m.upper()) for m in fre.findall(open(hdr).read())}
    referenced, defined = set(), set()
    for f in os.listdir(src):
        if not (f.startswith('game_code_') or f == 'dispatch_table.c'):
            continue
        for line in open(os.path.join(src, f)):
            for m in fre.findall(line):
                referenced.add('func_' + m.upper())
            if f.startswith('game_code_') and line.startswith('void func_') and '{' in line:
                m = fre.search(line)
                if m:
                    defined.add('func_' + m.group(1).upper())
    undefined = sorted(referenced - defined)
    with open(os.path.join(src, 'game_stubs.c'), 'w') as o:
        o.write('#include "recompiler/sh4_cpu.h"\n#include "game/game_functions.h"\n\n')
        for fn in undefined:
            o.write('void %s(SH4CPU *cpu) { (void)cpu; }\n' % fn)
    undeclared = sorted(referenced - declared)
    if undeclared:
        h = open(hdr).read()
        i = h.rfind('#endif')
        h = h[:i] + ''.join('void %s(SH4CPU *cpu);\n' % fn for fn in undeclared) + h[i:]
        open(hdr, 'w').write(h)
    log('Stubs: %d, extra declarations: %d' % (len(undefined), len(undeclared)))


# ---------------------------------------------------------------- 4. compile
RUNTIME = ['src/recompiler/sh4_cpu.c', 'src/recompiler/sh4_task.c', 'src/hal/dc_hardware.c',
           'src/hal/dc_bios.c', 'src/hal/naomi_io.c', 'src/hal/arm7.c', 'src/hal/pvr2_ta.c',
           'src/hal/pvr2_render.c', 'src/hal/pvr2_tex.c', 'src/platform/platform_sdl2.c']


def compile_all(work, jobs):
    if not os.path.exists(ZIG):
        raise SetupError('The C compiler is missing (tools\\zig\\zig.exe). Unpack the whole download again.')
    obj = os.path.join(work, 'obj')
    os.makedirs(obj, exist_ok=True)
    cache = os.path.join(work, 'zig-cache')
    env = dict(os.environ, ZIG_GLOBAL_CACHE_DIR=cache, ZIG_LOCAL_CACHE_DIR=cache)
    common = ['-target', 'x86_64-windows-gnu', '-std=c11', '-fwrapv', '-fno-strict-aliasing',
              '-DHAS_SDL2', '-DHAS_OPENGL', '-DSDL_MAIN_HANDLED', '-D_CRT_SECURE_NO_WARNINGS',
              '-I' + os.path.join(SRC_DC, 'include'), '-I' + os.path.join(work, 'include'),
              '-I' + os.path.join(DEPS, 'include'), '-I' + os.path.join(DEPS, 'include', 'SDL2')]
    units = [(os.path.join(SRC_DC, r), ['-O2']) for r in RUNTIME]
    units.append((os.path.join(SRC_SBF, 'main.c'), ['-O2']))
    gen = os.path.join(work, 'src', 'game')
    for f in sorted(os.listdir(gen)):
        if f.endswith('.c'):
            units.append((os.path.join(gen, f), ['-O2', '-w']))
    # Biggest first, so the long ones don't finish last on their own.
    units.sort(key=lambda u: -os.path.getsize(u[0]))

    def one(u):
        src, flags = u
        o = os.path.join(obj, os.path.basename(src)[:-2] + '.o')
        cmd = [ZIG, 'cc'] + common + flags + ['-c', src, '-o', o]
        t = time.time()
        p = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, env=env,
                           creationflags=getattr(subprocess, 'CREATE_NO_WINDOW', 0))
        return src, o, p.returncode, p.stdout.decode('utf-8', 'replace'), time.time() - t

    objs, done = [], 0
    log('Compiling %d files with %d jobs' % (len(units), jobs))
    with cf.ThreadPoolExecutor(jobs) as ex:
        for src, o, rc, text, secs in ex.map(one, units):
            done += 1
            log('  %-28s %6.1f s%s' % (os.path.basename(src), secs, '' if rc == 0 else '  FAILED'))
            if text.strip() and LOG:
                LOG.write(text)
            if rc != 0:
                raise SetupError('Compiling %s failed:\n%s' % (os.path.basename(src), '\n'.join(text.strip().splitlines()[-12:])))
            objs.append(o)
            pct(done * 100 // len(units))
    return objs, env


def link(objs, env, out):
    exe = os.path.join(out, 'sbf.exe')
    run([ZIG, 'cc', '-target', 'x86_64-windows-gnu'] + objs +
        ['-o', exe, os.path.join(DEPS, 'lib', 'SDL2.lib'), os.path.join(DEPS, 'lib', 'glew32.lib'),
         '-lopengl32', '-ldbghelp', '-lwinmm', '-Wl,--stack,67108864'], 'Linking sbf.exe')
    for f in ('SDL2.dll', 'glew32.dll'):
        shutil.copy2(os.path.join(DEPS, 'bin', f), out)


# ---------------------------------------------------------------- 5. finish
def finish(out, track):
    ini = os.path.join(out, 'settings.ini')
    text = open(os.path.join(SRC_SBF, 'settings.ini')).read()
    lines = [l for l in text.splitlines() if not l.strip().startswith(('disc_path', 'disc_track'))]
    if os.path.exists(ini):
        # Keep the player's own choices from an earlier setup.
        old = {l.split('=')[0].strip(): l for l in open(ini).read().splitlines()
               if '=' in l and not l.lstrip().startswith(('#', ';'))}
        lines = [old.get(l.split('=')[0].strip(), l) if '=' in l and not l.lstrip().startswith(('#', ';')) else l
                 for l in lines]
        lines = [l for l in lines if not l.strip().startswith(('disc_path', 'disc_track'))]
    lines.append('')
    lines.append('# The disc\'s data track, written by Setup. Run Setup again if you move the disc image.')
    lines.append('disc_track = ' + track.replace('\\', '/'))
    open(ini, 'w').write('\n'.join(lines) + '\n')
    shutil.copy2(os.path.join(ROOT, 'PLAYING.txt'), os.path.join(out, 'README.txt'))


def main():
    global LOG
    ap = argparse.ArgumentParser()
    ap.add_argument('--disc', required=True)
    ap.add_argument('--out', required=True)
    ap.add_argument('--jobs', type=int, default=max(1, (os.cpu_count() or 2)))
    ap.add_argument('--check-only', action='store_true')
    a = ap.parse_args()
    out = os.path.abspath(a.out)
    os.makedirs(out, exist_ok=True)
    LOG = open(os.path.join(out, 'setup.log'), 'w', encoding='utf-8')
    work = os.path.join(out, 'build-work')
    t0 = time.time()
    try:
        log('Sega Bass Fishing PC port setup  (python %s)' % sys.version.split()[0])
        log('Disc: %s\nOutput: %s' % (a.disc, out))
        step(1, 'Checking the disc')
        d = check_disc(a.disc)
        track = d.hd_track().path
        if d.hd_track().sector_size != sbf_disc.RAW:
            raise SetupError('This dump stores 2048-byte sectors; the game needs a raw (2352-byte) dump.')
        if a.check_only:
            log('@@DONE disc ok')
            return 0
        step(2, 'Copying the game program from the disc')
        extract(d, out, work)
        d.close()
        step(3, 'Translating the game code to C')
        translate(work)
        step(4, 'Compiling (this is the long part)')
        objs, env = compile_all(work, a.jobs)
        step(5, 'Linking sbf.exe')
        link(objs, env, out)
        step(6, 'Finishing')
        finish(out, os.path.abspath(track))
        if not os.environ.get('SBF_KEEP_WORK'):
            shutil.rmtree(work, ignore_errors=True)
        log('Done in %.0f s' % (time.time() - t0))
        log('@@DONE ' + os.path.join(out, 'sbf.exe'))
        return 0
    except SetupError as e:
        log('@@FAIL ' + str(e).replace('\n', '\\n'))
        return 1
    except Exception as e:
        LOG.write(traceback.format_exc())
        log('@@FAIL Unexpected error: %s (details in setup.log)' % e)
        return 2


if __name__ == '__main__':
    sys.exit(main())
