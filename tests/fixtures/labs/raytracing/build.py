#!/usr/bin/env python3
"""The Ray Tracing Lab's fixtures (ADR-2257): one small project per case, procedural or generated here, no third-party
asset. Every file this writes is committed; `build.py --check` rebuilds into a temporary folder and fails on any byte
that differs, so a fixture cannot drift from the recipe that documents it.

    python3 tests/fixtures/labs/raytracing/build.py            # write the fixtures
    python3 tests/fixtures/labs/raytracing/build.py --check    # verify the committed fixtures byte for byte

Each case folder holds `scene.json` (avgen-scene) and `project.json` (avgen-project: the scene, the four default
audio routes stopped, the render and pathtrace blocks). Generated media (textures, an HDR map, two glTF files) live in
`media/`. `cases.json` (hand-written) names each fixture, its camera and second, what it expects and how
`tools/rt_lab.py` checks it.
"""
import base64
import filecmp
import json
import math
import os
import shutil
import struct
import sys
import tempfile
import zlib

HERE = os.path.dirname(os.path.abspath(__file__))
SIZE = [480, 270]


# ---- small writers -------------------------------------------------------------------------------------------------

def dump(path, obj):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, 'w') as f:
        json.dump(obj, f, indent=1)
        f.write('\n')


def png(path, w, h, pixel, alpha=False):
    """A deterministic PNG (no PIL: zlib level 9, filter 0), `pixel(x, y)` -> (r, g, b[, a]) bytes."""
    rows = bytearray()
    for y in range(h):
        rows.append(0)
        for x in range(w):
            p = pixel(x, y)
            rows.extend(p[:4] if alpha else p[:3])
    def chunk(tag, data):
        return struct.pack('>I', len(data)) + tag + data + struct.pack('>I', zlib.crc32(tag + data) & 0xffffffff)
    ihdr = struct.pack('>IIBBBBB', w, h, 8, 6 if alpha else 2, 0, 0, 0)
    data = b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', ihdr) + chunk(b'IDAT', zlib.compress(bytes(rows), 9)) + chunk(b'IEND', b'')
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, 'wb') as f:
        f.write(data)


def rgbe(path, w, h, radiance):
    """A Radiance .hdr (uncompressed RGBE scanlines), `radiance(u, v)` -> linear (r, g, b)."""
    out = bytearray(b'#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n\n' + ('-Y %d +X %d\n' % (h, w)).encode())
    for y in range(h):
        for x in range(w):
            r, g, b = radiance((x + 0.5) / w, (y + 0.5) / h)
            m = max(r, g, b)
            if m < 1e-32:
                out.extend(b'\0\0\0\0')
                continue
            e = math.frexp(m)[1]
            s = 256.0 / (2.0 ** e)
            out.extend(bytes([min(255, int(r * s)), min(255, int(g * s)), min(255, int(b * s)), e + 128]))
    with open(path, 'wb') as f:
        f.write(bytes(out))


