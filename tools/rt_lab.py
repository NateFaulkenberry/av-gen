#!/usr/bin/env python3
"""The Ray Tracing Lab's runner (ADR-2257). Renders each case of tests/fixtures/labs/raytracing/cases.json through the
three renderers and checks what the case expects.

    tools/rt_lab.py run   --out <dir> [--cases 1,2,16] [--avgen build/release/src/avgen]
    tools/rt_lab.py check --out <dir> [--cases ...]        # re-check renders already in <dir>
    tools/rt_lab.py list

Arms, per case (cases.json `rt.arms`, default all three):
  traced  avgen --pathtrace <out>/traced.exr --pt-aovs        CPU only, niced, no GPU lock
  raster  avgen --render <out>/raster --format exr --aov ...  under tools/gpu-lock.sh
  hybrid  avgen --hybrid <out>/hybrid --format exr --aov ...  inside a FIFO gpu-lock.sh hold (its in-process lock
                                                             does not join the ticket queue)

Every GPU arm runs with AVGEN_AGENT (default rt-lab) and AVGEN_GPU_LOCK_TIMEOUT (default 86400). Each case writes
<out>/<case>/result.json -- the numbers, the threshold and pass or fail -- and the run ends with a table and exit 0
only when every check passed. Images stay in <out>; nothing here is committed.
"""
import argparse
import json
import math
import os
import struct
import subprocess
import sys
import zlib

import numpy as np

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
LAB = os.path.join(ROOT, 'tests', 'fixtures', 'labs', 'raytracing')
PICK_BITS = 14
PROCEDURAL = 1 << PICK_BITS  # scene::PickSpace::Procedural


# ---- EXR (scanline, NONE/ZIPS/ZIP, half/float/uint), the channels AV Gen writes ---------------------------------

def read_exr(path):
    d = open(path, 'rb').read()
    if struct.unpack_from('<I', d, 0)[0] != 20000630:
        raise ValueError(path + ': not an EXR')
    p = 8
    attrs = {}
    while d[p] != 0:
        e = d.index(b'\0', p); name = d[p:e].decode(); p = e + 1
        e = d.index(b'\0', p); atype = d[p:e].decode(); p = e + 1
        size, = struct.unpack_from('<i', d, p); p += 4
        attrs[name] = (atype, d[p:p + size]); p += size
    p += 1
    chans = []
    body = attrs['channels'][1]; q = 0
    while body[q] != 0:
        e = body.index(b'\0', q); cname = body[q:e].decode(); q = e + 1
        ptype, = struct.unpack_from('<i', body, q); q += 16
        chans.append((cname, ptype))
    x0, y0, x1, y1 = struct.unpack_from('<iiii', attrs['dataWindow'][1], 0)
    w, h = x1 - x0 + 1, y1 - y0 + 1
    comp = attrs['compression'][1][0]
    rpb = {0: 1, 2: 1, 3: 16}[comp]
    nb = (h + rpb - 1) // rpb
    offs = struct.unpack_from('<%dQ' % nb, d, p)
    out = {c: np.zeros((h, w), np.float32) for c, _ in chans}
    for off in offs:
        y, size = struct.unpack_from('<ii', d, off)
        block = d[off + 8: off + 8 + size]
        rows = min(rpb, h - (y - y0))
        expected = sum(w * rows * (2 if t == 1 else 4) for _, t in chans)
        if len(block) == expected:
            data = block
        else:
            raw = np.frombuffer(zlib.decompress(block), np.uint8).astype(np.int64)
            t = (np.cumsum(raw - 128 * (np.arange(len(raw)) > 0)) & 0xFF).astype(np.uint8)
            half = (len(t) + 1) // 2
            o = np.empty_like(t); o[0::2] = t[:half]; o[1::2] = t[half:]
            data = o.tobytes()
        k = 0
        for r in range(rows):
            yy = y - y0 + r
            for cname, pt in chans:
                if pt == 1:
                    out[cname][yy] = np.frombuffer(data, np.float16, w, k).astype(np.float32); k += 2 * w
                elif pt == 2:
                    out[cname][yy] = np.frombuffer(data, np.float32, w, k); k += 4 * w
                else:
                    out[cname][yy] = np.frombuffer(data, np.uint32, w, k).astype(np.float32); k += 4 * w
    return out


