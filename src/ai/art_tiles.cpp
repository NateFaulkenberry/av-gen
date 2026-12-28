#include "ai/art_tiles.hpp"

namespace avgen::ai {

const std::string& tileBlenderHelpers() {
    static const std::string text = R"PY(# ---- AV Gen repeating-material helpers: noise, geometry and maps that tile (see the tiling-materials skill) ----
import numpy as _avgen_np
_AVGEN_TILE_SIZES = (256, 512, 1024, 2048)
_AVGEN_TILE_SLOTS = ("baseColor", "normal", "orm", "height")

def _avgen_colour(c):
    """An sRGB colour as three numbers from 0 to 1: "#8a5a3c", (0.54, 0.35, 0.24), or an image-sized array as it is."""
    if isinstance(c, str):
        h = c.lstrip("#")
        if len(h) != 6:
            raise ValueError("a colour is '#rrggbb', not %r" % c)
        c = [int(h[i:i + 2], 16) / 255.0 for i in (0, 2, 4)]
    return _avgen_np.asarray(c, dtype=_avgen_np.float32)

def _avgen_linear(c):
    np = _avgen_np
    return np.where(c <= 0.04045, c / 12.92, ((np.maximum(c, 0.0) + 0.055) / 1.055) ** 2.4)

class _AvgenTile:
    """One square tile. Arrays are (size, size), float32; the first row is the TOP of the picture, u runs right, v down."""

    def __init__(self, name, size, metres, seed):
        np = _avgen_np
        if not name or not all(c.isascii() and (c.isalnum() or c in "-_") for c in str(name)):
            raise ValueError("avgen_tile: a name has letters, digits, - and _ only, not %r" % (name,))
        if size not in _AVGEN_TILE_SIZES:
            raise ValueError("avgen_tile: size is one of %s, not %r" % (_AVGEN_TILE_SIZES, size))
        if not 0.05 <= metres <= 20.0:
            raise ValueError("avgen_tile: metres (the real width of one tile) is 0.05 to 20, not %r" % (metres,))
        self.name, self.size, self.metres, self.seed = str(name), int(size), float(metres), int(seed)
        self.pixel = self.metres / self.size                       # metres
        line = (np.arange(self.size, dtype=np.float32) + 0.5) / self.size
        self.u, self.v = np.broadcast_to(line[None, :], (size, size)), np.broadcast_to(line[:, None], (size, size))
        self.height = self.occlusion = self.id = None              # set by bake()

    def random(self, *key):
        """A random generator of its own for this tile's seed and `key`: the same numbers on every run."""
        return _avgen_np.random.RandomState([self.seed & 0x7FFFFFFF] + [int(k) & 0x7FFFFFFF for k in key])

    def noise(self, cells, seed=0, octaves=5, gain=0.5, warp=0.0):
        """Cloudy noise that wraps, 0 to 1 around 0.5: a third of it is outside 0.33 to 0.67, a twentieth outside 0.17 to
        0.83. cells: how many blobs fit across the tile, one whole number or (across, down); (4, 200) gives fine lines
        across, (60, 2) runs down. Each octave halves the blobs' size; octaves finer than 3 pixels are left out. warp bends it."""
        np = _avgen_np
        cu, cv = (cells, cells) if not isinstance(cells, (tuple, list)) else cells
        if cu != int(cu) or cv != int(cv) or min(cu, cv) < 1:
            raise ValueError("noise: cells are whole numbers from 1 up, or the noise would not tile, not %r" % (cells,))
        cu, cv = int(cu), int(cv)
        u, v = self.u[:1, :], self.v[:, :1]
        if warp:
            u = self.u + (self.noise((cu, cv), seed + 7001, 2) - 0.5) * (2.0 * warp / cu)
            v = self.v + (self.noise((cu, cv), seed + 7002, 2) - 0.5) * (2.0 * warp / cv)
        out, amp = np.zeros((self.size, self.size), np.float32), 1.0
        for o in range(max(1, int(octaves))):
            nu, nv = cu << o, cv << o
            if o and max(nu, nv) * 3 > self.size:
                break
            a = self.random(101, seed, o).rand(nv, nu) * (2.0 * np.pi)
            gu, gv = np.cos(a).astype(np.float32), np.sin(a).astype(np.float32)
            x, y = u * nu, v * nv
            xf, yf = np.floor(x), np.floor(y)
            i0, j0 = xf.astype(np.int64) % nu, yf.astype(np.int64) % nv
            i1, j1, fx, fy = (i0 + 1) % nu, (j0 + 1) % nv, (x - xf).astype(np.float32), (y - yf).astype(np.float32)
            sx, sy = (f * f * f * (f * (f * 6.0 - 15.0) + 10.0) for f in (fx, fy))
            corner = lambda j, i, dx, dy: gu[j, i] * dx + gv[j, i] * dy
            top = corner(j0, i0, fx, fy) * (1.0 - sx) + corner(j0, i1, fx - 1.0, fy) * sx
            low = corner(j1, i0, fx, fy - 1.0) * (1.0 - sx) + corner(j1, i1, fx - 1.0, fy - 1.0) * sx
            out += amp * (top * (1.0 - sy) + low * sy)
            amp *= gain
        out -= out.mean()
        return np.clip(0.5 + out * (0.1667 / max(float(out.std()), 1e-6)), 0.0, 1.0)

    def step(self, x, low, high):
        """0 where x is at `low`, 1 at `high`, smooth between; `low` may be the larger."""
        k = _avgen_np.clip((x - low) / (high - low), 0.0, 1.0)
        return k * k * (3.0 - 2.0 * k)

    def mix(self, a, b, amount):
        """a where amount is 0, b where it is 1. Numbers, arrays or colours."""
        a, b = (_avgen_colour(x) if isinstance(x, (str, tuple, list)) else x for x in (a, b))
        if _avgen_np.ndim(amount) == 2 and max(_avgen_np.ndim(a), _avgen_np.ndim(b)) in (1, 3):
            amount = amount[..., None]
        return a + (b - a) * amount

    def ramp(self, x, *stops):
        """Colours along x: ramp(x, (0.3, "#4a2c1c"), (0.6, "#8a5a3c"), ...), the stops in rising order."""
        np = _avgen_np
        at = [float(p) for p, _ in stops]
        if len(at) < 2 or at != sorted(at):
            raise ValueError("ramp: two stops or more, in rising order")
        cols = np.stack([_avgen_colour(c) for _, c in stops])
        return np.stack([np.interp(x, at, cols[:, i]) for i in range(3)], axis=-1).astype(np.float32)

    def blur(self, x, metres):
        """x softened over a radius in metres, wrapped. x - blur(x, r) is positive on ridges and rims, negative in grooves."""
        np = _avgen_np
        k = 2.0 * (np.pi * metres / self.metres) ** 2
        fu, fv = np.fft.rfftfreq(self.size, 1.0 / self.size), np.fft.fftfreq(self.size, 1.0 / self.size)
        keep = np.exp(-k * fv[:, None] ** 2) * np.exp(-k * fu[None, :] ** 2)
        return np.fft.irfft2(np.fft.rfft2(x) * keep, s=(self.size, self.size)).astype(np.float32)

    def scratches(self, count, length, width, angle=0.0, spread=180.0, seed=0):
        """Thin straight marks, 0 to 1, wrapped: `count` of them, about `length` long and `width` wide (metres), at `angle`
        degrees from level, give or take half of `spread`. One thinner than a pixel is drawn fainter, not broken."""
        np = _avgen_np
        r, out, n = self.random(202, seed), np.zeros((self.size, self.size), np.float32), self.size
        for _ in range(min(int(count), 5000)):
            cx, cy, a, l, s = r.rand(5)
            a = np.radians(angle + (a - 0.5) * spread)
            half, w = min(length * (0.4 + 1.2 * l), 0.9 * self.metres) * 0.5 / self.pixel, width / self.pixel
            dx, dy = np.cos(a), -np.sin(a)
            rx, ry = int(abs(dx) * half + w + 2), int(abs(dy) * half + w + 2)
            ox, oy = cx * n, cy * n
            ix, iy = np.arange(int(ox) - rx, int(ox) + rx + 1), np.arange(int(oy) - ry, int(oy) + ry + 1)
            px, py = (ix + 0.5 - ox)[None, :], (iy + 0.5 - oy)[:, None]
            along, off = np.abs(px * dx + py * dy) / max(half, 1.0), np.abs(py * dx - px * dy)
            m = np.clip(0.5 * max(w, 1.0) + 0.5 - off, 0.0, 1.0) * np.clip((1.0 - along) * 3.0, 0.0, 1.0)
            at = np.ix_(iy % n, ix % n)
            out[at] = np.maximum(out[at], (m * min(w, 1.0) * (0.35 + 0.65 * s)).astype(np.float32))
        return out

    def blocks(self, rows, columns, gap, thick, bevel=0.003, corner=0.004, shift=0.0, vary=0.0, tilt=0.0, lift=0.0, seed=0):
        """Bricks, plates, planks or slabs as one mesh over the tile (z up, tops near z = thick), for bake(). shift moves
        every other row by that share of a block (0.5 for brickwork; rows must then be even), or "random" gives each row
        its own. In metres: gap between blocks, thick, bevel (rounded rim), corner (rounded corners), vary (size and place
        differ by up to this), lift (height differs by up to this), tilt (one side higher than the other by up to this)."""
        rows, columns = int(rows), int(columns)
        if rows < 1 or columns < 1 or rows * columns > 600:
            raise ValueError("blocks: 1 to 600 blocks, not %d x %d" % (rows, columns))
        if shift != "random" and shift and rows % 2:
            raise ValueError("blocks: a shift of every other row needs an even number of rows to tile, not %d" % rows)
        w, d = self.metres / columns, self.metres / rows
        if min(w, d) - gap - 2.0 * vary < 4.0 * max(bevel, corner):
            raise ValueError("blocks: a block of %.3f x %.3f m is too small for this gap, vary, bevel and corner" % (w, d))
        r, bm = self.random(303, seed), bmesh.new()
        tag = bm.faces.layers.float.new("tile_id")
        for j in range(rows):
            move = r.rand() if shift == "random" else (float(shift) * (j % 2))
            for i in range(columns):
                q, one = r.rand(8), bmesh.new()
                sx, sy = w - gap - q[0] * vary, d - gap - q[1] * vary
                bmesh.ops.create_cube(one, size=1.0)
                for p in one.verts:
                    p.co = (p.co.x * sx, p.co.y * sy, p.co.z * thick)
                if corner > 0:
                    up = [e for e in one.edges if abs(e.verts[0].co.z - e.verts[1].co.z) > thick * 0.5]
                    bmesh.ops.bevel(one, geom=up, offset=corner, segments=5, profile=0.5, affect="EDGES")
                if bevel > 0:
                    top = [e for e in one.edges if min(p.co.z for p in e.verts) > 0]
                    bmesh.ops.bevel(one, geom=top, offset=min(bevel, thick * 0.9), segments=5, profile=0.5, affect="EDGES")
                x, y = (i + 0.5 + move) * w + (q[2] - 0.5) * vary, (j + 0.5) * d + (q[3] - 0.5) * vary
                for p in one.verts:
                    p.co.z += thick * 0.5 + (q[4] - 1.0) * lift + tilt * ((q[5] - 0.5) * p.co.x / sx + (q[6] - 0.5) * p.co.y / sy)
                    p.co.x, p.co.y = p.co.x + x, p.co.y + y
                me, first = bpy.data.meshes.new("block"), len(bm.faces)
                one.to_mesh(me)
                one.free()
                bm.from_mesh(me)
                bpy.data.meshes.remove(me)
                bm.faces.ensure_lookup_table()
                for f in bm.faces[first:]:
                    f.smooth, f[tag] = True, 0.05 + 0.95 * q[7]
        me = bpy.data.meshes.new(self.name + "_blocks")
        bm.to_mesh(me)
        bm.free()
        ob = bpy.data.objects.new(self.name + "_blocks", me)
        bpy.context.scene.collection.objects.link(ob)
        return ob

    def bake(self, objects, reach=None, floor=0.0):
        """Look straight down on real geometry standing on the tile (x and y from 0 to `metres`, z up) and keep what is seen:
        self.height (metres), self.occlusion (1 open, 0 shut in; `reach` is how far it looks, metres) and self.id (a random
        number per block, or per object; 0 on the ground at z = floor). What crosses an edge comes in at the other side."""
        np = _avgen_np
        objects = list(objects) if isinstance(objects, (list, tuple, set)) else [objects]
        sc, made, n = bpy.context.scene, [], self.size
        keep = (sc.render.engine, sc.cycles.samples, sc.cycles.use_adaptive_sampling, sc.cycles.seed, sc.render.threads_mode,
                sc.render.threads, {o.name: o.hide_render for o in sc.objects})
        image = low = mat = None
        try:
            graph = bpy.context.evaluated_depsgraph_get()
            mat = bpy.data.materials.new("_avgen_tile_measure")
            meshes, top, base = [], floor, floor
            for k, ob in enumerate(objects):
                me = bpy.data.meshes.new_from_object(ob.evaluated_get(graph))
                me.name = "_avgen_tile_part"
                me.transform(ob.matrix_world)
                if not me.polygons:
                    raise ValueError("bake: '%s' has no faces" % ob.name)
                if "tile_id" not in me.attributes:
                    me.attributes.new("tile_id", "FLOAT", "FACE").data.foreach_set(
                        "value", np.full(len(me.polygons), 0.05 + 0.95 * self.random(404, k).rand(), np.float32))
                me.materials.clear()
                me.materials.append(mat)
                z = np.empty(len(me.vertices) * 3, np.float32)
                me.vertices.foreach_get("co", z)
                top, base = max(top, float(z[2::3].max())), min(base, float(z[2::3].min()))
                meshes.append(me)
            m = self.metres
            ground = bpy.data.meshes.new("_avgen_tile_ground")
            ground.from_pydata([(-m, -m, floor), (2 * m, -m, floor), (2 * m, 2 * m, floor), (-m, 2 * m, floor)], [], [(0, 1, 2, 3)])
            ground.materials.append(mat)
            for o in sc.objects:
                o.hide_render = True
            for me in meshes:
                for ox in (-m, 0.0, m):
                    for oy in (-m, 0.0, m):
                        made.append(bpy.data.objects.new("_avgen_tile_copy", me))
                        made[-1].location = (ox, oy, 0.0)
            made.append(bpy.data.objects.new("_avgen_tile_copy", ground))
            flat = bpy.data.meshes.new("_avgen_tile_low")
            z = top + 0.01 * m
            flat.from_pydata([(0, 0, z), (m, 0, z), (m, m, z), (0, m, z)], [], [(0, 1, 2, 3)])
            flat.uv_layers.new(name="UVMap").data.foreach_set("uv", [0, 0, 1, 0, 1, 1, 0, 1])
            low = bpy.data.objects.new("_avgen_tile_low", flat)
            for o in made + [low]:
                sc.collection.objects.link(o)
            image = bpy.data.images.new("_avgen_tile_bake", n, n, float_buffer=True, is_data=True)
            span = max(top - floor, 1e-5)
            if mat.node_tree is None:
                mat.use_nodes = True
            t = mat.node_tree
            t.nodes.clear()
            new, link = t.nodes.new, t.links.new
            place, split, over = new("ShaderNodeNewGeometry"), new("ShaderNodeSeparateXYZ"), new("ShaderNodeMath")
            over.operation = "MULTIPLY_ADD"
            over.inputs[1].default_value, over.inputs[2].default_value = 1.0 / span, -floor / span
            link(place.outputs["Position"], split.inputs[0])
            link(split.outputs[2], over.inputs[0])
            ao, tagged, join = new("ShaderNodeAmbientOcclusion"), new("ShaderNodeAttribute"), new("ShaderNodeCombineColor")
            ao.samples, tagged.attribute_name = 8, "tile_id"
            ao.inputs["Distance"].default_value = reach if reach else max(3.0 * span, 2.0 * self.pixel)
            for i, s in enumerate((over.outputs[0], ao.outputs["AO"], tagged.outputs["Fac"])):
                link(s, join.inputs[i])
            glow, out = new("ShaderNodeEmission"), new("ShaderNodeOutputMaterial")
            link(join.outputs[0], glow.inputs[0])
            link(glow.outputs[0], out.inputs[0])
            seen = bpy.data.materials.new("_avgen_tile_low")
            if seen.node_tree is None:
                seen.use_nodes = True
            flat.materials.append(seen)
            node = seen.node_tree.nodes.new("ShaderNodeTexImage")
            node.image = image
            seen.node_tree.nodes.active = node
            sc.render.engine, sc.cycles.device = "CYCLES", "CPU"
            sc.cycles.samples, sc.cycles.use_adaptive_sampling, sc.cycles.seed = 16, False, self.seed & 0x7FFFFFFF
            sc.render.threads_mode, sc.render.threads = "FIXED", min(4, _avgen_os.cpu_count() or 1)
            bpy.context.view_layer.update()
            for o in bpy.context.view_layer.objects:
                o.select_set(o in made or o == low)
            bpy.context.view_layer.objects.active = low
            bpy.ops.object.bake(type="EMIT", use_selected_to_active=True, cage_extrusion=0.0, max_ray_distance=0.0, margin=0)
            a = np.empty(n * n * 4, np.float32)
            image.pixels.foreach_get(a)
            a = a.reshape(n, n, 4)[::-1]
            self.height = a[..., 0] * span + floor
            self.occlusion, self.id = np.clip(a[..., 1], 0.0, 1.0).copy(), np.clip(a[..., 2], 0.0, 1.0).copy()
            if float(a[..., 1].max()) <= 0.0:
                raise RuntimeError("bake: nothing was seen; are the objects inside x and y 0 to %g?" % m)
        finally:
            for o in made + ([low] if low else []):
                bpy.data.objects.remove(o)
            for block in (bpy.data.meshes, bpy.data.materials):
                for d in [d for d in block if d.users == 0 and d.name.startswith("_avgen_tile")]:
                    block.remove(d)
            if image:
                bpy.data.images.remove(image)
            sc.render.engine, sc.cycles.samples, sc.cycles.use_adaptive_sampling, sc.cycles.seed = keep[:4]
            sc.render.threads_mode, sc.render.threads = keep[4:6]
            for o in sc.objects:
                o.hide_render = keep[6].get(o.name, False)
        return self

    def save(self, colour, roughness, metallic=0.0, height=None, occlusion=None, relief=1.0):
        """Write the maps, a picture of the material and a check into art/materials/<name>/ and art/preview/. colour: sRGB,
        an array from ramp or mix, or one colour. roughness, metallic, occlusion: 0 to 1. height: metres (default: the
        baked one); the normal map is its slope times `relief`. Returns the check: read `problems` and `notes`."""
        np, n = _avgen_np, self.size
        full = lambda x: np.broadcast_to(np.asarray(x, np.float32), (n, n))
        height = self.height if height is None else height
        if height is None:
            raise ValueError("save: give a height in metres, or bake() something first")
        height = full(height)
        if not all(np.isfinite(np.asarray(x, np.float32)).all() for x in (height, roughness, metallic)):
            raise ValueError("save: a map holds a NaN or an infinity")
        colour = np.broadcast_to(_avgen_colour(colour), (n, n, 3))
        if occlusion is None:
            occlusion = self.occlusion
        if occlusion is None:                                      # how far below its surroundings a point lies
            r = max(6.0 * self.pixel, 0.01 * self.metres)
            occlusion = 1.0 - np.clip((self.blur(height, r) - height) / r * 1.5, 0.0, 0.8)
        gu = (np.roll(height, -1, 1) - np.roll(height, 1, 1)) * (relief / (2.0 * self.pixel))
        gv = (np.roll(height, -1, 0) - np.roll(height, 1, 0)) * (relief / (2.0 * self.pixel))
        normal = np.dstack([-gu, gv, np.ones_like(gu)])            # green up (OpenGL); the rows run down
        normal /= np.linalg.norm(normal, axis=2, keepdims=True)
        low, high = float(height.min()), float(height.max())
        orm = np.dstack([full(occlusion), full(roughness), full(metallic)])
        maps = {"baseColor": colour, "normal": normal * 0.5 + 0.5, "orm": orm, "height": (height - low) / max(high - low, 1e-9)}
        folder = _avgen_os.path.join(AVGEN_ART, "materials", self.name)
        _avgen_os.makedirs(folder, exist_ok=True)
        for slot in _AVGEN_TILE_SLOTS:
            _avgen_png(_avgen_os.path.join(folder, "%s_%s.png" % (self.name, slot)), maps[slot])
        sheet = _avgen_os.path.join(AVGEN_PREVIEW, self.name + "_tile.png")
        _avgen_png(sheet, self._sheet(colour, normal, orm, maps))
        source = None
        script = globals().get("_avgen_script")                    # the script this run was given: the material's source
        if script:
            _avgen_os.makedirs(_avgen_os.path.join(AVGEN_SRC, "blender"), exist_ok=True)
            source = _avgen_os.path.join(AVGEN_SRC, "blender", self.name + ".py")
            if _avgen_os.path.exists(source):
                _avgen_os.replace(source, source + "1")
            with open(source, "w", encoding="utf-8") as f:
                f.write(script)
        slope = float(np.degrees(np.arctan(np.percentile(np.hypot(gu, gv), 95))))
        report = avgen_tile_check(self.name, self.size)
        if slope > 55.0:
            report["notes"].append("steep: a twentieth of the surface leans more than %d degrees in the normal map; if "
                                   "that is not the shape itself, make the height's fine detail lower" % slope)
        if high - low > 0.5:
            report["problems"].append("height spans %.2f m; a height map's depth is at most 0.5" % (high - low))
            report["ok"] = False
        rel = lambda p: "art/" + _avgen_os.path.relpath(p, AVGEN_ART)
        report.update({"tileMetres": self.metres, "heightDepth": round(high - low, 5), "normalConvention": "opengl",
                       "size": n, "seed": self.seed, "preview": rel(sheet), "source": rel(source) if source else None,
                       "files": {s: "art/materials/%s/%s_%s.png" % (self.name, self.name, s) for s in _AVGEN_TILE_SLOTS}})
        with open(_avgen_os.path.join(folder, "handoff.json"), "w", encoding="utf-8") as f:
            f.write(_avgen_json.dumps(dict({"step": "blender.tile", "name": self.name}, **report), indent=2) + "\n")
        return report

    def _sheet(self, colour, normal, orm, maps):
        # Left: the material lit from the upper left, 4 tiles by 4, so a shape that gives the repeat away shows. Right: the
        # maps of one tile, and a corner of it at full size. Drawn with numpy, no render.
        np, c = _avgen_np, 256
        light, half = np.array([-0.55, 0.45, 0.70]), np.array([-0.30, 0.25, 0.92])
        light, half = light / np.linalg.norm(light), half / np.linalg.norm(half)
        base, rough, metal = _avgen_linear(colour), np.clip(orm[..., 1:2], 0.05, 1.0), np.clip(orm[..., 2:3], 0.0, 1.0)
        day = np.clip(normal @ light, 0.0, 1.0)[..., None]
        shine = 2.0 / rough ** 4
        spec = np.clip(normal @ half, 0.0, 1.0)[..., None] ** shine * (shine + 2.0) / 8.0 * day
        sky = 0.35 + 0.35 * np.clip(normal[..., 1:2] * 2.0 + 0.5, 0.0, 1.0)
        shade = np.clip(orm[..., 0:1], 0.0, 1.0)
        lit = base * (1.0 - metal) * (sky * shade * 0.6 + day * 1.1) + (0.04 * (1.0 - metal) + base * metal) * (spec + sky * shade * (metal + 0.1))
        lit = np.clip(lit, 0.0, 1.0)
        srgb = lambda x: np.where(x <= 0.0031308, x * 12.92, 1.055 * np.maximum(x, 1e-9) ** (1.0 / 2.4) - 0.055)
        k = self.size // c
        small = lambda x: x.reshape(c, k, c, k, -1).mean((1, 3))
        cells = [np.broadcast_to(small(np.asarray(maps[s])), (c, c, 3)) for s in _AVGEN_TILE_SLOTS]
        right = np.vstack([np.hstack(cells[:2]), np.hstack(cells[2:]), np.tile(srgb(lit), (max(1, 512 // self.size),) * 2 + (1,))[:512, :512]])
        return np.hstack([np.tile(srgb(small(lit)), (4, 4, 1)), right])

def _avgen_png(path, a):
    """An 8-bit PNG from numbers 0 to 1 (2D grey, or 3 channels), as they are: no colour management."""
    import struct, zlib
    np = _avgen_np
    q = np.round(np.clip(a, 0.0, 1.0) * 255.0).astype(np.uint8)
    grey = q.ndim == 2
    rows = np.zeros((q.shape[0], q.shape[1] * (1 if grey else 3) + 1), np.uint8)
    rows[:, 1:] = q.reshape(q.shape[0], -1)
    chunk = lambda t, d: struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d))
    with open(path, "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", q.shape[1], q.shape[0], 8, 0 if grey else 2, 0, 0, 0)) +
                chunk(b"IDAT", zlib.compress(rows.tobytes(), 6)) + chunk(b"IEND", b""))

def avgen_tile(name, size=1024, metres=1.0, seed=1):
    """Start a repeating material: noise, scratches, blocks and bakes that wrap, then save() its maps to art/materials/<name>/."""
    return _AvgenTile(name, size, metres, seed)

def avgen_tile_check(name, size=None):
    """Check a repeating material's maps: do the edges meet, are size and colour space right, is a map empty? Returns ok, problems, notes."""
    np = _avgen_np
    folder = name if _avgen_os.path.isabs(str(name)) else _avgen_os.path.join(AVGEN_ART, "materials", str(name))
    problems, notes, maps, sizes = [], [], {}, set()
    files = sorted(_avgen_os.listdir(folder)) if _avgen_os.path.isdir(folder) else []
    for slot in _AVGEN_TILE_SLOTS:
        found = [f for f in files if f.lower().endswith("_" + slot.lower() + ".png")]
        if not found:
            problems.append("no %s map (<name>_%s.png)" % (slot, slot))
            continue
        path = _avgen_os.path.join(folder, found[0])
        with open(path, "rb") as f:
            head = f.read(4096)
        image = bpy.data.images.load(path, check_existing=False)
        try:
            w, h = image.size
            if not w or not h:
                problems.append("%s cannot be read" % slot)
                continue
            image.colorspace_settings.name = "Non-Color"           # the numbers in the file, not what they mean
            a = np.empty(w * h * image.channels, np.float32)
            image.pixels.foreach_get(a)
            a = a.reshape(h, w, image.channels)[::-1, :, :3]
        finally:
            bpy.data.images.remove(image)
        sizes.add((w, h))
        if len(head) > 24 and head[24] != 8:
            problems.append("%s has %d bits a channel; it must have 8" % (slot, head[24]))
        if w != h or w & (w - 1) or w > 2048 or (size and w != size):
            problems.append("%s is %d x %d; it should be %s" % (slot, w, h, "%d x %d" % (size, size) if size else "square, a power of two, at most 2048"))
        if slot == "baseColor" and b"gAMA\x00\x01\x86\xa0" in head:
            problems.append("baseColor is marked as linear; colour is saved as sRGB")
        spread = a.std((0, 1))
        mean = a.mean((0, 1))
        maps[slot] = {"size": [w, h], "mean": [round(float(x), 3) for x in mean], "spread": [round(float(x), 3) for x in spread]}
        if slot == "normal":
            length = np.linalg.norm(a * 2.0 - 1.0, axis=2)
            if a.shape[2] < 3 or abs(float(length.mean()) - 1.0) > 0.06 or max(abs(mean[0] - 0.5), abs(mean[1] - 0.5)) > 0.08:
                problems.append("normal does not hold directions: flat should be 0.5, 0.5, 1 (is it saved as sRGB, or not a normal map?)")
            elif spread[:2].max() < 0.004:
                problems.append("normal is empty: the surface is flat")
        elif slot == "orm":
            if spread[:2].max() < 0.004:
                problems.append("orm is empty: occlusion (red) and roughness (green) are each one value")
            elif spread[1] < 0.01:
                notes.append("roughness is almost one value; a real surface varies")
        elif spread.max() < 0.004:
            problems.append("%s is empty: one value everywhere" % slot)
        elif slot == "baseColor" and not 0.10 < float(mean.mean()) < 0.92:
            notes.append("baseColor is very %s on average (%.2f); is it saved as linear?" % ("dark" if mean.mean() < 0.5 else "bright", mean.mean()))
        for axis, sides in ((1, "left and right"), (0, "top and bottom")):
            # The step over the edge, sixteenth by sixteenth, beside the steps next to it and the usual one inside.
            b = a if axis == 0 else a.swapaxes(0, 1)
            part = max(1, b.shape[1] // 16)
            cut = lambda d: d[:part * 16].reshape(16, part, -1)
            step = lambda d: np.abs(cut(d)).mean(1).max(1)         # any difference
            lean = lambda d: np.abs(cut(d).mean(1)).max(1)         # one that does not average out: a shift under fine grain
            inside = np.diff(b, axis=0)[::max(1, len(b) // 64)]
            for kind, least in ((step, 0.02), (lean, 0.01)):
                # The least of a few pixels either side: a thin joint lying on the edge differs only there, a cut goes on.
                over = np.min([kind(b[k] - b[-1 - k]) for k in range(6)], axis=0)
                near = np.maximum(kind(b[1] - b[0]), kind(b[-1] - b[-2]))
                usual = float(np.mean([kind(d) for d in inside]))
                if (over > 3.0 * np.maximum(near, usual) + least).any():
                    problems.append("%s does not tile: its %s edges do not meet (step %.3f, usually %.3f)" % (slot, sides, float(over.max()), usual))
                    break
    if len(sizes) > 1:
        problems.append("the maps differ in size: %s" % sorted(sizes))
    return {"ok": not problems, "problems": problems, "notes": notes, "maps": maps}

def avgen_tile_material(name):
    """A Blender material from art/materials/<name>/, wired so the glTF export keeps every map. Its name is <name>."""
    folder = _avgen_os.path.join(AVGEN_ART, "materials", name)
    m = bpy.data.materials.new(name)
    if m.node_tree is None:
        m.use_nodes = True
    t = m.node_tree
    t.nodes.clear()
    new, link = t.nodes.new, t.links.new
    def image(slot):
        x = new("ShaderNodeTexImage")
        x.image = bpy.data.images.load(_avgen_os.path.join(folder, "%s_%s.png" % (name, slot)), check_existing=True)
        x.image.colorspace_settings.name = "sRGB" if slot == "baseColor" else "Non-Color"
        return x.outputs[0]
    surface, out, split, bump = (new("ShaderNode" + k) for k in ("BsdfPrincipled", "OutputMaterial", "SeparateColor", "NormalMap"))
    group = bpy.data.node_groups.get("glTF Material Output")
    if group is None:                                              # the name the exporter looks for: occlusion's way out
        group = bpy.data.node_groups.new("glTF Material Output", "ShaderNodeTree")
        group.interface.new_socket("Occlusion", in_out="INPUT", socket_type="NodeSocketFloat")
    extra = new("ShaderNodeGroup")
    extra.node_tree = group
    link(image("baseColor"), surface.inputs["Base Color"])
    link(image("orm"), split.inputs[0])
    link(split.outputs[0], extra.inputs[0])
    link(split.outputs[1], surface.inputs["Roughness"])
    link(split.outputs[2], surface.inputs["Metallic"])
    link(image("normal"), bump.inputs["Color"])
    link(bump.outputs[0], surface.inputs["Normal"])
    link(surface.outputs[0], out.inputs[0])
    return m

def avgen_tile_uv(obj, metres, project=True):
    """Lay a tile `metres` wide on an object at its real size, each face from its nearest side; project=False only measures.
    Returns tiles across a typical metre and the stretch: 1 is none, `worst` is the worst twentieth of the surface."""
    np, me = _avgen_np, obj.data
    if project:
        layer = me.uv_layers.active or me.uv_layers.new(name="UVMap")
        place = obj.matrix_world
        turn = place.to_3x3().inverted_safe().transposed()
        for f in me.polygons:
            n = turn @ f.normal
            k = max(range(3), key=lambda i: abs(n[i]))
            for l in f.loop_indices:
                p = place @ me.vertices[me.loops[l].vertex_index].co
                q = ((p.y * (1 if n.x > 0 else -1), p.z), (p.x * (-1 if n.y > 0 else 1), p.z), (p.x, p.y * (1 if n.z > 0 else -1)))[k]
                layer.data[l].uv = (q[0] / metres, q[1] / metres)
    if me.uv_layers.active is None:
        raise ValueError("avgen_tile_uv: '%s' has no UV map" % obj.name)
    me.calc_loop_triangles()
    tri = np.array([t.loops[:] for t in me.loop_triangles])
    vert, uv, co = np.empty(len(me.loops), np.int64), np.empty(len(me.loops) * 2), np.empty(len(me.vertices) * 3)
    me.loops.foreach_get("vertex_index", vert)
    me.uv_layers.active.data.foreach_get("uv", uv)
    me.vertices.foreach_get("co", co)
    w = np.array(obj.matrix_world)[:3, :3]
    p, q = (co.reshape(-1, 3) @ w.T)[vert[tri]], uv.reshape(-1, 2)[tri] * metres
    a, b = p[:, 1] - p[:, 0], p[:, 2] - p[:, 0]
    la = np.maximum(np.linalg.norm(a, axis=1), 1e-12)
    x = (a * b).sum(1) / la
    y = np.maximum(np.linalg.norm(np.cross(a, b), axis=1) / la, 1e-12)
    du, dv = q[:, 1] - q[:, 0], q[:, 2] - q[:, 0]
    s = np.linalg.svd(np.stack([du / la[:, None], (dv - du * (x / la)[:, None]) / y[:, None]], 2), compute_uv=False)
    off, area = np.maximum(s[:, 0], 1.0 / np.maximum(s[:, 1], 1e-6)), 0.5 * la * y
    order = np.argsort(off)
    worst = off[order][min(np.searchsorted(np.cumsum(area[order]), 0.95 * area.sum()), len(off) - 1)]
    across = float((np.sqrt(s[:, 0] * s[:, 1]) * area).sum() / area.sum() / metres)
    return {"tilesPerMetre": round(across, 4), "worst": round(float(min(worst, 1e3)), 3)}
)PY";
    return text;
}

} // namespace avgen::ai
