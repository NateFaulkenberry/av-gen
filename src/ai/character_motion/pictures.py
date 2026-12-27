"""Small pictures of a take, drawn on the CPU: the poses, the movement, or the outline alone."""
import math
import os
import bpy
import numpy as np
from mathutils import Vector

ANGLES = {"front": 0.0, "three_quarter": 35.0, "side": 90.0, "back": 180.0, "three_quarter_left": -35.0}


def paint(name, rgb, shine=0.0):
    m = bpy.data.materials.new(name)
    m.use_nodes = True
    b = next(n for n in m.node_tree.nodes if n.type == "BSDF_PRINCIPLED")
    b.inputs["Base Color"].default_value = (*rgb, 1)
    b.inputs["Roughness"].default_value = 0.8
    return m


def stage(meshes, outline=False, width=300, height=380):
    """Plain clay on a plain floor, or black on white. Returns the camera."""
    sc = bpy.context.scene
    sc.render.engine = "CYCLES"
    sc.cycles.device = "CPU"
    sc.cycles.samples = 2 if outline else 8
    sc.cycles.use_denoising = False
    sc.cycles.max_bounces = 2
    sc.render.use_persistent_data = False  # kept from frame to frame, it turned a character with face shapes black for the rest of a film, about one frame in two thousand (Blender 5.2.1)
    sc.render.resolution_x, sc.render.resolution_y, sc.render.resolution_percentage = width, height, 100
    sc.render.image_settings.file_format = "PNG"
    sc.view_settings.view_transform = "Standard"
    w = bpy.data.worlds.new("sky")
    sc.world = w
    w.use_nodes = True
    bg = next(n for n in w.node_tree.nodes if n.type == "BACKGROUND")
    bg.inputs[0].default_value = (1, 1, 1, 1) if outline else (0.42, 0.45, 0.52, 1)
    cam = bpy.data.objects.new("cam", bpy.data.cameras.new("cam"))
    sc.collection.objects.link(cam)
    sc.camera = cam
    if outline:
        m = bpy.data.materials.new("black")
        m.use_nodes = True
        nt = m.node_tree
        nt.nodes.clear()
        e, o = nt.nodes.new("ShaderNodeEmission"), nt.nodes.new("ShaderNodeOutputMaterial")
        e.inputs[0].default_value = (0, 0, 0, 1)
        nt.links.new(e.outputs[0], o.inputs[0])
        bpy.context.view_layer.material_override = m
        return cam
    clay = paint("clay", (0.75, 0.62, 0.5))
    for o in meshes:
        o.data.materials.clear()
        o.data.materials.append(clay)
    sun = bpy.data.objects.new("sun", bpy.data.lights.new("sun", "SUN"))
    sun.data.energy, sun.rotation_euler = 3.0, (0.8, 0.25, 0.6)
    sc.collection.objects.link(sun)
    me = bpy.data.meshes.new("floor")
    me.from_pydata([(-200, -200, 0), (200, -200, 0), (200, 200, 0), (-200, 200, 0)], [], [(0, 1, 2, 3)])
    me.materials.append(paint("floor", (0.22, 0.24, 0.27)))
    sc.collection.objects.link(bpy.data.objects.new("floor", me))
    return cam


def bounds(arm, frames, meshes=()):
    """The box the joints stay in, wider by how far the skin stands out over the top joint at rest."""
    top = max((arm.matrix_world @ b.head_local).z for b in arm.data.bones)
    out = max([(o.matrix_world @ Vector(c)).z for o in meshes for c in o.bound_box] + [top]) - top
    lo, hi = np.full(3, 1e9), np.full(3, -1e9)
    for f in frames:
        bpy.context.scene.frame_set(f)
        p = np.array([(arm.matrix_world @ b.head)[:] for b in arm.pose.bones])
        lo, hi = np.minimum(lo, p.min(0)), np.maximum(hi, p.max(0))
    return lo - [out / 2, out / 2, 0.02 * (hi[2] - lo[2])], hi + [out / 2, out / 2, out]


def aim(cam, lo, hi, degrees, height=0.08, lens=70):
    sc = bpy.context.scene
    a = math.radians(degrees)
    d = Vector((math.sin(a), -math.cos(a), height)).normalized()
    size, mid = hi - lo, Vector((lo + hi) / 2)
    across = max(size[0] * abs(math.cos(a)) + size[1] * abs(math.sin(a)), 0.3 * size[2]) * 1.15
    up = max(size[2], 1e-3) * 1.12
    cam.data.lens, cam.data.sensor_fit, cam.data.sensor_width = lens, "HORIZONTAL", 36
    wide = 36 / lens
    tall = wide * sc.render.resolution_y / sc.render.resolution_x
    deep = max(size[0], size[1]) / 2
    cam.location = mid + d * (max(across / wide, up / tall) + deep)
    cam.data.clip_end = 1000 * max(size[2], 1)
    cam.rotation_euler = (-d).to_track_quat("-Z", "Y").to_euler()


def sheet(path, frames, fps, columns=0, before=None, numbered=False):
    """One picture per frame, side by side, each with its second written on it."""
    sc = bpy.context.scene
    sc.render.use_stamp = True
    for k in ("date", "time", "render_time", "frame", "frame_range", "memory", "hostname", "camera", "lens", "scene", "marker", "filename", "sequencer_strip"):
        if hasattr(sc.render, "use_stamp_" + k):
            setattr(sc.render, "use_stamp_" + k, False)
    sc.render.use_stamp_note, sc.render.use_stamp_labels, sc.render.stamp_font_size = True, False, 14
    ims, tmp = [], path + ".part.png"
    for i, f in enumerate(frames):
        sc.frame_set(int(f))
        if before:
            before(i, int(f))
        sc.render.stamp_note_text = ("%d:  " % (i + 1) if numbered else "") + "%.2f s" % ((f - 1) / fps)
        sc.render.filepath = tmp
        bpy.ops.render.render(write_still=True)
        im = bpy.data.images.load(tmp)
        w, h = im.size
        ims.append(np.array(im.pixels[:], dtype=np.float32).reshape(h, w, 4))
        bpy.data.images.remove(im)
    os.remove(tmp)
    cols = columns or min(6, len(ims))
    rows = [np.concatenate(ims[i:i + cols] + [np.ones_like(ims[0])] * (cols - len(ims[i:i + cols])), axis=1) for i in range(0, len(ims), cols)]
    a = np.concatenate(rows[::-1], axis=0)
    o = bpy.data.images.new("sheet", a.shape[1], a.shape[0])
    o.pixels.foreach_set(a.reshape(-1))
    o.filepath_raw, o.file_format = path, "PNG"
    o.save()
    return [a.shape[1], a.shape[0]]


def film(path, first, last, fps):
    sc = bpy.context.scene
    sc.frame_start, sc.frame_end, sc.render.fps, sc.render.fps_base = first, last, int(fps), 1.0
    if hasattr(sc.render.image_settings, "media_type"):
        sc.render.image_settings.media_type = "VIDEO"
    sc.render.image_settings.file_format = "FFMPEG"
    sc.render.ffmpeg.format, sc.render.ffmpeg.codec = "MPEG4", "H264"
    sc.render.ffmpeg.constant_rate_factor = "HIGH"
    sc.render.filepath = path
    bpy.ops.render.render(animation=True)