def lum(rgb):
    return 0.2126 * rgb[..., 0] + 0.7152 * rgb[..., 1] + 0.0722 * rgb[..., 2]


def ssim(a, b, k=8):
    """Mean SSIM of two luminance images over k x k blocks (Wang et al. 2004 constants, dynamic range from b)."""
    L = max(float(b.max()), 1e-6)
    c1, c2 = (0.01 * L) ** 2, (0.03 * L) ** 2
    h, w = (a.shape[0] // k) * k, (a.shape[1] // k) * k
    A = a[:h, :w].reshape(h // k, k, w // k, k)
    B = b[:h, :w].reshape(h // k, k, w // k, k)
    ma, mb = A.mean((1, 3)), B.mean((1, 3))
    va, vb = A.var((1, 3)), B.var((1, 3))
    cov = ((A - ma[:, None, :, None]) * (B - mb[:, None, :, None])).mean((1, 3))
    s = ((2 * ma * mb + c1) * (2 * cov + c2)) / ((ma ** 2 + mb ** 2 + c1) * (va + vb + c2))
    return float(s.mean())


class Frames:
    """The three renders of one case, read on demand."""

    def __init__(self, d):
        self.d = d
        self._cache = {}

    def _get(self, key, fn):
        if key not in self._cache:
            self._cache[key] = fn()
        return self._cache[key]

    def traced(self):
        def load():
            ch = read_exr(os.path.join(self.d, 'traced.exr'))
            rgb = np.stack([ch['R'], ch['G'], ch['B']], -1)
            emission = np.stack([ch['emission.R'], ch['emission.G'], ch['emission.B']], -1)
            return {'rgb': rgb, 'depth': ch['depth.Z'], 'id': ch['id.X'], 'emission': emission}
        return self._get('traced', load)

    def gpu(self, arm):
        def load():
            base = os.path.join(self.d, arm, 'frame_000000')
            ch = read_exr(base + '.exr')
            out = {'rgb': np.stack([ch['R'], ch['G'], ch['B']], -1)}
            for aov in ('depth', 'id', 'emission'):
                f = '%s.%s.exr' % (base, aov)
                if os.path.exists(f):
                    a = read_exr(f)
                    if aov == 'emission':
                        out[aov] = np.stack([a['R'], a['G'], a['B']], -1)
                    else:
                        out[aov] = a['R']
            # The raster's depth target holds 1e7 where nothing was drawn; its id is packIds(object, material).
            if 'depth' in out:
                out['depth'] = np.where(out['depth'] > 1e6, -1.0, out['depth'])
            if 'id' in out:
                out['id'] = np.mod(out['id'], 65536.0)
                # The identifier target clears to 0, which is also entity 0's id: where nothing was drawn, no id.
                if 'depth' in out:
                    out['id'] = np.where(out['depth'] > 0, out['id'], -1.0)
            return out
        return self._get(arm, load)


def mask_of(ids, pick):
    return np.abs(ids - pick) < 0.5


# ---- the checks ----------------------------------------------------------------------------------------------------
# Each returns a list of (name, value, threshold-text, passed).

def depth_agreement(f, a='raster', b='traced', within=0.01, need=0.99, solo=0.005):
    ra = f.gpu(a)['depth'] if a != 'traced' else f.traced()['depth']
    tb = f.traced()['depth'] if b == 'traced' else f.gpu(b)['depth']
    ha, hb = ra > 0, tb > 0
    both = ha & hb
    rel = np.abs(ra - tb) / np.maximum(ra, 1e-6)
    agree = (rel[both] <= within).mean() if both.any() else 0.0
    n = ra.size
    return [('both-hit within %g%%' % (within * 100), agree, '>= %g' % need, agree >= need),
            ('%s-only share' % a, (ha & ~hb).sum() / n, '<= %g' % solo, (ha & ~hb).sum() / n <= solo),
            ('%s-only share' % b, (hb & ~ha).sum() / n, '<= %g' % solo, (hb & ~ha).sum() / n <= solo)]


def region_luminance(f, pick, a, b, tol, source='rgb'):
    fa = f.traced() if a == 'traced' else f.gpu(a)
    fb = f.traced() if b == 'traced' else f.gpu(b)
    m = mask_of(fa['id'], pick) & mask_of(fb['id'], pick)
    if not m.any():
        return [('object %d visible in both' % pick, 0, '> 0 px', False)]
    la, lb = lum(fa[source])[m].mean(), lum(fb[source])[m].mean()
    r = lb / max(la, 1e-9) - 1.0
    return [('object %d %s %s/%s - 1' % (pick, source, b, a), r, '|.| <= %g' % tol, abs(r) <= tol)]


def check_01(f):
    t = f.traced()
    peaks, widths = [], []
    for i in range(7):  # the metal row: no diffuse, so a sphere's brightest texels are its lamp highlight
        l = lum(t['rgb'])[mask_of(t['id'], PROCEDURAL + 5 + 2 * i)]
        peaks.append(float(l.max()))
        widths.append(int((l > 0.25 * l.max()).sum()))
    falls = all(peaks[k + 1] <= peaks[k] for k in range(6))
    widens = all(widths[k + 1] >= widths[k] for k in range(6))
    return [('metal highlight peak, roughness 0 -> 1', [round(p, 3) for p in peaks], 'non-increasing', falls),
            ('metal highlight width (px above 25% of peak)', widths, 'non-decreasing', widens)] + \
        depth_agreement(f, within=0.01, need=0.98, solo=0.01)


def check_02(f):
    t = f.traced()
    out = []
    for name, pick, lo, hi in (('white dielectric', PROCEDURAL + 0, 0.9, 1.70), ('white metal', PROCEDURAL + 1, 0.8, 1.02)):
        m = mask_of(t['id'], pick)
        v = float(lum(t['rgb'])[m].mean())
        out.append(('%s mean radiance in a white furnace' % name, v, '[%g, %g]' % (lo, hi), lo <= v <= hi))
    return out


def check_03(f):
    t = f.traced()
    o = read_exr(os.path.join(f.d, 'traced-open.exr'))
    lo = lum(np.stack([o['R'], o['G'], o['B']], -1))
    ratio = lum(t['rgb']) / np.maximum(lo, 1e-9)
    h, w = ratio.shape
    row = ratio[h // 2, w // 2:]
    start = int(np.argmax(row < 0.05))          # the umbra, past the occluder's own (lit) top
    ramp = row[start:]
    i10 = int(np.argmax(ramp > 0.1))
    i90 = int(np.argmax(ramp > 0.9))
    # metres per pixel on the ground: camera 12 m up, 30 degree vertical field of view, square pixels
    mpp = 2.0 * 12.0 * math.tan(math.radians(15.0)) / h
    measured = (i90 - i10) * mpp
    analytic = 0.8 * 1.0 * (1.0 / 3.0)  # the 10-90% part of a linear ramp across L * h / (H - h)
    r = measured / analytic - 1.0
    return [('penumbra 10-90%% width (m), analytic %.3f' % analytic, measured, '|rel| <= 0.15', abs(r) <= 0.15)]


def check_04(f):
    return region_luminance(f, PROCEDURAL + 0, 'raster', 'hybrid', 0.10)


def check_05(f):
    t = f.traced()
    back = mask_of(t['id'], PROCEDURAL + 2)
    h, w = back.shape
    xs = np.tile(np.arange(w), (h, 1))
    cols = xs[back]
    lo, hi = np.percentile(cols, 10), np.percentile(cols, 90)
    left, right = back & (xs <= lo), back & (xs >= hi)
    rl = t['rgb'][left].mean(0)
    rr = t['rgb'][right].mean(0)
    return [('back wall near the red wall, R/G', float(rl[0] / rl[1]), '>= 1.10', rl[0] / rl[1] >= 1.10),
            ('back wall near the green wall, G/R', float(rr[1] / rr[0]), '>= 1.10', rr[1] / rr[0] >= 1.10)]


def check_06(f):
    return depth_agreement(f)


def check_07(f):
    # The emissive quad is the glTF's second node: entity 2 (the ground procedural is not an entity).
    return region_luminance(f, 1, 'raster', 'traced', 0.05, 'emission')


def check_08(f):
    t = f.traced()
    out = []
    for name, pick in (('mirrored box', PROCEDURAL + 1), ('card seen from behind', PROCEDURAL + 2),
                       ('stretched sphere', PROCEDURAL + 3)):
        m = mask_of(t['id'], pick)
        l = lum(t['rgb'])[m]
        black = float((l < 0.01 * max(l.mean(), 1e-9)).mean()) if m.any() else 1.0
        out.append(('%s: black share' % name, black, '<= 0.02', black <= 0.02))
    return out


def check_09(f):
    return region_luminance(f, PROCEDURAL + 0, 'raster', 'hybrid', 0.10)


def check_10(f):
    log = open(os.path.join(f.d, 'traced.log')).read()
    hlog = open(os.path.join(f.d, 'hybrid.log')).read()
    t, r = f.gpu('hybrid'), f.gpu('raster')  # the hybrid's ids are the trace's, with the blended pane passed through
    leaves = lambda ids: (ids >= -0.5) & (ids < 2.5)  # entities 0..2: the leaf cards (3 is the blended pane)
    lt, lr = leaves(t['id']).sum(), leaves(r['id']).sum()
    cov = lt / max(lr, 1) - 1.0
    return [('leaf coverage hybrid (traced ids)/raster - 1', cov, '|.| <= 0.02', abs(cov) <= 0.02),
            ('trace reports alpha-masked as full', 'alpha-masked material' in log and '[full       ] alpha-masked' in log,
             'True', '[full       ] alpha-masked' in log),
            ('hybrid reports the blended pane composited', '[composited ] raster-owned surface' in hlog, 'True',
             '[composited ] raster-owned surface' in hlog)]


def check_11(f):
    return depth_agreement(f, within=0.01, need=0.98, solo=0.01)


def check_12(f):
    a = open(os.path.join(f.d, 'sequence.log')).read()
    b = open(os.path.join(f.d, 'sequence-rebuild.log')).read()
    ha = [l.split('sequence hash')[-1].strip() for l in a.splitlines() if 'sequence hash' in l]
    hb = [l.split('sequence hash')[-1].strip() for l in b.splitlines() if 'sequence hash' in l]
    same = bool(ha) and ha == hb
    return [('traced range: BVH reuse vs rebuild, sequence hash', (ha[-1] if ha else None), 'identical', same)]


def check_13(f):
    def img(name):
        ch = read_exr(os.path.join(f.d, name))
        return lum(np.stack([ch[c] for c in 'RGB'], -1))
    ref = img('spp256.exr')
    xs, ys = [], []
    for spp in (4, 16, 64):
        xs.append(math.log(spp))
        ys.append(math.log(math.sqrt(float(np.mean((img('spp%d.exr' % spp) - ref) ** 2)))))
    slope = float(np.polyfit(xs, ys, 1)[0])
    out = [('log RMSE vs log spp (against 256 spp)', slope, '-0.5 +/- 0.15', abs(slope + 0.5) <= 0.15)]
    # ADR-2259: the denoised arm, when the run asked for it (--denoise; a build with OIDN)
    if os.path.exists(os.path.join(f.d, 'spp16-denoised.exr')):
        ref1k = img('spp1024.exr')
        raw = ssim(img('spp16.exr'), ref1k)
        den = ssim(img('spp16-denoised.exr'), ref1k)
        out.append(('SSIM vs 1,024 spp: 16 spp raw %.3f, denoised' % raw, den, '>= 0.95', den >= 0.95))
    return out


def check_14(f):
    r, hy = f.gpu('raster'), f.gpu('hybrid')
    tower = mask_of(r['id'], PROCEDURAL + 0)
    htower = mask_of(hy['id'], PROCEDURAL + 0)
    flips = tower ^ htower
    shift = lambda m, dy, dx: np.roll(np.roll(m, dy, 0), dx, 1)
    grow, shrink = tower.copy(), tower.copy()
    for dy in (-2, -1, 0, 1, 2):
        for dx in (-2, -1, 0, 1, 2):
            grow |= shift(tower, dy, dx)
            shrink &= shift(tower, dy, dx)
    # A halo is a difference in the band that is NOT a silhouette pixel decided the other way: the raster tests a
    # pixel's centre, the hybrid takes the majority of its samples (ADR-2256), and a pixel the edge halves can go
    # either way. Those flips are counted on their own.
    band = grow & ~shrink & ~flips
    lr, lh = lum(r['rgb'])[band], lum(hy['rgb'])[band]
    err = float(np.abs(lh - lr).mean() / max(lr.mean(), 1e-9))
    ierr = float(np.abs(lum(hy['rgb'])[shrink] - lum(r['rgb'])[shrink]).mean() / max(lum(r['rgb'])[shrink].mean(), 1e-9))
    share = float(flips.sum() / max(tower.sum(), 1))
    return [('edge band (silhouette flips excluded) |hybrid - raster| / raster', err, '< 0.02', err < 0.02),
            ('silhouette pixels decided differently / tower pixels', share, '<= 0.005', share <= 0.005),
            ('tower interior |hybrid - raster| / raster', ierr, '< 0.01', ierr < 0.01)]


def check_15(f):
    t, r = f.traced(), f.gpu('raster')
    win = mask_of(t['id'], PROCEDURAL + 1) & mask_of(r['id'], PROCEDURAL + 1)
    lt = lum(t['emission'])[win] > 0.05
    lr = lum(r['emission'])[win] > 0.05
    agree = float((lt == lr).mean()) if win.any() else 0.0
    return [('window lit/dark agreement', agree, '>= 0.98', agree >= 0.98),
            ('windows lit (traced / raster)', '%.3f / %.3f' % (lt.mean(), lr.mean()), 'both > 0', lt.any() and lr.any())]


def check_16(f):
    r, hy = f.gpu('raster'), f.gpu('hybrid')
    out = []
    for i, d in enumerate((10, 40, 120, 300, 700, 1200, 2000)):
        m = mask_of(r['id'], PROCEDURAL + i) & mask_of(hy['id'], PROCEDURAL + i)
        if not m.any():
            out.append(('slab at %d m visible' % d, 0, '> 0 px', False))
            continue
        lr, lh = lum(r['rgb'])[m].mean(), lum(hy['rgb'])[m].mean()
        e = lh / max(lr, 1e-9) - 1.0
        out.append(('slab at %d m: hybrid/raster - 1' % d, float(e), '|.| <= 0.03', abs(e) <= 0.03))
    return out


CHECKS = {i: globals()['check_%02d' % i] for i in range(1, 17)}


# ---- running -------------------------------------------------------------------------------------------------------

def run(cmd, log, env=None, nice=False):
    full = (['nice', '-n', '10'] if nice else []) + cmd
    with open(log, 'w') as f:
        f.write('$ ' + ' '.join(full) + '\n')
        f.flush()
        rc = subprocess.call(full, stdout=f, stderr=subprocess.STDOUT, cwd=ROOT, env=env)
        f.write('exit=%d\n' % rc)
    return rc


def render_case(c, out, avgen, only=None, held=False, denoise=False, threads=4):
    rt = c.get('rt', {})
    d = os.path.join(out, '%02d' % c['number'])
    os.makedirs(d, exist_ok=True)
    project = os.path.join(ROOT, c['fixture'])
    t = c['timeSeconds']
    size = '%dx%d' % (c['size'][0], c['size'][1])
    fps = c.get('fps', 30.0)
    rng = '%.6f:%.6f' % (t, t + 0.5 / fps)
    env = dict(os.environ)
    env.setdefault('AVGEN_AGENT', 'rt-lab')
    env.setdefault('AVGEN_GPU_LOCK_TIMEOUT', '86400')
    lock = os.path.join(ROOT, 'tools', 'gpu-lock.sh')
    arms = rt.get('arms', ['traced', 'raster', 'hybrid'])
    extra = [x for x in ('sequence', 'samples') if (c['number'] == 12 and x == 'sequence') or
             (c['number'] == 13 and x == 'samples')]
    if only is not None:
        arms = [x for x in arms if x in only]
        extra = [x for x in extra if 'traced' in only]
    # --held: the caller holds the GPU lock (a gpu-lock.sh hold around the whole run); gpu-lock.sh is not re-entrant
    wrap = [] if held else [lock]
    spp = ([] if 'spp' not in rt else ['--pt-samples', str(rt['spp'])]) + ['--pt-threads', str(threads)]
    rcs = {}
    if 'traced' in arms:
        rcs['traced'] = run([avgen, '--project', project, '--pathtrace', os.path.join(d, 'traced.exr'), '--pt-seconds',
                             str(t), '--size', size, '--pt-aovs'] + spp, os.path.join(d, 'traced.log'), env, nice=True)
    aovs = ['--aov', 'depth,id,emission']
    if 'raster' in arms:
        rcs['raster'] = run(wrap + [avgen, '--project', project, '--render', os.path.join(d, 'raster'), '--format', 'exr',
                             '--range', rng, '--size', size, '--fps', str(fps)] + aovs, os.path.join(d, 'raster.log'), env)
    if 'hybrid' in arms:
        # the coordinator's interim rule: an in-process GPU lock runs only inside a FIFO hold, so the hybrid is wrapped
        rcs['hybrid'] = run(wrap + [avgen, '--project', project, '--hybrid', os.path.join(d, 'hybrid'), '--format', 'exr',
                             '--pt-seconds', str(t), '--size', size, '--fps', str(fps)] + spp + aovs,
                            os.path.join(d, 'hybrid.log'), env, nice=True)
    if c['number'] == 3 and (only is None or 'traced' in only):
        rcs['traced-open'] = run([avgen, '--project', project.replace('project.json', 'project-open.json'), '--pathtrace',
                                  os.path.join(d, 'traced-open.exr'), '--pt-seconds', str(t), '--size', size] + spp,
                                 os.path.join(d, 'traced-open.log'), env, nice=True)
    if 'sequence' in extra:
        seq = [avgen, '--project', project, '--pathtrace', os.path.join(d, 'seq'), '--range', '0:1', '--fps', '10',
               '--size', size, '--pt-samples', '4', '--pt-threads', str(threads)]
        rcs['sequence'] = run(seq, os.path.join(d, 'sequence.log'), env, nice=True)
        rcs['sequence-rebuild'] = run(seq[:4] + [os.path.join(d, 'seq-rebuild')] + seq[5:] + ['--pt-rebuild-bvh'],
                                      os.path.join(d, 'sequence-rebuild.log'), env, nice=True)
    if 'samples' in extra and denoise:
        rcs['spp16-denoised'] = run([avgen, '--project', project, '--pathtrace', os.path.join(d, 'spp16-denoised.exr'),
                                     '--pt-seconds', str(t), '--size', size, '--pt-samples', '16', '--pt-denoise', '--pt-threads', str(threads)],
                                    os.path.join(d, 'spp16-denoised.log'), env, nice=True)
        rcs['spp1024'] = run([avgen, '--project', project, '--pathtrace', os.path.join(d, 'spp1024.exr'),
                              '--pt-seconds', str(t), '--size', size, '--pt-samples', '1024', '--pt-threads', str(threads)],
                             os.path.join(d, 'spp1024.log'), env, nice=True)
    if 'samples' in extra:
        for s in (4, 16, 64, 256):
            rcs['spp%d' % s] = run([avgen, '--project', project, '--pathtrace', os.path.join(d, 'spp%d.exr' % s),
                                    '--pt-seconds', str(t), '--size', size, '--pt-samples', str(s), '--pt-threads', str(threads)],
                                   os.path.join(d, 'spp%d.log' % s), env, nice=True)
    return rcs


def check_case(c, out):
    d = os.path.join(out, '%02d' % c['number'])
    try:
        rows = CHECKS[c['number']](Frames(d))
        error = None
    except Exception as e:  # a missing render or arm is a failure with its reason, not a crash of the run
        rows, error = [], '%s: %s' % (type(e).__name__, e)
    ok = error is None and bool(rows) and all(r[3] for r in rows)
    result = {'case': c['number'], 'title': c['title'], 'passed': ok, 'error': error,
              'checks': [{'name': r[0], 'value': r[1] if not isinstance(r[1], (np.floating, np.bool_)) else r[1].item(),
                          'threshold': r[2], 'passed': bool(r[3])} for r in rows]}
    with open(os.path.join(d, 'result.json'), 'w') as f:
        json.dump(result, f, indent=1, default=str)
    return result


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('cmd', choices=['run', 'check', 'list'])
    ap.add_argument('--out', default='rt-lab-out')
    ap.add_argument('--cases', default='')
    ap.add_argument('--avgen', default=os.path.join(ROOT, 'build', 'release', 'src', 'avgen'))
    ap.add_argument('--arms', default='', help='only these arms (traced,raster,hybrid); traced includes 12/13 extras')
    ap.add_argument('--pt-threads', type=int, default=4, help='trace threads (the coordinator caps unlocked traces at 4)')
    ap.add_argument('--denoise', action='store_true', help='case 13 also traces 16 spp denoised and a 1,024 spp reference '
                    '(a build with -DAVGEN_PATHTRACE_DENOISE=ON)')
    ap.add_argument('--held', action='store_true', help='the caller holds the GPU lock: do not wrap in gpu-lock.sh')
    a = ap.parse_args()
    cases = json.load(open(os.path.join(LAB, 'cases.json')))['cases']
    if a.cases:
        want = {int(x) for x in a.cases.split(',')}
        cases = [c for c in cases if c['number'] in want]
    if a.cmd == 'list':
        for c in cases:
            print('%2d  %s' % (c['number'], c['title']))
        return 0
    os.makedirs(a.out, exist_ok=True)
    results = []
    for c in cases:
        if a.cmd == 'run':
            rcs = render_case(c, a.out, a.avgen, set(a.arms.split(',')) if a.arms else None, a.held, a.denoise, a.pt_threads)
            print('case %2d rendered: %s' % (c['number'], rcs), flush=True)
        results.append(check_case(c, a.out))
    print()
    for r in results:
        print('%-4s %2d  %s%s' % ('PASS' if r['passed'] else 'FAIL', r['case'], r['title'],
                                  '  (' + r['error'] + ')' if r['error'] else ''))
        for k in r['checks']:
            print('        %-4s %s = %s  (%s)' % ('ok' if k['passed'] else 'NO', k['name'], k['value'], k['threshold']))
    with open(os.path.join(a.out, 'summary.json'), 'w') as f:
        json.dump(results, f, indent=1, default=str)
    return 0 if all(r['passed'] for r in results) else 1


if __name__ == '__main__':
    sys.exit(main())