def gltf(path, meshes, nodes, images=(), materials=(), skins=(), animations=(), extra_buffers=b''):
    """A minimal glTF 2.0 with one embedded buffer. `meshes` items: dict(positions, normals, uvs, indices, material,
    joints=None, weights=None). Accessor bookkeeping is done here so the callers stay readable."""
    buf = bytearray()
    views, accessors = [], []

    def add(data, fmt, count, kind, ctype, minmax=None, target=None):
        while len(buf) % 4:
            buf.append(0)
        off = len(buf)
        buf.extend(data)
        view = {'buffer': 0, 'byteOffset': off, 'byteLength': len(data)}
        if target:
            view['target'] = target
        views.append(view)
        acc = {'bufferView': len(views) - 1, 'componentType': ctype, 'count': count, 'type': kind}
        if minmax:
            acc['min'], acc['max'] = minmax
        accessors.append(acc)
        return len(accessors) - 1

    def floats(vals, n):
        flat = [c for v in vals for c in v]
        return struct.pack('<%df' % len(flat), *flat)

    gmeshes = []
    for m in meshes:
        pos = m['positions']
        lo = [min(p[i] for p in pos) for i in range(3)]
        hi = [max(p[i] for p in pos) for i in range(3)]
        attrs = {
            'POSITION': add(floats(pos, 3), 'f', len(pos), 'VEC3', 5126, (lo, hi), 34962),
            'NORMAL': add(floats(m['normals'], 3), 'f', len(pos), 'VEC3', 5126, None, 34962),
            'TEXCOORD_0': add(floats(m['uvs'], 2), 'f', len(pos), 'VEC2', 5126, None, 34962),
        }
        if m.get('joints'):
            j = m['joints']
            attrs['JOINTS_0'] = add(struct.pack('<%dB' % (4 * len(j)), *[c for v in j for c in v]), 'B', len(j),
                                    'VEC4', 5121, None, 34962)
            attrs['WEIGHTS_0'] = add(floats(m['weights'], 4), 'f', len(j), 'VEC4', 5126, None, 34962)
        idx = m['indices']
        ia = add(struct.pack('<%dI' % len(idx), *idx), 'I', len(idx), 'SCALAR', 5125, None, 34963)
        gmeshes.append({'primitives': [{'attributes': attrs, 'indices': ia, 'material': m['material']}]})
    gskins = []
    for s in skins:
        ibm = add(floats([c for c in s['inverseBind']], 16), 'f', len(s['inverseBind']), 'MAT4', 5126)
        gskins.append({'joints': s['joints'], 'inverseBindMatrices': ibm})
    ganims = []
    for a in animations:
        samplers, channels = [], []
        for ch in a['channels']:
            t = add(struct.pack('<%df' % len(ch['times']), *ch['times']), 'f', len(ch['times']), 'SCALAR', 5126,
                    ([min(ch['times'])], [max(ch['times'])]))
            v = add(floats(ch['values'], 4), 'f', len(ch['values']), 'VEC4', 5126)
            samplers.append({'input': t, 'output': v, 'interpolation': 'LINEAR'})
            channels.append({'sampler': len(samplers) - 1, 'target': {'node': ch['node'], 'path': 'rotation'}})
        ganims.append({'name': a['name'], 'samplers': samplers, 'channels': channels})
    doc = {
        'asset': {'version': '2.0', 'generator': 'avgen raytracing lab build.py'},
        'scene': 0,
        'scenes': [{'nodes': [i for i, n in enumerate(nodes) if n.pop('_root', False)]}],
        'nodes': nodes,
        'meshes': gmeshes,
        'materials': list(materials),
        'buffers': [{'byteLength': len(buf), 'uri': 'data:application/octet-stream;base64,' +
                     base64.b64encode(bytes(buf)).decode()}],
        'bufferViews': views,
        'accessors': accessors,
    }
    if images:
        doc['images'] = [{'uri': u} for u in images]
        doc['textures'] = [{'source': i, 'sampler': 0} for i in range(len(images))]
        doc['samplers'] = [{'magFilter': 9729, 'minFilter': 9987, 'wrapS': 10497, 'wrapT': 10497}]
    if gskins:
        doc['skins'] = gskins
    if ganims:
        doc['animations'] = ganims
    dump(path, doc)


def quad(half_w, half_h, material):
    return {'positions': [(-half_w, -half_h, 0), (half_w, -half_h, 0), (half_w, half_h, 0), (-half_w, half_h, 0)],
            'normals': [(0, 0, 1)] * 4, 'uvs': [(0, 1), (1, 1), (1, 0), (0, 0)], 'indices': [0, 1, 2, 0, 2, 3],
            'material': material}


# ---- the scene vocabulary ------------------------------------------------------------------------------------------

def env(**kw):
    e = {'background': [0.0, 0.0, 0.0], 'skyIntensity': 0.0, 'skybox': False, 'lightFromEnvironment': False,
         'intensity': 0.0, 'volumeDensity': 0.0, 'sky': {'enabled': False},
         # the raster's constant hemisphere when there is no IBL (ADR-1882) is a shading term the tracer does not
         # have (reported as such, ADR-2258): off, so the two renderers are lit by the same light
         'fallbackAmbient': False}
    e.update(kw)
    return e


def camera(eye, aim, fov=50.0, track=None):
    return {'mode': 1, 'position': eye, 'target': aim, 'fov': fov, 'orbitSpeed': 0.0, 'near': 0.1, 'far': 5000.0}


def mat(color=(0.7, 0.7, 0.7), rough=0.6, metal=0.0, **kw):
    m = {'baseColor': list(color), 'roughness': rough, 'metallic': metal}
    m.update(kw)
    return m


def proc(name, pos, source, material, dist=None, shadow=True, rotation=None, scale=None):
    n = {'name': name, 'kind': 'procedural', 'position': list(pos), 'procedural': {
        'source': source, 'distribution': dist or {'kind': 'single'}, 'castsShadow': shadow, 'material': material}}
    if rotation:
        n['rotation'] = list(rotation)
    if scale:
        n['scale'] = list(scale)
    return n


def box(sx, sy, sz):
    return {'kind': 'box', 'size': [sx, sy, sz], 'subdivisions': 1}


def sphere(r, seg=48, rings=24):
    return {'kind': 'sphere', 'radius': r, 'segments': seg, 'rings': rings}


