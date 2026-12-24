"""Small CPU pictures: a shaded strip, a plain silhouette strip or film. Cycles on the CPU only."""
import math, os
import bpy
import numpy as np
from mathutils import Vector


def stage(size=(480, 480), samples=8, sky=(0.42, 0.45, 0.52)):
    sc = bpy.context.scene
    sc.render.engine = "CYCLES"
    sc.cycles.device = "CPU"
    sc.cycles.samples = samples
    sc.cycles.use_denoising = False
    sc.cycles.max_bounces = 2
    sc.render.use_persistent_data = True
    sc.render.resolution_x, sc.render.resolution_y = size
    sc.view_settings.view_transform = "Standard"
    w = bpy.data.worlds.new("w")
    sc.world = w
    w.use_nodes = True
    w.node_tree.nodes["Background"].inputs[0].default_value = (*sky, 1)
    sun = bpy.data.objects.new("sun", bpy.data.lights.new("sun", "SUN"))
    sun.data.energy, sun.rotation_euler = 3.0, (0.8, 0.25, 0.6)
    sc.collection.objects.link(sun)
    me = bpy.data.meshes.new("floor")
    me.from_pydata([(-20, -20, 0), (20, -20, 0), (20, 20, 0), (-20, 20, 0)], [], [(0, 1, 2, 3)])
    fl = bpy.data.objects.new("floor", me)
    m = bpy.data.materials.new("floor")
    m.use_nodes = True
    m.node_tree.nodes["Principled BSDF"].inputs[0].default_value = (0.22, 0.24, 0.27, 1)
    me.materials.append(m)
    sc.collection.objects.link(fl)
    cam = bpy.data.objects.new("cam", bpy.data.cameras.new("cam"))
    sc.collection.objects.link(cam)
    sc.camera = cam
    return cam


def aim(cam, target, azimuth=20, height=0.1, distance=5.0, lens=50):
    a = math.radians(azimuth)
    d = Vector((math.sin(a), -math.cos(a), height)).normalized()
    cam.location = Vector(target) + d * distance
    cam.rotation_euler = (-d).to_track_quat("-Z", "Y").to_euler()
    cam.data.lens = lens


def silhouettes(on=True):
    """Everything black on white: what is left is the pose."""
    sc = bpy.context.scene
    m = bpy.data.materials.new("black")
    m.use_nodes = True
    nt = m.node_tree
    nt.nodes.clear()
    e, o = nt.nodes.new("ShaderNodeEmission"), nt.nodes.new("ShaderNodeOutputMaterial")
    e.inputs[0].default_value = (0, 0, 0, 1)
    nt.links.new(e.outputs[0], o.inputs[0])
    bpy.context.view_layer.material_override = m if on else None
    bpy.data.objects["floor"].hide_render = on
    sc.world.node_tree.nodes["Background"].inputs[0].default_value = (1, 1, 1, 1)
    sc.cycles.samples = 2


def frames(folder, first, last, step):
    os.makedirs(folder, exist_ok=True)
    sc = bpy.context.scene
    for i, f in enumerate(range(first, last + 1, step)):
        sc.frame_set(f)
        sc.render.filepath = os.path.join(folder, "%04d.png" % i)
        bpy.ops.render.render(write_still=True)


def strip(path, at, cols=None):
    sc = bpy.context.scene
    ims = []
    for f in at:
        sc.frame_set(int(f))
        sc.render.filepath = path + ".tmp.png"
        bpy.ops.render.render(write_still=True)
        im = bpy.data.images.load(path + ".tmp.png")
        w, h = im.size
        ims.append(np.array(im.pixels[:], dtype=np.float32).reshape(h, w, 4))
        bpy.data.images.remove(im)
    os.remove(path + ".tmp.png")
    cols = cols or len(ims)
    rows = [np.concatenate(ims[i:i + cols] + [np.ones_like(ims[0])] * (cols - len(ims[i:i + cols])), axis=1) for i in range(0, len(ims), cols)]
    a = np.concatenate(rows[::-1], axis=0)
    o = bpy.data.images.new("strip", a.shape[1], a.shape[0])
    o.pixels = a.reshape(-1).tolist()
    o.filepath_raw, o.file_format = path, "PNG"
    o.save()