def light(name, kind, **kw):
    l = {'name': name, 'type': kind, 'color': [1.0, 1.0, 1.0], 'castsShadow': True}
    l.update(kw)
    return l


def checker_floor(half, cell, y=0.0, a=(0.8, 0.8, 0.8), b=(0.15, 0.15, 0.15)):
    """A checkerboard of thin tiles: four grid scatters of pitch 2 * cell (a grid is centred on its node)."""
    n = int(half * 2 / cell) // 2
    nodes = []
    for name, col, (ox, oz) in (('floor-a1', a, (-0.5, -0.5)), ('floor-a2', a, (0.5, 0.5)),
                                ('floor-b1', b, (0.5, -0.5)), ('floor-b2', b, (-0.5, 0.5))):
        nodes.append(proc(name, (ox * cell, y - 0.05, oz * cell), box(cell, 0.1, cell), mat(col, 0.7),
                          {'kind': 'grid', 'gridCount': [n, 1, n], 'gridSpacing': [cell * 2, 1.0, cell * 2]}))
    return nodes


ROUTES = [{'source': s, 'target': t, 'op': 'add', 'amount': 0.0} for s, t in
          (('audio.bass', 'root/scale'), ('audio.mid', 'root/rotationSpeed'), ('audio.rms', 'scene/brightness'),
           ('audio.onset', 'root/impulse'))]


def project(name, spp=32, bounces=3, size=SIZE, extra=None):
    p = {'format': 'avgen-project', 'version': 4, 'app': {'name': 'Ray Tracing Lab: ' + name},
         'assets': {'scene': {'kind': 'composition', 'path': 'scene.json'}},
         '_note': 'Generated by tests/fixtures/labs/raytracing/build.py. The composition\'s default audio routes are stopped.',
         'routes': ROUTES,
         'render': {'width': size[0], 'height': size[1], 'fps': 30},
         'pathtrace': {'samples': spp, 'bounces': bounces, 'seed': 7, 'threads': 0, 'aovs': True}}
    if extra:
        p.update(extra)
    return p


def scene(name, cam, environment, nodes, lights=(), **kw):
    s = {'format': 'avgen-scene', 'version': 1, 'name': 'Ray Tracing Lab: ' + name, 'camera': cam,
         'environment': environment, 'lights': list(lights), 'nodes': nodes}
    s.update(kw)
    return s


# ---- the cases -----------------------------------------------------------------------------------------------------

def build(out):
    media = os.path.join(out, 'media')

    # media: a sRGB checker, an emissive pattern, a normal map, a leaf alpha mask, an HDR sky
    png(os.path.join(media, 'checker.png'), 64, 64,
        lambda x, y: (200, 70, 40) if ((x // 8) + (y // 8)) % 2 else (40, 90, 200))
    png(os.path.join(media, 'emissive.png'), 64, 64,
        lambda x, y: (255, 210, 120) if 16 <= x < 48 and (y // 8) % 2 == 0 else (0, 0, 0))
    def bumps(x, y):
        nx = 0.5 * math.sin(x / 64.0 * 8 * math.pi)
        n = (nx, 0.0, math.sqrt(1.0 - nx * nx))
        return tuple(int(round((c * 0.5 + 0.5) * 255)) for c in n)
    png(os.path.join(media, 'normal.png'), 64, 64, bumps)
    png(os.path.join(media, 'leaf.png'), 64, 64,
        lambda x, y: (60, 150, 50, 255 if (x - 32) ** 2 / 900.0 + (y - 32) ** 2 / 500.0 < 1.0 else 0), alpha=True)
    def sky(u, v):
        # smooth (an IBL's prefilter has nothing to blur away) but not symmetric, so the rotation shows
        el = (0.5 - v) * math.pi
        warm = 0.5 + 0.5 * math.cos(2 * math.pi * u)
        base = 0.25 + 0.75 * max(0.0, math.sin(el))
        if el <= 0:
            return (0.08, 0.07, 0.06)
        return (base * (0.4 + 0.8 * warm), base * (0.5 + 0.3 * warm), base * (1.0 - 0.5 * warm))
    rgbe(os.path.join(media, 'sky.hdr'), 128, 64, sky)

    # glTF: textured quads (case 7) and the leaf cards (case 10)
    gltf(os.path.join(media, 'textured.gltf'),
         [quad(1.0, 1.0, 0), quad(1.0, 1.0, 1), quad(1.0, 1.0, 2)],
         [{'mesh': 0, 'translation': [-2.3, 1.0, 0.0], '_root': True},
          {'mesh': 1, 'translation': [0.0, 1.0, 0.0], '_root': True},
          {'mesh': 2, 'translation': [2.3, 1.0, 0.0], '_root': True}],
         images=['checker.png', 'emissive.png', 'normal.png'],
         materials=[{'name': 'base', 'pbrMetallicRoughness': {'baseColorTexture': {'index': 0}, 'metallicFactor': 0.0,
                                                               'roughnessFactor': 0.7}},
                    {'name': 'emissive', 'pbrMetallicRoughness': {'baseColorFactor': [0, 0, 0, 1], 'metallicFactor': 0.0},
                     'emissiveTexture': {'index': 1}, 'emissiveFactor': [1.0, 1.0, 1.0]},
                    {'name': 'normal', 'pbrMetallicRoughness': {'baseColorFactor': [0.7, 0.7, 0.7, 1],
                                                                'metallicFactor': 0.0, 'roughnessFactor': 0.4},
                     'normalTexture': {'index': 2}}])
    gltf(os.path.join(media, 'leaves.gltf'),
         [quad(0.8, 0.8, 0)],
         [{'mesh': 0, 'translation': [x, 1.0, 0.0], '_root': True} for x in (-1.8, 0.0, 1.8)],
         images=['leaf.png'],
         materials=[{'name': 'leaf', 'alphaMode': 'MASK', 'alphaCutoff': 0.5, 'doubleSided': True,
                     'pbrMetallicRoughness': {'baseColorTexture': {'index': 0}, 'metallicFactor': 0.0}}])
    gltf(os.path.join(media, 'pane.gltf'), [quad(0.6, 0.6, 0)], [{'mesh': 0, '_root': True}],
         materials=[{'name': 'glass', 'alphaMode': 'BLEND', 'doubleSided': True,
                     'pbrMetallicRoughness': {'baseColorFactor': [0.6, 0.8, 1.0, 0.35], 'metallicFactor': 0.0,
                                              'roughnessFactor': 0.1}}])
    # glTF: a two-bone bar that bends (case 11)
    rings, positions, normals, uvs, joints, weights, indices = 9, [], [], [], [], [], []
    for r in range(rings):
        y = 2.0 * r / (rings - 1)
        for k in range(8):
            a = 2 * math.pi * k / 8
            positions.append((0.18 * math.cos(a), y, 0.18 * math.sin(a)))
            normals.append((math.cos(a), 0.0, math.sin(a)))
            uvs.append((k / 8.0, y / 2.0))
            w = min(1.0, max(0.0, (y - 0.8) / 0.4))
            joints.append((0, 1, 0, 0))
            weights.append((1.0 - w, w, 0.0, 0.0))
    for r in range(rings - 1):
        for k in range(8):
            a, b, c, d = r * 8 + k, r * 8 + (k + 1) % 8, (r + 1) * 8 + (k + 1) % 8, (r + 1) * 8 + k
            indices += [a, c, b, a, d, c]
    ident = [1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1]
    up1 = [1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, -1.0, 0, 1]
    bend = [(0.0, 0.0, math.sin(t / 2), math.cos(t / 2)) for t in (0.0, 0.9, 0.0)]
    gltf(os.path.join(media, 'bender.gltf'),
         [{'positions': positions, 'normals': normals, 'uvs': uvs, 'indices': indices, 'material': 0,
           'joints': joints, 'weights': weights}],
         [{'mesh': 0, 'skin': 0, '_root': True}, {'name': 'root', 'children': [2], '_root': True},
          {'name': 'tip', 'translation': [0.0, 1.0, 0.0]}],
         materials=[{'name': 'bar', 'pbrMetallicRoughness': {'baseColorFactor': [0.8, 0.5, 0.3, 1],
                                                              'metallicFactor': 0.0, 'roughnessFactor': 0.6}}],
         skins=[{'joints': [1, 2], 'inverseBind': [ident, up1]}],
         animations=[{'name': 'Bend', 'channels': [{'node': 2, 'times': [0.0, 1.0, 2.0], 'values': bend}]}])

    cases = {}
    key = [light('key', 'directional', direction=[-0.4, -0.8, -0.45], intensity=2.0)]

    # 1 roughness ladder
    nodes = checker_floor(8.0, 1.0)
    for i, r in enumerate((0.0, 0.1, 0.2, 0.35, 0.5, 0.75, 1.0)):
        nodes.append(proc('dielectric-%d' % i, (-4.5 + 1.5 * i, 0.6, 0.0), sphere(0.6), mat((0.6, 0.6, 0.6), r)))
        nodes.append(proc('metal-%d' % i, (-4.5 + 1.5 * i, 0.6, -2.0), sphere(0.6), mat((0.95, 0.8, 0.5), r, 1.0)))
    cases['01-roughness'] = (scene('roughness ladder', camera([0.0, 3.2, 8.5], [0.0, 0.4, -1.0], 45.0), env(),
                                   nodes, [light('lamp', 'sphere', position=[0.0, 5.0, 4.0], radius=0.25,
                                                 intensity=40.0, range=40.0)] + key), project('roughness ladder', 64))

    # 2 white furnace: a uniform white background lights every escaped ray
    nodes = [proc('white-dielectric', (-1.4, 1.0, 0.0), sphere(0.9), mat((1.0, 1.0, 1.0), 0.5)),
             proc('white-metal', (1.4, 1.0, 0.0), sphere(0.9), mat((1.0, 1.0, 1.0), 0.3, 1.0))]
    cases['02-furnace'] = (scene('white furnace', camera([0.0, 1.0, 6.0], [0.0, 1.0, 0.0], 45.0),
                                 env(background=[1.0, 1.0, 1.0]), nodes,
                                 # a scene with no light gets the default key light; a dark one keeps the furnace pure
                                 [light('none', 'point', position=[0.0, 50.0, 0.0], intensity=0.0, range=1.0,
                                        castsShadow=False)]),
                           project('white furnace', 64, 8))

    # 3 one rect light, one occluder, a top-down camera on the penumbra
    nodes = [proc('ground', (0.0, -0.05, 0.0), box(20.0, 0.1, 20.0), mat((0.8, 0.8, 0.8), 0.9)),
             proc('occluder', (0.0, 1.0, 0.0), box(2.0, 0.05, 2.0), mat((0.3, 0.3, 0.3), 0.9))]
    cases['03-penumbra'] = (scene('direct light and shadows', camera([0.0, 12.0, 0.001], [0.0, 0.0, 0.0], 30.0),
                                  env(), nodes, [light('panel', 'rect', position=[0.0, 4.0, 0.0],
                                                       direction=[0.0, -1.0, 0.0], up=[0.0, 0.0, -1.0],
                                                       width=1.0, height=1.0, intensity=60.0, range=30.0)]),
                            project('direct light and shadows', 128, 1))

    # 4 a street of 200 point lights
    lights = []
    for i in range(200):
        lights.append(light('p%03d' % i, 'point', position=[-9.5 + (i % 20) * 1.0, 1.2, -9.5 + (i // 20) * 2.0],
                            color=[1.0, 0.6 + 0.4 * ((i * 7) % 5) / 4.0, 0.5], intensity=1.5, range=2.0,
                            castsShadow=False))
    nodes = [proc('street', (0.0, -0.05, -0.5), box(24.0, 0.1, 24.0), mat((0.6, 0.6, 0.6), 0.95))]
    cases['04-many-lights'] = (scene('multiple lights', camera([0.0, 9.0, 12.0], [0.0, 0.0, -2.0], 55.0), env(), nodes,
                                     lights), project('multiple lights', 32, 1))

    # 5 Cornell box
    W = (0.75, 0.75, 0.75)
    nodes = [proc('floor', (0.0, -0.05, 0.0), box(4.0, 0.1, 4.0), mat(W, 0.9)),
             proc('ceiling', (0.0, 4.05, 0.0), box(4.0, 0.1, 4.0), mat(W, 0.9)),
             proc('back', (0.0, 2.0, -2.05), box(4.0, 4.0, 0.1), mat(W, 0.9)),
             proc('red', (-2.05, 2.0, 0.0), box(0.1, 4.0, 4.0), mat((0.75, 0.08, 0.06), 0.9)),
             proc('green', (2.05, 2.0, 0.0), box(0.1, 4.0, 4.0), mat((0.1, 0.6, 0.12), 0.9)),
             proc('tall', (-0.7, 1.2, -0.6), box(1.0, 2.4, 1.0), mat(W, 0.9), rotation=[0.0, 18.0, 0.0]),
             proc('short', (0.8, 0.5, 0.6), box(1.0, 1.0, 1.0), mat(W, 0.9), rotation=[0.0, -16.0, 0.0])]
    cases['05-cornell'] = (scene('indirect illumination', camera([0.0, 2.0, 7.4], [0.0, 2.0, 0.0], 40.0), env(), nodes,
                                 [light('ceiling-light', 'rect', position=[0.0, 3.98, 0.0], direction=[0.0, -1.0, 0.0],
                                        up=[0.0, 0.0, -1.0], width=1.0, height=1.0, intensity=40.0, range=20.0)]),
                           project('indirect illumination', 128, 4))

    # 6 complex, overlapping geometry under non-identity transforms
    nodes = [proc('ground', (0.0, -0.05, 0.0), box(30.0, 0.1, 30.0), mat((0.5, 0.5, 0.5), 0.9)),
             proc('scatter', (1.5, 0.0, -2.0), box(0.6, 1.2, 0.6), mat((0.8, 0.4, 0.2), 0.6),
                  {'kind': 'grid', 'gridCount': [5, 1, 4], 'gridSpacing': [1.1, 1.0, 1.3]},
                  rotation=[0.0, 33.0, 0.0], scale=[1.0, 1.4, 0.8]),
             proc('tilted-rings', (-3.0, 1.5, -1.0), {'kind': 'torus', 'majorRadius': 0.8, 'minorRadius': 0.2,
                                                     'majorSegments': 48, 'minorSegments': 16},
                  mat((0.3, 0.6, 0.9), 0.4), {'kind': 'grid', 'gridCount': [1, 3, 1], 'gridSpacing': [1.0, 0.6, 1.0]},
                  rotation=[35.0, 10.0, 60.0]),
             proc('overlap-a', (0.0, 0.8, 1.5), sphere(0.8), mat((0.9, 0.9, 0.9), 0.3)),
             proc('overlap-b', (0.5, 0.8, 1.7), box(1.2, 1.2, 1.2), mat((0.2, 0.7, 0.3), 0.5), rotation=[20.0, 45.0, 0.0])]
    cases['06-geometry'] = (scene('complex geometry', camera([2.0, 4.0, 9.0], [0.0, 0.8, -0.5], 50.0), env(), nodes, key),
                            project('complex geometry', 16, 2))

    # 7 textured glTF
    nodes = [proc('ground', (0.0, -0.05, 0.0), box(12.0, 0.1, 12.0), mat((0.5, 0.5, 0.5), 0.9)),
             {'name': 'textured', 'kind': 'gltf', 'asset': '../media/textured.gltf', 'position': [0.0, 0.0, 0.0]}]
    cases['07-textured'] = (scene('textured materials', camera([0.0, 1.0, 5.5], [0.0, 1.0, 0.0], 45.0), env(), nodes,
                                  [light('key', 'directional', direction=[-0.3, -0.4, -0.85], intensity=2.0)]),
                            project('textured materials', 32, 2))

    # 8 normals: a flipped box (inverted scale), a double-sided card seen from behind, a stretched sphere
    nodes = [proc('ground', (0.0, -0.05, 0.0), box(12.0, 0.1, 12.0), mat((0.5, 0.5, 0.5), 0.9)),
             proc('mirrored-box', (-2.0, 0.8, 0.0), box(1.2, 1.2, 1.2), mat((0.8, 0.3, 0.3), 0.6), scale=[-1.0, 1.0, 1.0]),
             proc('card-back', (0.0, 1.0, 0.0), box(1.4, 1.4, 0.02), mat((0.3, 0.8, 0.3), 0.6, doubleSided=True),
                  rotation=[0.0, 180.0, 0.0]),
             proc('stretched', (2.0, 1.0, 0.0), sphere(0.6), mat((0.3, 0.4, 0.9), 0.4), scale=[0.6, 1.6, 1.0])]
    cases['08-normals'] = (scene('normals and scale', camera([0.0, 2.0, 6.0], [0.0, 0.9, 0.0], 45.0), env(), nodes,
                                 key + [light('fill', 'directional', direction=[0.6, -0.3, -0.7], intensity=0.6)]),
                           project('normals and scale', 32, 2))

    # 9 environment lighting: the HDR map, rotated
    # no ground: the raster's IBL is unshadowed, so an occluder under the ball would be a difference of method
    nodes = [proc('grey-ball', (0.0, 1.0, 0.0), sphere(1.0, 64, 32), mat((0.5, 0.5, 0.5), 1.0))]
    cases['09-environment'] = (scene('environment lighting', camera([0.0, 1.5, 5.0], [0.0, 1.0, 0.0], 45.0),
                                     env(map='../media/sky.hdr', lightFromEnvironment=True, intensity=1.0,
                                         skyIntensity=1.0, skybox=True, rotation=40.0), nodes,
                                     [light('none', 'point', position=[0.0, 50.0, 0.0], intensity=0.0, range=1.0,
                                            castsShadow=False)]),
                               project('environment lighting', 64, 2))

    # 10 transparency: alpha-masked leaves, a blended pane, a refractive glass
    nodes = [proc('ground', (0.0, -0.05, 0.0), box(12.0, 0.1, 12.0), mat((0.5, 0.5, 0.5), 0.9)),
             proc('back-wall', (0.0, 1.5, -2.0), box(8.0, 3.0, 0.1), mat((0.9, 0.85, 0.3), 0.8)),
             {'name': 'leaves', 'kind': 'gltf', 'asset': '../media/leaves.gltf', 'position': [0.0, 0.0, 0.0]},
             {'name': 'pane', 'kind': 'gltf', 'asset': '../media/pane.gltf', 'position': [-1.8, 1.0, 1.2]}]
    cases['10-transparency'] = (scene('transparency', camera([0.0, 1.2, 5.5], [0.0, 1.0, 0.0], 45.0), env(), nodes, key),
                                project('transparency', 32, 2))

    # 11 skinned: the bending bar, posed by its clip
    nodes = [proc('ground', (0.0, -0.05, 0.0), box(8.0, 0.1, 8.0), mat((0.5, 0.5, 0.5), 0.9)),
             {'name': 'bender', 'kind': 'gltf', 'asset': '../media/bender.gltf', 'position': [0.0, 0.0, 0.0],
              'animation': {'state': 'Bend', 'blend': 0.0}}]
    cases['11-skinned'] = (scene('skinned geometry', camera([0.0, 1.2, 4.5], [0.0, 1.1, 0.0], 45.0), env(), nodes, key),
                           project('skinned geometry', 16, 2))

    # 12 camera move: the roughness ladder, dollied across 2 s
    s12, _ = cases['01-roughness']
    s12 = json.loads(json.dumps(s12))
    s12['name'] = 'Ray Tracing Lab: camera move'
    p12 = project('camera move', 16, 2, extra={'timeline': {'enabled': True, 'cues': [], 'tracks': [
        {'target': 'camera/position', 'component': -1, 'enabled': True, 'timeBase': 'seconds', 'mode': 'replace',
         'loopLength': 0.0, 'keys': [{'time': 0.0, 'value': [-3.0, 3.2, 8.5], 'interp': 'linear'},
                                     {'time': 2.0, 'value': [3.0, 3.2, 8.5], 'interp': 'linear'}]}]}})
    cases['12-camera-move'] = (s12, p12)

    # 13 sample counts: the Cornell box, traced at several sample counts (the runner sets them)
    s13, _ = cases['05-cornell']
    cases['13-samples'] = (json.loads(json.dumps(s13)), project('sample counts', 16, 4))

    # 14 hybrid composite: a traced tower, a cloud bank and particles in front of and behind it
    nodes = [proc('tower', (0.0, 6.0, 0.0), box(3.0, 12.0, 3.0), mat((0.9, 0.5, 0.2), 0.8, unlit=True)),
             {'name': 'sparks-front', 'kind': 'particles', 'position': [-1.0, 4.0, 4.0], 'particles': {
                 'enabled': True, 'capacity': 2048, 'shape': 'sphere', 'position': [0.0, 0.0, 0.0], 'extent': [1.5, 1.5, 1.5],
                 'spawnRate': 600.0, 'lifetimeMin': 1.0, 'lifetimeMax': 2.0, 'direction': [0.0, 1.0, 0.0], 'spread': 0.6,
                 'speedMin': 0.2, 'speedMax': 0.6, 'gravity': [0.0, 0.0, 0.0], 'sizeStart': 0.08, 'sizeEnd': 0.02,
                 'colorStart': [0.6, 0.8, 1.0, 1.0], 'colorEnd': [0.2, 0.4, 1.0, 0.0], 'emissive': 3.0, 'blend': 'additive',
                 'seed': 3}},
             {'name': 'sparks-behind', 'kind': 'particles', 'position': [1.5, 7.0, -5.0], 'particles': {
                 'enabled': True, 'capacity': 2048, 'shape': 'sphere', 'position': [0.0, 0.0, 0.0], 'extent': [2.0, 2.0, 2.0],
                 'spawnRate': 600.0, 'lifetimeMin': 1.0, 'lifetimeMax': 2.0, 'direction': [0.0, 1.0, 0.0], 'spread': 0.6,
                 'speedMin': 0.2, 'speedMax': 0.6, 'gravity': [0.0, 0.0, 0.0], 'sizeStart': 0.1, 'sizeEnd': 0.02,
                 'colorStart': [1.0, 0.6, 0.3, 1.0], 'colorEnd': [1.0, 0.2, 0.1, 0.0], 'emissive': 3.0, 'blend': 'additive',
                 'seed': 4}}]
    cases['14-composite'] = (scene('hybrid composite', camera([0.0, 6.0, 22.0], [0.0, 6.0, 0.0], 45.0),
                                   env(background=[0.05, 0.08, 0.15]), nodes,
                                   clouds={'lobes': [{'c': [-6.0, 8.0, -12.0], 'r': 7.0, 'scale': [1.0, 0.5, 1.0],
                                                      'density': 1.0, 'soft': 0.45},
                                                     {'c': [5.0, 5.0, 8.0], 'r': 4.0, 'scale': [1.0, 0.6, 1.0],
                                                      'density': 0.6, 'soft': 0.5}]}),
                             project('hybrid composite', 16, 1, extra={'render': {'width': 480, 'height': 270, 'fps': 30,
                                                                                  'particleWarmUpFrames': 60}}))

    # 15 material programs: a facade of windows a program lights one in three
    prog = {'name': 'labWindows', 'ops': [
        {'kind': 'input', 'input': 'instanceRandom', 'dst': 0},
        {'kind': 'threshold', 'dst': 1, 'srcA': 0, 'value': 0.66},
        {'kind': 'constant', 'dst': 2, 'constant': [3.0, 2.2, 1.2, 1.0]},
        {'kind': 'multiply', 'dst': 3, 'srcA': 1, 'srcB': 2},
        {'kind': 'constant', 'dst': 4, 'constant': [0.05, 0.05, 0.06, 1.0]}],
        'baseColor': 4, 'metallic': -1, 'roughness': -1, 'emission': 3, 'emissionIntensity': 1.0, 'opacity': -1}
    nodes = [proc('facade', (0.0, 3.0, -0.3), box(9.0, 6.0, 0.4), mat((0.35, 0.33, 0.3), 0.9)),
             proc('windows', (-3.6, 0.8, 0.0), box(0.7, 0.9, 0.05), mat((0.05, 0.05, 0.06), 0.3, program='labWindows'),
                  {'kind': 'grid', 'gridCount': [9, 5, 1], 'gridSpacing': [0.9, 1.1, 1.0]})]
    cases['15-programs'] = (scene('material programs', camera([0.0, 3.0, 9.0], [0.0, 3.0, 0.0], 45.0), env(), nodes,
                                  materialPrograms=[prog]), project('material programs', 16, 1))

    # 16 far fog: identical unlit slabs from 10 m to 2 km
    nodes = []
    for i, d in enumerate((10.0, 40.0, 120.0, 300.0, 700.0, 1200.0, 2000.0)):
        h = 0.08 * d   # the same angular size at every distance, with a gap between neighbours
        nodes.append(proc('slab-%d' % i, (-0.42 * d + 0.14 * d * i, 0.0, -d), box(h, h, 0.2 * h),
                          mat((0.8, 0.7, 0.6), 1.0, unlit=True), shadow=False))
    cases['16-far-fog'] = (scene('far fog', camera([0.0, 0.0, 0.0], [0.0, 0.0, -1.0], 60.0),
                                 env(background=[0.02, 0.02, 0.03], volumeDensity=0.0016, volumeAbsorption=1.0,
                                     fogColor=[0.35, 0.4, 0.5], volumeSteps=32, volumeMaxDistance=60.0), nodes),
                           project('far fog', 8, 1))

    # 3's control: the same light on the same ground with no occluder, so the shadow is a visibility ratio
    open3 = json.loads(json.dumps(cases['03-penumbra'][0]))
    open3['nodes'] = [n for n in open3['nodes'] if n['name'] != 'occluder']
    open3p = json.loads(json.dumps(cases['03-penumbra'][1]))
    open3p['assets']['scene']['path'] = 'scene-open.json'
    dump(os.path.join(out, '03-penumbra', 'scene-open.json'), open3)
    dump(os.path.join(out, '03-penumbra', 'project-open.json'), open3p)

    for name, (sc, pr) in cases.items():
        dump(os.path.join(out, name, 'scene.json'), sc)
        dump(os.path.join(out, name, 'project.json'), pr)


def main():
    if '--check' in sys.argv:
        tmp = tempfile.mkdtemp(prefix='rtlab-')
        try:
            build(tmp)
            bad = []
            for root, _, files in os.walk(tmp):
                for f in files:
                    rel = os.path.relpath(os.path.join(root, f), tmp)
                    mine = os.path.join(HERE, rel)
                    if not os.path.exists(mine) or not filecmp.cmp(os.path.join(root, f), mine, shallow=False):
                        bad.append(rel)
            if bad:
                print('fixtures differ from build.py: ' + ', '.join(sorted(bad)))
                return 1
            print('fixtures match build.py')
            return 0
        finally:
            shutil.rmtree(tmp)
    build(HERE)
    print('wrote the Ray Tracing Lab fixtures to ' + HERE)
    return 0


if __name__ == '__main__':
    sys.exit(main())
