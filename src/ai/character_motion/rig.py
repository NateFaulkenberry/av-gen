"""One control skeleton for any two-legged character, in headless Blender.

Every character gets the same control armature (the same bone names), built from its own joints. Clips are retargeted onto it, poses are
keyed on it, layers are stacked on it, and the result is written to the character's own bones, a key a frame. That last step works on
placements, so it does not care about bone names, bone rolls, or a skeleton whose bones are not each other's parents.

Axes: Blender's (Z up) in the character's own standard placement (bones.canonical): it faces -Y, so its left is +X, and its legs are 0.9
long. Angles are degrees (pitch forward, turn to its left, lean to its left). Hand places are (out, forward, up) in arm lengths from a
landmark, so a pose carries across bodies.
"""
import math
import bpy
import numpy as np
from mathutils import Euler, Matrix, Quaternion, Vector
from mathutils.bvhtree import BVHTree
import bones as names
from bones import FINGERS, SIDES


def rot(pitch=0.0, turn=0.0, lean=0.0):
    return Euler((math.radians(pitch), math.radians(lean), math.radians(turn)), "XYZ").to_quaternion()


def curves(action, slot):
    layer = action.layers[0] if action.layers else action.layers.new("Layer")
    strip = layer.strips[0] if layer.strips else layer.strips.new(type="KEYFRAME")
    return strip.channelbag(slot, ensure=True).fcurves


def new_action(obj, name):
    ad = obj.animation_data_create()
    a = bpy.data.actions.new(name)
    a.use_fake_user = True
    slot = a.slots.new(id_type="OBJECT", name=obj.name)
    ad.action = a
    ad.action_slot = slot
    return a, slot


def write_curve(fcs, path, index, frames, values, group=None, interp="LINEAR"):
    fc = fcs.find(path, index=index) or fcs.new(path, index=index)
    fc.keyframe_points.clear()
    fc.keyframe_points.add(len(frames))
    co = np.empty(len(frames) * 2)
    co[0::2], co[1::2] = frames, values
    fc.keyframe_points.foreach_set("co", co)
    code = {"CONSTANT": 0, "LINEAR": 1, "BEZIER": 2}[interp]
    fc.keyframe_points.foreach_set("interpolation", np.full(len(frames), code, dtype=np.int32))
    fc.update()
    return fc


class Character:
    """`roles` is bones.guess's answer: {"joints": {role: bone}, "spine": [bones]}. Nothing else is written per character."""

    def __init__(self, name, arm, roles, fps=30):
        self.name, self.arm, self.cfg, self.fps = name, arm, roles, fps
        self.to, self.unit, self.facing = names.canonical(arm, roles)
        self.meshes = [o for o in bpy.data.objects if o.type == "MESH" and
                       any(m.type == "ARMATURE" and m.object == arm for m in o.modifiers)]
        self._build()

    # ---- the control skeleton ----
    def _build(self):
        c, bones, mw = self.cfg, self.arm.data.bones, self.to @ self.arm.matrix_world
        self.mw = mw
        at = lambda b: mw @ bones[b].head_local
        J = {r: at(b) for r, b in c["joints"].items()}
        spine = ["spine%d" % (i + 1) for i in range(len(c["spine"]))]
        for r, b in zip(spine, c["spine"]):
            J[r] = at(b)
        self.spine, self.chest = spine, spine[-1]
        # parts the skeleton has no bone for are only points here; nothing is written for them
        J.setdefault("neck", J[self.chest].lerp(J["head"], 0.7))
        for s, k in SIDES:
            J.setdefault("shoulder." + s, J["neck"].lerp(J["upperarm." + s], 0.25))
        self.J = J
        self.role_of = {b: r for r, b in c["joints"].items()}
        self.role_of.update(zip(c["spine"], spine))
        self.role_of.update(names.follow(self.arm, c, at))
        self.palm, ends = self._palms(at)
        data = bpy.data.armatures.new(self.name + "_controls")
        ctl = bpy.data.objects.new(self.name + "_controls", data)
        bpy.context.scene.collection.objects.link(ctl)
        for o in bpy.context.view_layer.objects:
            o.select_set(False)
        bpy.context.view_layer.objects.active = ctl
        ctl.select_set(True)
        bpy.ops.object.mode_set(mode="EDIT")
        eb = data.edit_bones

        def add(n, head, tail, parent):
            b = eb.new(n)
            b.head = head
            b.tail = tail if (Vector(tail) - Vector(head)).length > 1e-3 else Vector(head) + Vector((0, 0, 0.05))
            b.parent = eb[parent] if parent else None
            b.use_connect = False
            return b
        add("root", (0, 0, 0), (0, -0.2, 0), None)
        add("hips", J["hips"], J["hips"] + Vector((0, 0, 0.1)), "root")
        prev = "hips"
        for i, r in enumerate(spine):
            nxt = J[spine[i + 1]] if i + 1 < len(spine) else J["neck"]
            add(r, J[r], nxt, prev)
            prev = r
        add("neck", J["neck"], J["head"], prev)
        add("head", J["head"], J["head"] + Vector((0, 0, 0.2)), "neck")
        self.roles = ["hips"] + spine + ["neck", "head"]
        self.finger_bones = []
        for s, k in SIDES:
            for r, nxt, p in (("shoulder", "upperarm", self.chest), ("upperarm", "forearm", "shoulder." + s), ("forearm", "hand", "upperarm." + s)):
                add(r + "." + s, J[r + "." + s], J[nxt + "." + s], p)
            wrist = J["hand." + s]
            hand_end = ends[s]
            add("hand." + s, wrist, hand_end, "forearm." + s)
            for r, nxt, p in (("thigh", "shin", "hips"), ("shin", "foot", "thigh." + s)):
                add(r + "." + s, J[r + "." + s], J[nxt + "." + s], p)
            toe = J.get("toe." + s, J["foot." + s] + Vector((0, -0.12, -0.06)))
            add("foot." + s, J["foot." + s], toe, "shin." + s)
            self.roles += [r + "." + s for r in ("shoulder", "upperarm", "forearm", "hand", "thigh", "shin", "foot")]
            if "toe." + s in J:
                add("toe." + s, toe, toe + Vector((0, -0.06, 0)), "foot." + s)
                self.roles.append("toe." + s)
            for f in FINGERS:
                p = "hand." + s
                chain = [J["%s%d.%s" % (f, i, s)] for i in (1, 2, 3) if "%s%d.%s" % (f, i, s) in J]
                for i, h in enumerate(chain):
                    if i + 1 < len(chain):
                        t = chain[i + 1]
                    else:
                        t = h + (h - chain[i - 1] if i else h - wrist)
                    r = "%s%d.%s" % (f, i + 1, s)
                    add(r, h, t, p)
                    self.roles.append(r)
                    self.finger_bones.append((r, f, i, s))
                    p = r
            # inverse-kinematics targets
            add("ik_hand." + s, wrist, hand_end, None)
            add("ik_foot." + s, J["foot." + s], toe, "root")
            hip, knee, ank = J["thigh." + s], J["shin." + s], J["foot." + s]
            add("pole_knee." + s, knee + Vector((0, -0.6, 0)), knee + Vector((0, -0.7, 0)), "ik_foot." + s)
            sh, el = J["upperarm." + s], J["forearm." + s]
            self.arm_len = (el - sh).length + (wrist - el).length
            add("pole_elbow." + s, el + Vector((k * 0.15, 0.55, -0.25)), el + Vector((k * 0.15, 0.6, -0.25)), None)
        bpy.ops.object.mode_set(mode="OBJECT")
        self.ctl = ctl
        for pb in ctl.pose.bones:
            pb.rotation_mode = "QUATERNION"
        self.leg_len = (J["thigh.L"] - J["shin.L"]).length + (J["shin.L"] - J["foot.L"]).length
        self.anchors = ["root", "hips", self.chest, "head", "shin.L", "shin.R", "thigh.L", "thigh.R"]
        if self.spine[0] != self.chest:  # what a hand on the belly rides on
            self.anchors.append(self.spine[0])
        for s, _ in SIDES:
            for limb, a, b, tgt, pole in (("arm", "upperarm", "forearm", "ik_hand", "pole_elbow"), ("leg", "thigh", "shin", "ik_foot", "pole_knee")):
                pb = ctl.pose.bones[b + "." + s]
                k = pb.constraints.new("IK")
                k.name = "ik"
                k.target = ctl
                k.subtarget = tgt + "." + s
                k.pole_target = ctl
                k.pole_subtarget = pole + "." + s
                k.chain_count = 2
                k.iterations = 200
                k.pole_angle = self._pole_angle(a + "." + s, b + "." + s, pole + "." + s)
                end = ctl.pose.bones[("hand." if limb == "arm" else "foot.") + s]
                cr = end.constraints.new("COPY_ROTATION")
                cr.name = "ik"
                cr.target = ctl
                cr.subtarget = tgt + "." + s
            for pbn in ("ik_hand." + s, "pole_elbow." + s):
                k = ctl.pose.bones[pbn].constraints.new("ARMATURE")
                k.name = "anchors"
                for a in self.anchors:
                    t = k.targets.new()
                    t.target, t.subtarget, t.weight = ctl, a, 1.0 if a == self.chest else 0.0
        self.rest = {b.name: b.matrix_local.copy() for b in ctl.data.bones}
        self._calibrate()

    def _palms(self, at):
        """The way each palm looks at rest, and where the hand ends: from where the index and little fingers leave the hand, or, for a hand
        with no fingers, from how the arm hangs (palms face down on arms held out, and in on arms held down)."""
        J, palm, ends = self.J, {}, {}
        for s, k in SIDES:
            wrist = J["hand." + s]
            d = (wrist - J["forearm." + s]).normalized()
            first = lambda f: J.get(f + "1." + s)
            mid = first("middle") or first("ring") or first("index")
            if first("index") and first("pinky") and mid and (first("index") - first("pinky")).length > 1e-4:
                f, i = (mid - wrist).normalized(), (first("index") - first("pinky")).normalized()
                palm[s] = (f.cross(i) if s == "L" else i.cross(f)).normalized()
            else:
                n = Vector((-k * abs(d.z), 0, -abs(d.x) - 1e-3))
                palm[s] = (n - d * n.dot(d)).normalized()
            ends[s] = mid.copy() if mid and (mid - wrist).length > 0.02 else wrist + d * 0.1
        return palm, ends

    def _calibrate(self):
        """Bend every limb a little and turn its pole angle until the joint really points at the pole; the closed formula is not
        reliable for a limb that is straight at rest."""
        pbs = self.ctl.pose.bones
        self.pole_error, self.bent = {}, {}
        for s, _ in SIDES:  # Blender's solver starts from the pose it finds and may bend a straight limb either way: leave it bent the right way
            for a, b, pole in (("upperarm.", "forearm.", "pole_elbow."), ("thigh.", "shin.", "pole_knee.")):
                r = self.rest[b + s]
                d = r.to_3x3().col[1].normalized()
                u = self.rest[pole + s].to_translation() - r.to_translation()
                ax = d.cross(-(u - d * u.dot(d)).normalized())
                q = r.to_quaternion()
                self.bent[b + s] = q.inverted() @ Quaternion(ax, math.radians(40)) @ q
                self.bent[a + s] = Quaternion()
        self.prebend()
        for s, _ in SIDES:
            for a, b, tgt, pole in (("upperarm.", "forearm.", "ik_hand.", "pole_elbow."), ("thigh.", "shin.", "ik_foot.", "pole_knee.")):
                rt = self.rest[tgt + s]
                root, end = self.rest[a + s].to_translation(), rt.to_translation()
                pbs[tgt + s].location = rt.to_3x3().inverted() @ ((root - end) * 0.25)
                k = pbs[b + s].constraints["ik"]

                def off():
                    bpy.context.view_layer.update()
                    r, e, p, m = pbs[a + s].head, pbs[b + s].tail, pbs[pole + s].head, pbs[b + s].head
                    ax = (e - r).normalized()
                    u, v = ((x - r) - ax * (x - r).dot(ax) for x in (m, p))
                    return math.atan2(u.cross(v).dot(ax), u.dot(v))
                best = None
                for start in (0.0, math.pi / 2, math.pi, -math.pi / 2):
                    k.pole_angle = start
                    for sign in (1, -1):
                        k.pole_angle = start
                        d = off()
                        k.pole_angle = (start + sign * d + math.pi) % (2 * math.pi) - math.pi
                        e = abs(off())
                        if best is None or e < best[0]:
                            best = (e, k.pole_angle)
                k.pole_angle = best[1]
                self.pole_error[b + s] = round(math.degrees(best[0]), 2)
                pbs[tgt + s].location = (0, 0, 0)
        bpy.context.view_layer.update()

    def prebend(self):
        for b, q in self.bent.items():
            self.ctl.pose.bones[b].rotation_quaternion = q

    def _pole_angle(self, a, b, pole):
        B = self.ctl.data.bones
        base, tip, p = B[a], B[b], B[pole].head_local
        axis = base.tail_local - base.head_local
        n = (tip.tail_local - base.head_local).cross(p - base.head_local)
        proj = n.cross(axis)
        x = base.matrix_local.to_3x3().col[0]
        ang = x.angle(proj)
        return -ang if x.cross(proj).angle(axis) < 1 else ang

    # ---- keys ----
    def begin(self, name):
        self.action, self.slot = new_action(self.ctl, name)
        return self.action

    def f(self, t):
        return 1.0 + t * self.fps

    def _key_q(self, bone, t, q, ease="BEZIER"):
        pb = self.ctl.pose.bones[bone]
        last = getattr(self, "_last", {})
        if (self.action.name, bone) in last:
            q.make_compatible(last[(self.action.name, bone)])
        last[(self.action.name, bone)] = q.copy()
        self._last = last
        pb.rotation_quaternion = q
        pb.keyframe_insert("rotation_quaternion", frame=self.f(t), group=bone)

    def turn(self, bone, t, pitch=0.0, turn=0.0, lean=0.0):
        r = self.rest[bone].to_quaternion()
        self._key_q(bone, t, r.inverted() @ rot(pitch, turn, lean) @ r)

    def ease(self, bones, seconds, weights=(1, 2, 3, 2, 1)):
        """These bones' turns as they are now, a key a frame, with the corners taken off: a weight on a neck does not change its speed in one frame."""
        fcs, n = curves(self.action, self.slot), int(round(seconds * self.fps)) + 1
        k, m = np.array(weights) / sum(weights), len(weights) // 2
        for b in bones:
            path = 'pose.bones["%s"].rotation_quaternion' % b
            fc = [fcs.find(path, index=i) for i in range(4)]
            if any(c is None for c in fc):
                continue
            q = np.array([[c.evaluate(1 + f) for c in fc] for f in range(n)])
            q /= np.linalg.norm(q, axis=1, keepdims=True)
            for f in range(1, n):
                if q[f] @ q[f - 1] < 0:
                    q[f] *= -1
            q = np.stack([np.convolve(np.pad(q[:, i], m, mode="edge"), k, "valid") for i in range(4)], 1)
            q /= np.linalg.norm(q, axis=1, keepdims=True)
            for i in range(4):
                write_curve(fcs, path, i, np.arange(1, n + 1, dtype=float), q[:, i], group=b)

    def move(self, bone, t, x=0.0, y=0.0, z=0.0):
        pb = self.ctl.pose.bones[bone]
        pb.location = self.rest[bone].to_3x3().inverted() @ Vector((x, y, z))
        pb.keyframe_insert("location", frame=self.f(t), group=bone)

    def ik(self, limb, s, t, value):
        for b in (("forearm." if limb == "arm" else "shin.") + s, ("hand." if limb == "arm" else "foot.") + s):
            k = self.ctl.pose.bones[b].constraints["ik"]
            k.influence = value
            k.keyframe_insert("influence", frame=self.f(t))

    def landmark(self, name, s):
        J = self.J
        return {"shoulder": J["upperarm." + s], "hip": J["thigh." + s], "knee": J["shin." + s], "head": J["head"], "chest": J["neck"],
                "belly": J["spine1"], "root": Vector((0, 0, 0))}[name]

    def hand(self, s, t, at, place, anchor=None, fingers=None, palm=None, elbow=None):
        """The wrist at `place` (out, forward, up; arm lengths) from landmark `at`, following `anchor`; `fingers` and `palm` are
        directions in the same (out, forward, up)."""
        k = 1.0 if s == "L" else -1.0
        conv = lambda v: Vector((v[0] * k, -v[1], v[2]))
        side = s
        if at.endswith("*"):  # the other side's landmark
            at, side = at[:-1], "R" if s == "L" else "L"
        p = self.landmark(at, side) + conv(place) * self.arm_len
        anchor = anchor or {"shoulder": self.chest, "hip": "hips", "knee": "shin." + side, "head": "head", "chest": self.chest,
                            "belly": self.spine[0], "root": "root"}[at]
        b = "ik_hand." + s
        rest = self.rest[b]
        f0 = (rest.to_3x3().col[1]).normalized()
        n0 = Vector(self.palm[s]).normalized()
        q = rest.to_quaternion()
        if fingers is not None:
            f1, n1 = conv(fingers).normalized(), conv(palm).normalized()
            q = frame(f1, n1) @ frame(f0, n0).inverted() @ q
        m = Matrix.Translation(p) @ q.to_matrix().to_4x4()
        basis = rest.inverted() @ m
        pb = self.ctl.pose.bones[b]
        pb.location = basis.to_translation()
        pb.keyframe_insert("location", frame=self.f(t), group=b)
        self._key_q(b, t, basis.to_quaternion())
        self._weights(b, t, anchor)
        self.told.setdefault(s, {})[round(self.f(t) - 1.0, 3)] = (anchor, tuple(basis.to_translation()), tuple(basis.to_quaternion()), elbow is not None)
        e = "pole_elbow." + s
        if elbow is None:  # out and down; behind for an arm that hangs, as one does: out there would be an arm wrung round, with a long way back
            down = min(max((-(p - self.landmark("shoulder", s)).normalized().z - 0.75) / 0.2, 0.0), 1.0)
            down = down * down * (3 - 2 * down)
            elbow = [a + (b - a) * down for a, b in zip((0.7, -0.1, -0.9), (0.3, -1.0, -0.1))]
        ep = conv(elbow) * self.arm_len + self.landmark("shoulder", s)
        self.ctl.pose.bones[e].location = self.rest[e].to_3x3().inverted() @ (ep - self.rest[e].to_translation())
        self.ctl.pose.bones[e].keyframe_insert("location", frame=self.f(t), group=e)
        self._weights(e, t, self.chest)  # said, though it never changes: what no pose says goes to nothing with a clip that fades, and the elbow lets go of the body
        self.ik("arm", s, t, 1.0)

    told = {}  # {side: {frame: where the hand was asked to be}}, of the performance being built
    lent = {}  # {side: [(first second, last)]}: where a clip has the arm

    def _weights(self, b, t, anchor):
        k = self.ctl.pose.bones[b].constraints["anchors"]
        for i, a in enumerate(self.anchors):
            w = 1.0 if a == anchor else 0.0
            tr = k.targets[i]
            tr.weight = w
            self.ctl.keyframe_insert('pose.bones["%s"].constraints["anchors"].targets[%d].weight' % (b, i), frame=self.f(t), group=b)

    def foot(self, s, t, out=0.0, forward=0.0, up=0.0, turn=0.0, pitch=0.0):
        """The foot moved from where it stands at rest, and turned; planted when `up` is 0. `pitch` lifts the heel off the ground about the ball of
        the foot (above 0), or the toes about the heel (below 0)."""
        k = 1.0 if s == "L" else -1.0
        b = "ik_foot." + s
        ball = self.toe_at(s) - self.J["foot." + s]
        about = Vector((0, ball.y, ball.z)) if pitch > 0 else Vector((0, 0.05, ball.z))
        d = about - Euler((math.radians(pitch), 0, 0)).to_matrix() @ about
        self.move(b, t, out * k + d.x, -forward + d.y, up + d.z)
        r = self.rest[b].to_quaternion()
        self._key_q(b, t, r.inverted() @ rot(pitch, turn, 0) @ r)
        self.ik("leg", s, t, 1.0)

    def toe_at(self, s):
        return self.J.get("toe." + s, self.J["foot." + s] + Vector((0, -0.12, -0.06)))

    def curl(self, s, t, amount, thumb=None):
        for r, f, i, side in self.finger_bones:
            if side != s:
                continue
            c = (thumb if (f == "thumb" and thumb is not None) else amount * (0.6 if f == "thumb" else 1.0))
            rest = self.rest[r]
            fd = rest.to_3x3().col[1].normalized()
            axis = fd.cross(Vector(self.palm[s]).normalized())
            if axis.length < 1e-3:
                continue
            q = Quaternion(axis.normalized(), math.radians(75 * c * (0.8 if i == 0 else 1.0)))
            q0 = rest.to_quaternion()
            self._key_q(r, t, q0.inverted() @ q @ q0)

    SPINE_LAG, HEAD_LAG, HAND_LAG = 0.045, 0.08, 0.07

    def pose(self, t, hips=(0, 0, 0), hips_turn=(0, 0, 0), spine=(0, 0, 0), head=(0, 0, 0), shoulders=None, hands=None, curl=None, lead=0.0):
        """One storytelling pose. Parts arrive one after another (hips, chest, head, hands), which is what overlapping action is;
        `lead` moves the head ahead of the body instead (attention arrives before the turn)."""
        self.move("hips", t, hips[0], -hips[1], hips[2])
        self.turn("hips", t, *hips_turn)
        n = len(self.spine)
        for i, b in enumerate(self.spine):
            w = (i + 1) / (n * (n + 1) / 2)
            self.turn(b, t + self.SPINE_LAG * (i + 1) / n, *(v * w for v in spine))
        for b, w in (("neck", 0.4), ("head", 0.6)):
            self.turn(b, max(0.0, t + self.HEAD_LAG - lead), *(v * w for v in head))
        for s, k in SIDES:
            up, fwd = (shoulders or {}).get(s, (0, 0)) if isinstance(shoulders, dict) else (shoulders or (0, 0))
            self.turn("shoulder." + s, t + self.SPINE_LAG, 0, -k * fwd, -k * up)
            h = (hands or {}).get(s)
            if h:
                self.hand(s, t + self.HAND_LAG, **h)
            c = (curl or {}).get(s) if isinstance(curl, dict) else curl
            if c is not None:
                self.curl(s, t + self.HAND_LAG + 0.04, c)

    # ---- layers ----
    def layer(self, action, start=0.0, blend="COMBINE", speed=1.0, blend_in=0.0, blend_out=0.0, influence=None, end=None, hold=False):
        ad = self.ctl.animation_data
        tr = ad.nla_tracks.new()
        tr.name = action.name
        st = tr.strips.new(action.name, int(round(self.f(start))), action)
        st.action_slot = action.slots[0]
        st.frame_start = self.f(start)
        st.scale = 1.0 / speed
        if end is not None:  # a loop repeats, a one-shot is cut
            if hold:
                st.action_frame_end = min(st.action_frame_end, st.action_frame_start + (end - start) * speed * self.fps)
            else:
                st.repeat = max(0.1, (end - start) * self.fps / ((st.action_frame_end - st.action_frame_start) / speed))
        st.blend_type = blend
        st.extrapolation = "HOLD" if blend == "REPLACE" and end is None else "NOTHING"
        st.blend_in, st.blend_out = blend_in * self.fps, blend_out * self.fps
        if influence:
            st.use_animated_influence = True
            fc = st.fcurves.find("influence")
            for t, v in influence:
                fc.keyframe_points.insert(self.f(t), v)
        return st

    def solo(self):
        self.ctl.animation_data.action = None

    # ---- the bake ----
    def sample(self, seconds):
        """Every control's placement on every frame, then the feet, the hips and the arms put right."""
        sc = bpy.context.scene
        for pb in self.ctl.pose.bones:  # what no key speaks for rests, and does not stay as the last clip looked at left it
            pb.matrix_basis = Matrix()
        self.prebend()
        self.cleared = {}
        n = int(round(seconds * self.fps)) + 1
        out = {r: [] for r in self.roles + ["root"] + [x + s for s in "LR" for x in ("pole_elbow.", "pole_knee.", "ik_foot.", "ik_hand.")]}
        on_leg = {(s, a): self.ctl.pose.bones["ik_hand." + s].constraints["anchors"].targets[i]
                  for s, _ in SIDES for i, a in enumerate(self.anchors) if a[:-2] in ("thigh", "shin")}
        self.on_leg = {k: np.zeros(n) for k in on_leg}  # how much of each hand goes with a leg
        for i in range(n):
            sc.frame_set(1 + i)
            for r in out:
                out[r].append(np.array(self.ctl.matrix_world @ self.ctl.pose.bones[r].matrix))
            for k, t in on_leg.items():
                self.on_leg[k][i] = t.weight
        self.S = {r: np.array(v) for r, v in out.items()}
        self._legs()
        self._toes()
        for s, _ in SIDES:
            if self.way > 1 and self.flows.get(s) and not self.rough:
                import ways
                arm = [r for r in self.S if r.startswith(("shoulder.", "upperarm.", "forearm.", "hand.")) and r[-1] == s] + [r for r, _, _, side in self.finger_bones if side == s]
                before = {r: self.S[r].copy() for r in arm}
                self.overlap = {}
                for _ in range(12):
                    self.S.update({r: v.copy() for r, v in before.items()})
                    self._arm(s)
                    into = [f for f in ways.touches(self, s) if self.overlap.get(f, 0) < len(ways.OVERLAP) - 1]
                    if not into:
                        break
                    self.overlap = {**self.overlap, **{f: self.overlap.get(f, 0) + 1 for f in into}}
                    # strokes that hardly run together stop harder than the keys do: such a reach goes from key to key
                    for parts in self.flows[s]:
                        at = [int(round(b * self.fps)) for _, b, _ in parts[:-1]]
                        if any(ways.OVERLAP[self.overlap.get(f, 0)] < 0.5 for f in at):
                            self.overlap.update({f: len(ways.OVERLAP) - 1 for f in at})
            else:
                self._arm(s)
        if self.lead_root:
            self._carry()
        return n

    def _arm(self, s):
        """One arm put right, on the way and where it lies."""
        self._steady_arm(s)
        for free in (self._free_hand, self._free_elbow) if self.clear and not self.rough else ():
            if free(s):
                self._steady_arm(s, again=True)
        hand = ["hand." + s] + [r for r, _, _, side in self.finger_bones if side == s]
        before = {r: self.S[r].copy() for r in hand + ["upperarm." + s, "forearm." + s]}
        self._lie(s)
        if self.way > 1 and not self.rough:
            import ways
            go = ways.clear_legs(self, s)
            if go is not None:
                self.S.update(before)
                for r in hand:
                    self.S[r][:, :3, 3] += go
                self._steady_arm(s, again=True)
                self._lie(s)

    overlap = {}  # {frame of a place on a reach: how much less the strokes there run into each other} (`ways`)

    def _lie(self, s):
        """The hand as it lies, where it does."""
        if self.lies.get(s):
            import lying
            lying.with_leg(self, s, self.slides.get(s, ()))
            lying.flatten(self, s, self.lies.get(s, ()))
            lying.keep_out(self, s)

    flows = {}  # {side: [[(first second, last) of each stroke] of each reach]}: strokes that run together (`ways`)
    way = 2  # 1: as performances were made before ADR-3387, for one that was approved then and is built again
    lies = {}  # {side: [(first second, last)]}: when a hand rests on something, as `acting.poses` has it (`lying`)
    slides = {}  # {side: [(first second, last, leg)]}: when it goes from one place to another of the leg it lies on
    cleared = {}  # {side: how far its hand was moved on each frame}
    rough = False  # a pass that only looks where everybody is: `clear` waits for the last
    clear = ()  # [(first second, last)]: a clip's hands and forearms are kept out of the body there
    filmed = ()  # [(first second, last)] of the clips read from a film: their feet are laid down flat, and a hand in the head counts for more
    lead_root = False  # a clip that goes somewhere with no path beside it: its own hips say where the body goes

    def _carry(self):
        h = self.S["hips"][:, :2, 3] - self.S["root"][:, :2, 3]
        if np.linalg.norm(h - h[0], axis=1).max() < 0.5:
            return
        r = int(self.fps)
        k = np.exp(-0.5 * (np.arange(-r, r + 1) / (0.25 * self.fps)) ** 2)
        pad = lambda v: np.concatenate([2 * v[0] - v[r:0:-1], v, 2 * v[-1] - v[-2:-r - 2:-1]]) if len(v) > r + 1 else np.pad(v, r, mode="edge")
        for a in range(2):
            v = np.convolve(pad(h[:, a]), k / k.sum(), "valid")
            self.S["root"][:, a, 3] += v - v[0]

    stands = None  # {side: [(first, last)]}, frames from 0: where a performance itself says each foot stands; None: found from the movement

    def _legs(self):
        """Feet that stand are held where they stand, the hips come down as far as the legs need to reach them, and the legs are solved again."""
        S, L = self.S, {}
        want = {}
        for s, _ in SIDES if self.filmed else ():
            self._lay(s)
        for s, _ in SIDES:
            F = S["foot." + s][:, :3, 3]
            target = S["ik_foot." + s][:, :3, 3]
            toe = S["toe." + s][:, :3, 3] if "toe." + s in S else F
            want[s] = target + self._hold(s, toe + target - F, target[:, 2])
            if s in self._soles("foot"):  # a foot the source tilts does not go into the floor with its edge or its heel
                local, floor = self._soles("foot")[s]
                sole = np.einsum("fj,pj->fp", S["foot." + s][:, 2], local).min(1) - F[:, 2] + want[s][:, 2]
                want[s][:, 2] += np.maximum(0, floor - sole)
            L[s] = ((self.J["shin." + s] - self.J["thigh." + s]).length + (self.J["foot." + s] - self.J["shin." + s]).length) * 0.9985
        n = len(S["hips"])
        need = np.zeros(n)
        for s, _ in SIDES:
            d = S["thigh." + s][:, :3, 3] - want[s]
            flat = np.linalg.norm(d[:, :2], axis=1)
            need = np.maximum(need, d[:, 2] - np.sqrt(np.maximum(L[s] ** 2 - flat ** 2, 0.0)))
        need = np.maximum(need, 0)
        if need.max() > 1e-5:  # down before it is needed and up after it, never a dip
            pad = np.pad(need, 8, mode="edge")
            wide = np.array([pad[i:i + 9].max() for i in range(4, 4 + n)])
            k = np.exp(-0.5 * (np.arange(-4, 5) / 2.0) ** 2)
            need = np.convolve(np.pad(wide, 4, mode="edge"), k / k.sum(), "valid")
        self.drop = need
        was = {a: S[a].copy() for a in {a for _, a in self.on_leg}}
        legs = tuple(r + "." + s for s, _ in SIDES for r in ("shin", "foot", "toe", "ik_foot"))
        for r in S:
            if r != "root" and r not in legs:
                S[r][:, 2, 3] -= need
        for s, _ in SIDES:
            H, K, F = (S[r + "." + s] for r in ("thigh", "shin", "foot"))
            lift = np.zeros((n, 3))
            lift[:, 2] = need
            turned, sides = self._knee_side(s, H, K, F, lift)
            before = F[:, :3, 3].copy()
            for f in range(n):
                hip, kn, an, an2 = Vector(H[f, :3, 3]), Vector(K[f, :3, 3]), Vector(before[f]), Vector(want[s][f])
                hip0 = hip + Vector((0, 0, need[f]))
                if (an2 - an).length < 1e-6 and need[f] < 1e-7 and not turned[f]:
                    continue
                la, lb = (kn - hip0).length, (an - kn).length
                side = Vector(sides[f])
                x = (an2 - hip).normalized()
                D = min(max((an2 - hip).length, abs(la - lb) + 1e-4), (la + lb) * 0.9998)
                side = (side - x * side.dot(x)).normalized()
                q = (la * la - lb * lb + D * D) / (2 * D)
                kn2 = hip + x * q + side * math.sqrt(max(0.0, la * la - q * q))
                an2 = hip + x * D
                for M, o, d in ((H, kn - hip0, kn2 - hip), (K, an - kn, an2 - kn2)):
                    M[f, :3, :3] = np.array(o.rotation_difference(d).to_matrix()) @ M[f, :3, :3]
                K[f, :3, 3] = kn2
                F[f, :3, 3] = an2
            if "toe." + s in S:
                S["toe." + s][:, :3, 3] += F[:, :3, 3] - before
        if self.way > 1:
            self._ride(was)

    def _ride(self, was):
        """A leg that was solved again has gone from under the hand that lies on it, or into it: the hand goes along. `was`: the legs before."""
        S, n = self.S, len(self.S["hips"])
        for s, _ in SIDES:
            hand = [r for r in ["ik_hand." + s, "hand." + s] + [x for x, _, _, side in self.finger_bones if side == s]]
            for a, m in was.items():
                w = np.clip(self.on_leg[(s, a)], 0, 1)
                m = m.copy()
                m[:, 2, 3] -= self.drop  # so far the hand has come already
                for f in np.flatnonzero(w > 1e-4):
                    M = S[a][f] @ np.linalg.inv(m[f])
                    p = S["ik_hand." + s][f, :3, 3].copy()
                    to = p + w[f] * ((M @ np.append(p, 1.0))[:3] - p)
                    R = np.array(Quaternion().slerp(Matrix(M[:3, :3]).to_quaternion(), float(w[f])).to_matrix())
                    for r in hand:
                        S[r][f, :3, 3] = to + R @ (S[r][f, :3, 3] - p)
                        S[r][f, :3, :3] = R @ S[r][f, :3, :3]

    def _lay(self, s, most=0.045):
        """A foot that stands on its heel with the ball a little off the floor is laid down: a camera reads the tilt of a foot badly, and one that seems
        to stand then turns about its heel. A ball that is clearly up (`most`, metres) is meant."""
        F, T = self.S["foot." + s], self.S.get("toe." + s)
        if T is None:
            return
        n, rest = len(F), self.J["foot." + s].z
        reach = T[:, :3, 3] - F[:, :3, 3]
        flat = np.maximum(np.linalg.norm(reach[:, :2], axis=1), 1e-4)
        up = T[:, 2, 3] - self.J["toe." + s].z
        v = np.linalg.norm(np.gradient(F[:, :2, 3], axis=0), axis=1) * self.fps
        t = np.arange(n) / self.fps
        sure = np.zeros(n)
        for a, b in self.filmed:
            sure[(t >= a) & (t <= b)] = 1.0
        for x, whole, none in ((up * self.unit, 0.6 * most, most), (np.abs(F[:, 2, 3] - rest) * self.unit, 0.02, 0.04), (v * self.unit, 0.4, 0.8)):
            sure *= np.clip((none - x) / (none - whole), 0, 1)
        k = np.exp(-0.5 * (np.arange(-6, 7) / 2.5) ** 2)
        a = np.convolve(np.pad(np.arctan2(np.maximum(up, 0) * sure, flat), 6, mode="edge"), k / k.sum(), "valid")
        for f in np.flatnonzero(a > 1e-4):
            axis = Vector((reach[f, 0], reach[f, 1], 0)).cross(Vector((0, 0, -1))).normalized()
            Q = np.array(Quaternion(axis, float(a[f])).to_matrix())
            F[f, :3, :3] = Q @ F[f, :3, :3]
            T[f, :3, :3] = Q @ T[f, :3, :3]
            T[f, :3, 3] = F[f, :3, 3] + Q @ reach[f]

    def _soles(self, part):
        """{side: the resting skin of the "foot" or of the "toe"s}, as points that go with the joint, and how low it may go."""
        if not hasattr(self, "soles"):
            self.soles = {}
            for o in getattr(self, "skin", self.meshes):
                role, m = {g.index: self.role_of.get(g.name) for g in o.vertex_groups}, self.to @ o.matrix_world
                for v in o.data.vertices:
                    r = role.get(max(v.groups, key=lambda g: g.weight).group) if v.groups else None
                    if r in ("foot.L", "foot.R", "toe.L", "toe.R"):
                        self.soles.setdefault(r, []).append((m @ v.co)[:])
            for r, v in self.soles.items():
                v = np.array(v)
                local = np.c_[v, np.ones(len(v))] @ np.array((self.ctl.matrix_world @ self.rest[r]).inverted()).T
                self.soles[r] = local, min(0.0, v[:, 2].min()) - 0.002 / self.unit
        return {s: self.soles[part + "." + s] for s, _ in SIDES if part + "." + s in self.soles and part + "." + s in self.S}

    def _toes(self, most=60.0):
        """Toes that would go into the floor bend up at their joint until they lie on it: a source's foot is not this one's length or tilt."""
        for s, (local, floor) in self._soles("toe").items():
            T = self.S["toe." + s]
            for f in range(len(T)):
                turned = 0.0
                for _ in range(6):
                    p = (local @ T[f].T)[:, :3] - T[f, :3, 3]
                    i = p[:, 2].argmin()
                    deep = floor - (p[i, 2] + T[f, 2, 3])
                    flat = np.hypot(p[i, 0], p[i, 1])
                    if deep <= 1e-5 or flat < 1e-4 or turned >= most:
                        break
                    a = min(math.degrees(math.atan2(deep, flat)), most - turned)
                    turned += a
                    axis = Vector((p[i, 0], p[i, 1], 0)).cross(Vector((0, 0, 1)))
                    T[f, :3, :3] = np.array(Quaternion(axis.normalized(), math.radians(a)).to_matrix()) @ T[f, :3, :3]

    def _knee_side(self, s, H, K, F, lift):
        """A solver can swing the knee of a nearly straight leg round to the wrong side for a few frames. Where the knee has left the side its
        pole gives it, the leg is turned back about the line from hip to ankle. Changes H and K; says which frames were turned, and for every
        frame the way the knee looks: from the knee itself when the leg is bent, from the pole when it is all but straight."""
        n, turned = len(H), np.zeros(len(H), bool)
        pole = self.S["pole_knee." + s][:, :3, 3]
        off, bend, axes, sides, ahead = np.zeros(n), np.zeros(n), [], np.zeros((n, 3)), []
        for f in range(n):
            hip, kn, an = Vector(H[f, :3, 3] + lift[f]), Vector(K[f, :3, 3]), Vector(F[f, :3, 3])
            x = (an - hip).normalized()
            v, w = kn - hip, Vector(pole[f] + lift[f]) - hip
            v, w = v - x * v.dot(x), w - x * w.dot(x)
            bend[f] = v.length if w.length > 0.1 * self.leg_len else 0.0
            off[f] = math.atan2(w.cross(v).dot(x), w.dot(v))
            axes.append((hip, x))
            sides[f] = v
            ahead.append(w.normalized() if w.length > 0.1 * self.leg_len else Vector())
        sure = bend > 0.08 * self.leg_len
        if not sure.any():
            return turned, sides
        usual = off[sure]
        middle = math.atan2(np.median(np.sin(usual)), np.median(np.cos(usual)))
        for f in range(n):
            away = (off[f] - middle + math.pi) % (2 * math.pi) - math.pi
            sides[f] += np.array(Quaternion(axes[f][1], middle) @ ahead[f]) * max(0.0, 0.1 * self.leg_len - bend[f])
            u = min(1.0, max(0.0, (abs(away) - 0.35) / 0.7))
            if u <= 0 or bend[f] <= 1e-6:
                continue
            hip, x = axes[f]
            Q = Quaternion(x, -away * u * u * (3 - 2 * u)).to_matrix()
            K[f, :3, 3] = hip + Q @ (Vector(K[f, :3, 3]) - hip)
            for M in (H, K):
                M[f, :3, :3] = np.array(Q) @ M[f, :3, :3]
            v = Vector(K[f, :3, 3]) - hip
            sides[f] = v - x * v.dot(x)
            turned[f] = True
        return turned, sides

    def _shuffles(self, p, v, a, b, slow=0.3, near=0.05):
        """A foot can be low and slow and still be on its way: one that is set down somewhere else without being picked up. The stands inside such a
        stretch, or the stretch itself when it is one stand, or a foot that only slips evenly under a badly paced walk."""
        q = p[a:b + 1, :2]
        if np.linalg.norm(q - np.median(q, axis=0), axis=1).max() < near:
            return [(a, b)]
        still = np.concatenate([[0], v[a:b + 1] < slow, [0]])
        edge = np.flatnonzero(np.diff(still))
        parts = [[a + x, a + y - 1] for x, y in zip(edge[::2], edge[1::2]) if y - x >= 5]
        at = lambda x: np.median(p[x[0]:x[1] + 1, :2], axis=0)
        out = parts[:1]
        for x in parts[1:]:
            if np.linalg.norm(at(x) - at(out[-1])) < near:
                out[-1][1] = x[1]
            else:
                out.append(x)
        return [tuple(x) for x in out] if len(out) > 1 else [(a, b)]

    def _hold(self, s, p, ankle, speed=1.35, low=0.035, ease=4, fastest=3.2):
        """How far each frame's foot has to move so that a foot that is down and nearly still is held still: the slide that blending and pacing leave.
        `p` is the ball of the foot, `ankle` the ankle's height. A skid (fast and low) is left alone; a step too short in time to be made is given more frames."""
        z0 = (self.J.get("toe." + s) or self.J["foot." + s]).z
        n = len(p)
        D, got = np.zeros((n, 3)), np.zeros(n)
        if self.stands is not None:
            spans = [(max(0, a), min(n - 1, b)) for a, b in self.stands[s] if a < n and b > a]
        else:
            v = np.zeros(n)
            v[1:] = np.linalg.norm(np.diff(p[:, :2], axis=0), axis=1) * self.fps
            v[0] = v[1] if n > 1 else 0
            still = np.concatenate([(v < speed) & (p[:, 2] < z0 + low), [False]])
            spans, a = [], None
            for i, on in enumerate(still):
                if on and a is None:
                    a = i
                elif not on and a is not None:
                    if i - 1 - a >= 3:
                        spans.append((a, i - 1))
                    a = None
            # a foot that lands on its heel is down from there, with the ball still in the air
            flat = ankle < self.J["foot." + s].z + 0.012
            for i, (a, b) in enumerate(spans):
                first = spans[i - 1][1] + 4 if i else 0
                while a > first and flat[a - 1]:
                    a -= 1
                spans[i] = (a, b)
            spans = [x for a, b in spans for x in self._shuffles(p, v, a, b)]
            for i, (a, b) in enumerate(spans):  # a foot already on its way is let go before it is quick, or it sets off with a jerk
                for _ in range(4):
                    b -= b - a > 5 and v[b] > 0.35 and i < len(spans) - 1
                    a += b - a > 5 and v[min(a + 1, b)] > 0.35 and i > 0
                spans[i] = (int(a), int(b))
        hold = [np.median(p[a:b + 1, :2], axis=0) for a, b in spans]
        quick = set()
        for i in range(len(spans) - 1):
            (a0, a1), (b0, b1) = spans[i], spans[i + 1]
            short = int(math.ceil(max(np.linalg.norm(hold[i + 1] - hold[i]) / fastest, 0.2) * self.fps)) - (b0 - a1)  # however small, a step is not a jump
            if short > 0 and np.linalg.norm(hold[i + 1] - hold[i]) > 0.03:
                early = min(max(0, a1 - a0 - 4), (short + 1) // 2)
                late = min(max(0, b1 - b0 - 4), short - early)
                spans[i], spans[i + 1] = (a0, a1 - early), (b0 + late, b1)
                quick.add(i)
        for (a, b), h in zip(spans, hold):
            for f in range(max(0, a - ease), min(n, b + ease + 1)):
                w = 1.0 if a <= f <= b else 1 - (a - f if f < a else f - b) / (ease + 1)
                w = w * w * (3 - 2 * w)
                if w > got[f]:
                    got[f], ref = w, min(max(f, a), b)
                    D[f, :2] = (h - p[ref, :2]) * w
        # a filmed take that is cut as a foot begins to slide off, or before one has slid to its place: too short for a step, so the foot stands there all along
        if spans and self.filmed:
            a, b = spans[0][0], spans[-1][1]
            if 0 < a <= 12 and p[:a, 2].max() < z0 + low:
                D[:a, :2] = hold[0] - p[:a, :2]
            if 0 < n - 1 - b <= 12 and p[b:, 2].max() < z0 + low:
                D[b:, :2] = hold[-1] - p[b:, :2]
        # between two stands the correction goes over from one to the other: a foot let go for three frames does not dart to where the source has it and back
        for i, ((_, a), (b, _)) in enumerate(zip(spans, spans[1:])):
            if 1 < b - a <= 1.5 * self.fps:
                u = np.linspace(0, 1, b - a + 1)
                e = (u * u * (3 - 2 * u))[:, None]
                D[a:b + 1, :2] = (hold[i] - p[a, :2]) * (1 - e) + (hold[i + 1] - p[b, :2]) * e
        D[:, 2] = np.maximum(0, z0 - 0.004 - p[:, 2])
        # between two places it stands, a foot steps: it never slides across, however little the source lifted it
        for i, ((_, a), (b, _)) in enumerate(zip(spans, spans[1:])):
            far = np.linalg.norm(hold[i + 1] - hold[i])
            if far < 0.03 or b - a < 2:
                continue
            if i in quick or (self.stands is None and p[a:b + 1, 2].max() < z0 + (0.1 if far < 0.4 else 0.03)):  # hardly picked up in the source: straight there
                u = np.linspace(0, 1, b - a + 1)
                u = u * u * (3 - 2 * u)
                e = u[:, None]
                D[a:b + 1, :2] = hold[i] * (1 - e) + hold[i + 1] * e - p[a:b + 1, :2]
            else:
                # onwards all the way, never past the place and back
                xy, along = p[a:b + 1, :2] + D[a:b + 1, :2] - hold[i], (hold[i + 1] - hold[i]) / far
                gone = xy @ along
                u = np.maximum.accumulate(np.clip(gone / far, 0, 1))
                D[a:b + 1, :2] += ((u * far) - gone)[:, None] * along
            arc = z0 + min(0.11, max(0.3 * far, 0.03 / self.unit if self.filmed else 0.0)) * np.clip(4 * u * (1 - u), 0, 1) ** 0.75
            low_by = arc - p[a:b + 1, 2]
            low_by[[0, -1]] = 0
            D[a:b + 1, 2] = np.maximum(D[a:b + 1, 2], low_by)
        self.planted = getattr(self, "planted", {})
        self.planted[s] = spans
        return D

    swung = {}  # how far each elbow has been swung out about the line from shoulder to wrist, a number a frame

    def _parts(self):
        """The resting skin by the joint that carries it: some points of each hand with the wrist's end of the forearm, some of each elbow, and a tree
        of every part of the body. The points lie half way into the arm: skin on skin is a touch, and half an arm deep is a fault."""
        if not hasattr(self, "carried"):
            arm, body = {}, {}
            for o in getattr(self, "skin", self.meshes):
                role = {g.index: self.role_of.get(g.name) for g in o.vertex_groups}
                m = self.to @ o.matrix_world
                P = [m @ v.co for v in o.data.vertices]
                dom = [role.get(max(v.groups, key=lambda g: g.weight).group) if v.groups else None for v in o.data.vertices]
                for p, r in zip(P, dom):
                    if r and r[-2:] in (".L", ".R") and r.startswith(("forearm", "upperarm", "hand", "thumb", "index", "middle", "ring", "pinky")) and r in self.J:
                        arm.setdefault(r, []).append(p)
                for f in o.data.polygons:
                    r = dom[f.vertices[0]]
                    if r and (r in ("hips", "neck", "head") or r.startswith(("spine", "shoulder", "thigh", "shin"))):
                        body.setdefault(r, []).append([P[i] for i in f.vertices])
            trees = {}
            for r, faces in body.items():
                V = [v for f in faces for v in f]
                ends = np.cumsum([0] + [len(f) for f in faces])
                trees[r] = BVHTree.FromPolygons(V, [list(range(a, b)) for a, b in zip(ends, ends[1:])])
            hands, elbows = {"L": {}, "R": {}}, {"L": {}, "R": {}}
            for r, pts in arm.items():
                s, bone = r[-1], self.ctl.data.bones[r]
                a, d = bone.head_local, (bone.tail_local - bone.head_local)
                along = [(p, (p - a).dot(d) / d.length_squared) for p in pts]
                half = [((a + d * u).lerp(p, 0.5)[:], u) for p, u in along]
                few = lambda v, n: [p for p, _ in v][:: max(1, len(v) // n)]
                if r.startswith("upperarm"):
                    elbows[s][r] = few([x for x in half if x[1] > 0.5], 10)
                elif r.startswith("forearm"):
                    elbows[s][r] = few([x for x in half if x[1] < 0.7], 12)
                    hands[s][r] = few([x for x in half if x[1] >= 0.7], 6)
                else:
                    hands[s][r] = few(half, 10 if r.startswith("hand") else 1)
            keep = lambda d: {s: {r: v for r, v in a.items() if v} for s, a in d.items()}
            self.thighs = {s: [v for f in body.get("thigh." + s, []) for v in f] for s, _ in SIDES}
            self.carried = keep(hands), keep(elbows), trees
        return self.carried

    def _in_body(self, points, every=2, only=None):
        """[(frame, the points of these groups there, the share of a list of places that is in the body)] of the frames where a clip was asked to keep clear of it."""
        n, trees = len(self.S["hips"]), {r: t for r, t in self._parts()[2].items() if only is None or r in only}
        still = lambda r: self.S[r] @ np.array((self.ctl.matrix_world @ self.rest[r]).inverted())
        rest, move = {r: still(r) for r in trees}, [(still(r), v) for group in points.values() for r, v in group.items()]
        ways = [Vector(v).normalized() for v in ((0.3, -1, 0.2), (-0.9, 0.2, 0.5), (0.4, 0.8, 0.45))]
        f = np.arange(n) / self.fps
        for i in range(0, n, every):
            if not any(a <= f[i] <= b for a, b in self.clear):
                continue
            back = [(t, Matrix(rest[r][i]).inverted()) for r, t in trees.items()]
            back = [(t, m, [(m.to_3x3() @ d).normalized() for d in ways]) for t, m in back]

            def within(p):  # more skins left than entered, on two lines of three
                votes = 0
                for k in range(3):
                    count = 0
                    for tree, m, d in back:
                        o = m @ p
                        for _ in range(12):
                            hit, normal, _, _ = tree.ray_cast(o, d[k], 3.0)
                            if hit is None:
                                break
                            count += 1 if normal.dot(d[k]) > 0 else -1
                            o = hit + d[k] * 1e-4
                    votes += count > 0
                    if votes == 2 or votes + 2 - k < 2:
                        break
                return votes >= 2
            yield i, [Matrix(m[i]) @ Vector(p) for m, v in move for p in v], lambda ps: sum(map(within, ps)) / len(ps)

    def _behind(self, s):
        """On a frame, how much of a list of places is behind this side's thigh or between it and the other: where a hand that hangs beside a thinner leg ends
        up on a body with thicker ones. Behind is as the knee sees it."""
        k = 1.0 if s == "L" else -1.0
        hip, knee, other = (self.S[r][:, :3, 3] for r in ("thigh." + s, "shin." + s, "thigh." + ("R" if s == "L" else "L")))
        a = self.ctl.data.bones["thigh." + s].head_local
        d = self.ctl.data.bones["thigh." + s].tail_local - a
        side = Vector((k, 0, 0))
        wide = sorted((Vector(p) - a).dot(side) for p in self.thighs[s] if 0.3 < (Vector(p) - a).dot(d) / d.length_squared < 0.9)
        wide = wide[int(0.95 * (len(wide) - 1))] if wide else 0.15 * d.length

        def share(i, places):
            down = knee[i] - hip[i]
            long = np.linalg.norm(down)
            down = down / long
            out = hip[i] - other[i]
            out = out - down * (out @ down)
            out /= np.linalg.norm(out)
            v = np.array([p[:] for p in places]) - hip[i]
            return float(((v @ down > 0.1 * long) & (v @ np.cross(out, down) * k > 0) & (v @ out < wide)).mean())
        return share

    def _easiest(self, frames, inside, moved, far, step):
        """The cheapest way through: which of the choices each frame takes, when being in the body costs, moving far costs and changing fast costs."""
        change = ((np.linalg.norm(moved[:, None] - moved[None], axis=2) / step) ** 2)
        cost, came = 6 * inside[0] + far, []
        for a, b, now in zip(frames, frames[1:], inside[1:]):
            through = cost[:, None] + change * 2 / (b - a)
            came.append(through.argmin(0))
            cost = through.min(0) + 6 * now + far
        path = [int(cost.argmin())]
        for c in reversed(came):
            path.append(int(c[path[-1]]))
        n = len(self.S["hips"])
        out = np.stack([np.interp(np.arange(n), frames, moved[path[::-1], a]) for a in range(moved.shape[1])], 1)
        k = np.exp(-0.5 * (np.arange(-9, 10) / 2.5) ** 2)
        return np.stack([np.convolve(np.pad(out[:, a], 9, mode="edge"), k / k.sum(), "valid") for a in range(out.shape[1])], 1)

    def _free_hand(self, s):
        """Moves the wrist, where a clip was asked to keep clear, by as little as brings the hand out of the body, and the same way all the while: the
        source had other proportions."""
        ways = [Vector((x, y, z)).normalized() for x in (-1, 0, 1) for y in (-1, 0, 1) for z in (-1, 0, 1) if (x, y, z) != (0, 0, 0)]
        moved = [Vector()] + [w * d / self.unit for d in (0.02, 0.04, 0.07, 0.10, 0.14) + ((0.18, 0.22) if self.filmed else ()) for w in ways]
        hand, elbow, _ = self._parts()
        rest = {r: self.ctl.data.bones[r] for r in ("upperarm." + s, "forearm." + s)}
        few = sum(map(len, hand[s].values()))
        goes = [1.0] * few  # how much of the wrist's way each point goes: the shoulder stays
        for r, v in elbow[s].items():
            a, d = rest[r].head_local, rest[r].tail_local - rest[r].head_local
            goes += [0.5 * ((Vector(p) - a).dot(d) / d.length_squared + r.startswith("forearm")) for p in v]
        frames, inside = [], []
        for i, pts, share in self._in_body({"hand": hand[s], "elbow": elbow[s]}):
            both = lambda ps: share(ps[:few]) + share(ps[few:])
            now, row = both(pts), np.zeros(len(moved))
            if now > 0:
                row[0] = now
                for k, m in enumerate(moved[1:], 1):
                    row[k] = both([p + m * w for p, w in zip(pts, goes)])
            frames.append(i)
            inside.append(row)
        for row, (_, pts, share) in zip(inside, self._in_body({"hand": hand[s]}, only=("head",)) if self.filmed else ()):  # a hand goes to a face in many a take, and it shows
            if share(pts) > 0:
                row += [2 * share([p + m * w for p, w in zip(pts, goes)]) for m in moved]
        if self.filmed:
            behind = self._behind(s)
            for i, row, (_, pts, _) in zip(frames, inside, self._in_body({"hand": hand[s]}, only=())):
                row += [behind(i, [p + m for p in pts]) for m in moved]
        if not frames or max(r[0] for r in inside) == 0:
            return False
        at = np.array([m[:] for m in moved])
        go = self._easiest(frames, inside, at, 0.3 * (np.linalg.norm(at, axis=1) * self.unit / 0.08) ** 2, 0.03 / self.unit)
        t = np.arange(len(go)) / self.fps
        # a hand that is on something is where it should be, and on the body itself too
        put = [(m["from"], m["to"]) for m in getattr(self, "meets", {}).values() if [self.name, s] in [list(h) for h in m["hands"]]]
        for a, b in put + self._touches(s):
            go = go * np.clip(np.maximum(a - t, t - b) / 0.3, 0, 1)[:, None]
        for b in ["hand." + s] + [x for x, _, _, side in self.finger_bones if side == s]:
            self.S[b][:, :3, 3] += go
        self.cleared = {**self.cleared, s: go}
        return True

    def _free_elbow(self, s):
        """Swings the elbow out of the body about the line from shoulder to wrist. The hand stays where it is."""
        angles = np.arange(-90, 91, 15)
        sh, wr, frames, inside = self.S["upperarm." + s][:, :3, 3], self.S["hand." + s][:, :3, 3], [], []
        for i, pts, share in self._in_body({"elbow": self._parts()[1][s]}):
            o, axis = Vector(sh[i]), Vector(wr[i] - sh[i]).normalized()
            row = np.zeros(len(angles))
            if share(pts) > 0:
                for k, a in enumerate(angles):
                    q = Quaternion(axis, math.radians(float(a)))
                    row[k] = share([o + q @ (p - o) for p in pts])
            frames.append(i)
            inside.append(row)
        if not frames or max(r.max() for r in inside) == 0:
            return False
        go = self._easiest(frames, inside, angles[:, None].astype(float), 0.3 * (angles / 60.0) ** 2, 20.0)
        self.swung = {**self.swung, s: np.radians(go[:, 0])}
        return True

    def _moves(self, s, n):
        """The hand's keys as frames, and which of the spans between them are moves: between two keys that ask for the same the hand is held."""
        keys = sorted((f, v) for f, v in self.told.get(s, {}).items() if f <= n - 1)
        at = [int(round(f)) for f, _ in keys]
        out = []
        for i in range(len(keys) - 1):
            (_, (a0, p0, q0, _)), (_, (a1, p1, q1, _)) = keys[i], keys[i + 1]
            same = a0 == a1 and (Vector(p1) - Vector(p0)).length < 0.01 * self.arm_len and abs(Quaternion(q0).dot(Quaternion(q1))) > math.cos(math.radians(1.5))
            clip = any(a * self.fps < at[i + 1] and b * self.fps > at[i] for a, b in self.lent.get(s, ()))
            if at[i + 1] - at[i] > 1 and not same and not clip:
                out.append(i)
        sure = [v[3] or any(a * self.fps <= f <= b * self.fps for a, b in self.lent.get(s, ())) for f, (_, v) in zip(at, keys)]
        return at, out, sure

    def _between(self, at, values, moves, early=None):
        """Frames and values from key to key along each move: eased, straight through a key on the way and never past one. `early`: {move: how much
        sooner than evenly it is on its way, above 1, or later, under 1}."""
        t, y = np.array(at, float), np.array(values, float).reshape(len(at), -1)
        h, m = np.maximum(np.diff(t), 1e-6)[:, None], np.zeros_like(y)
        d = np.diff(y, axis=0) / h
        if len(d) > 1:
            both = d[:-1] * d[1:] > 0
            m[1:-1][both] = (2 * d[:-1] * d[1:] / np.where(both, d[:-1] + d[1:], 1.0))[both]
        for i in range(len(at) - 1):  # a held key stands still
            if i not in moves:
                m[i] = m[i + 1] = 0.0
        for i in moves:
            f = np.arange(at[i], at[i + 1] + 1)
            u = ((f - t[i]) / h[i, 0])[:, None]
            if early and i in early:
                u = 1 - (1 - u) ** early[i] if early[i] > 1 else u ** (1 / early[i])
            yield i, f, ((1 + 2 * u) * (1 - u) ** 2 * y[i] + u * (1 - u) ** 2 * h[i] * m[i] + u * u * (3 - 2 * u) * y[i + 1] + u * u * (u - 1) * h[i] * m[i + 1])

    def _round(self, s, C, sh, wr):
        """A hand goes round its shoulder and not through it: a straight way from the hip to above the shoulder folds the arm up on itself, and the
        forearm swings back past the head. Such a move is turned into an arc about the shoulder, a little to the front."""
        at, moves, _ = self._moves(s, len(wr))
        rest = np.array((self.ctl.matrix_world @ self.rest[self.chest]).to_3x3())
        v = np.einsum("fji,fj->fi", C @ np.linalg.inv(rest), wr - sh)  # from the shoulder, as the chest sees it
        out = v.copy()
        met = [m for m in getattr(self, "meets", {}).values() if [self.name, s] in [list(h) for h in m["hands"]]]
        on = lambda f: any(m["from"] - 0.05 < f / self.fps < m["to"] + 0.05 for m in met)
        for i in moves:
            a, b = at[i], at[i + 1]
            A, B = v[a], v[b]
            la, lb, way = np.linalg.norm(A), np.linalg.norm(B), B - A
            if way @ way < (0.15 * self.arm_len) ** 2 or on(a) or on(b):  # what it comes from or goes to may be in front
                continue
            u = np.clip((v[a:b + 1] - A) @ way / (way @ way), 0, 1)[:, None]
            most = float(np.max((la + (lb - la) * u[:, 0]) - np.linalg.norm(v[a:b + 1], axis=1))) / self.arm_len
            much = min(max((most - 0.06) / 0.12, 0.0), 1.0)
            if much <= 0:
                continue
            da, db = A / la, B / lb
            angle = math.acos(min(max(float(da @ db), -1.0), 1.0))
            mid = da + db + np.array([0.0, -1.3, 0.0]) * angle / math.pi  # the front is -y
            mid /= np.linalg.norm(mid)
            e = (1 - u) ** 2 * da + 2 * u * (1 - u) * mid + u ** 2 * db
            e /= np.linalg.norm(e, axis=1, keepdims=True)
            arc = e * (la + (lb - la) * u)
            out[a:b + 1] += much * (arc - v[a:b + 1])
        return sh + np.einsum("fij,fj->fi", C @ np.linalg.inv(rest), out)

    leads = {}  # {side: [(first second, last, how much)]}: the moves the body has a part in (`takepart`): the elbow leads them and the hand hangs back

    def _led(self, s, at, moves):
        """{move: how much its elbow is ahead of the hand and the hand behind its wrist}."""
        out = {i: v[2] for i, v in self.flown[s].items()}
        for a, b, much in self.leads.get(s, ()):
            for i in moves:
                if abs(at[i + 1] - b * self.fps) <= 1:
                    out[i] = max(out.get(i, 0.0), much)
        return out

    flown = {}  # {side: {the moves that `_over` gave their way: their first and last frame, and how much of it is new}}

    def _over(self, s, wr):
        """The way of a hand that leaves one thing for another: off a seat onto its own knee. The rig goes from key to key by two things at once, where
        the hand is and what it goes with, and the two together make a hook of it on a body that sits or leans: along, a corner, and back. Here it goes
        from the one, wherever that has got to, to the other, wherever that is: in one bow away from the body, slow off, soonest fast, softly down. A
        way that was no hook, and had no dart in it, is left as it is."""
        at, moves, _ = self._moves(s, len(wr))
        keys = [v for _, v in sorted((f, v) for f, v in self.told.get(s, {}).items() if f <= len(wr) - 1)]
        out, flown = wr.copy(), {}
        mw, b = self.ctl.matrix_world, "ik_hand." + s
        chest = self.S[self.chest][:, :3, :3] @ np.array((mw @ self.rest[self.chest]).to_3x3().inverted())

        def on(key):  # where the hand would be on every frame if it stayed on what that key has it on
            m = np.array((mw @ self.rest[key[0]]).inverted() @ mw @ self.rest[b] @ Matrix.Translation(key[1]))
            return (self.S[key[0]] @ m)[:, :3, 3]

        over = {i for i in moves if keys[i][0] != keys[i + 1][0] and all(k[0] in self.S for k in keys[i:i + 2])}

        def speed(i, track, other):
            """A hand that does not stop at a key keeps its speed there, over that of what it is on: as the move on the key's `other` side has it, and as
            far as that one is made anew too, what the keys alone say."""
            v = wr - track
            f = at[i]
            back, on_ = v[f] - v[max(f - 1, 0)], v[min(f + 1, len(v) - 1)] - v[f]
            if self.way < 2:
                return on_ if i not in moves else back if i - 1 not in moves else (back + on_) / 2
            has = back if other < i else on_
            if other not in over:
                return has
            h0, h1 = f - at[i - 1], at[i + 1] - f
            a, b = (v[f] - v[at[i - 1]]) / h0, (v[at[i + 1]] - v[f]) / h1
            la, lb = np.linalg.norm(a), np.linalg.norm(b)
            says = (a * h1 + b * h0) / (h0 + h1)
            most = 1.5 * min(la, lb) * min(max(2 * float(a @ b) / max(la * lb, 1e-12), 0.0), 1.0)  # none where it turns back
            says = says * min(1.0, most / max(np.linalg.norm(says), 1e-12))
            return has + anew[other] * (says - has)
        anew = dict.fromkeys(over, 1.0)  # how much of each such move is made anew
        for i in (sorted(over) if self.way > 1 else []) + sorted(over):  # twice: what one move does at a key depends on whether the next one is
            f0, f1 = at[i], at[i + 1]
            f = np.arange(f0, f1 + 1)
            u = ((f - f0) / (f1 - f0))[:, None]
            A, B = on(keys[i]), on(keys[i + 1])
            v0, v1 = speed(i, A, i - 1), speed(i + 1, B, i + 1)
            A, B = A[f] + wr[f0] - A[f0], B[f] + wr[f1] - B[f1]
            way = B - A
            far = np.linalg.norm(way, axis=1, keepdims=True)
            # soft at both ends costs a high top speed: a hand with little time for its way takes the evener one
            quick = min(max((float(far[-1, 0]) * self.fps / (f1 - f0) - 0.6) / 0.4, 0.0), 1.0) if self.way > 1 else 0.0
            w = 1 - (1 - u) ** (1.2 - 0.2 * quick)
            e = (1 - quick) * w ** 3 * (10 - 15 * w + 6 * w * w) + quick * w * w * (3 - 2 * w)
            keep0 = (1 - quick) * (u - 6 * u ** 3 + 8 * u ** 4 - 3 * u ** 5) + quick * u * (1 - u) ** 2  # of the speed at the first key, and at the last
            keep1 = (1 - quick) * (-4 * u ** 3 + 7 * u ** 4 - 3 * u ** 5) + quick * u * u * (u - 1)
            k = 1.0 if s == "L" else -1.0
            bow = np.einsum("fij,j->fi", chest[f], np.array((0.45 * k, -0.25, 0.0))) + np.array((0.0, 0.0, 1.0))
            ahead = way / np.maximum(far, 1e-6)
            bow -= ahead * np.einsum("ij,ij->i", bow, ahead)[:, None]
            high = 0.16 * np.minimum(far, 0.8 * self.arm_len)
            n = f1 - f0
            new = A + way * e + bow * high * 4 * e * (1 - e) + n * (v0 * keep0 + v1 * keep1)
            long = lambda p: float(np.linalg.norm(np.diff(p, axis=0), axis=1).sum())
            fast = lambda p: float(np.linalg.norm(np.diff(p, axis=0), axis=1).max())
            dart = (fast(wr[f]) / max(fast(new), 1e-6) - 1.15) / 0.2 if self.way > 1 else 0.0
            much = min(max((long(wr[f]) / max(long(new), 1e-6) - 1.2) / 0.2, dart, 0.0), 1.0)
            anew[i] = much
            out[f] = wr[f]
            flown.pop(i, None)
            if much > 0:
                out[f] += much * (new - wr[f])
                flown[i] = f0, f1, much
        self.flown = {**self.flown, s: flown}
        return out

    def _shrug(self, s, sh, wr):
        """The shoulder has its part in such a move, and is on its way before the hand is: it comes up a little and goes along."""
        r = "shoulder." + s
        if r not in self.S:
            return
        for f0, f1, new in self.flown[s].values():
            f = np.arange(f0, f1 + 1)
            way = wr[f1] - wr[f0]
            much = new * min(np.linalg.norm(way) / (0.5 * self.arm_len), 1.0) * 0.035 * self.arm_len
            to = np.array((0.0, 0.0, 1.0)) + 0.5 * way / max(np.linalg.norm(way), 1e-6)
            for g, u in zip(f, (f - f0) / (f1 - f0)):
                M = self.S[r][g]
                a = Vector(sh[g] - M[:3, 3])
                R = np.array(a.rotation_difference(a + Vector(to) * much * math.sin(math.pi * u ** 0.8) ** 2).to_matrix())
                sh[g] = M[:3, 3] + R @ np.array(a)
                M[:3, :3] = R @ M[:3, :3]

    def _touches(self, s):
        """From when to when this hand lies on its own body: until it is asked to be somewhere else."""
        mine = sorted((t, touch) for t, side, touch in getattr(self, "asked", []) if side == s)
        return [(t, u) for (t, touch), (u, _) in zip(mine, mine[1:] + [(1e9, False)]) if touch]

    def _steady_arm(self, s, limit=25.0, again=False):
        """An elbow has one free turn (about the shoulder-wrist line) and a solver can spin it in a frame when the hand crosses the
        line to the pole. The elbow's side is smoothed in the chest's own frame, trusting frames where the arm is clearly bent; the
        wrist does not move. A wrist that turns too fast is eased only where it does."""
        S = self.S
        U, Fo, H = (S[r + "." + s] for r in ("upperarm", "forearm", "hand"))
        C = S[self.chest][:, :3, :3]
        sh, wr = U[:, :3, 3], H[:, :3, 3].copy()
        at, moves, sure = self._moves(s, len(wr))
        if not again:  # the solver leaves an almost straight arm a little short, by another amount on every frame: the place itself does not shake
            goal = S["ik_hand." + s][:, :3, 3]
            short = np.linalg.norm(goal - wr, axis=1) / self.arm_len
            wr += (goal - wr) * np.clip((0.06 - short) / 0.03, 0, 1)[:, None]
            wr = self._over(s, wr)
            self._shrug(s, sh, wr)
            wr = self._round(s, C, sh, wr)
            if self.flows.get(s) and not self.rough:
                import ways
                wr = ways.flow(self, s, wr)
        led = self._led(s, at, moves)
        # a hand that passes too near its own shoulder whips the arm round: pass in front instead
        k2 = np.exp(-0.5 * (np.arange(-9, 10) / 2.0) ** 2)
        least = np.full(len(wr), 0.5)  # of the arm; a hand put on its own body is let nearer
        for t, u in self._touches(s):
            least[max(0, int((t - 0.2) * self.fps)):max(0, int(min((u - 0.2) * self.fps, len(wr))))] = 0.26
        held = np.zeros(len(wr))  # a hand on another hand or on a wall stays there when the body comes down for its legs
        for m in getattr(self, "meets", {}).values():
            if [self.name, s] in m["hands"]:
                f = np.arange(len(wr)) / self.fps
                held = np.maximum(held, np.clip(1 - np.maximum(m["from"] - f, f - m["to"]) / 0.2, 0, 1))
                least[(f > m["from"] - 0.2) & (f < m["to"] + 0.2)] = 0.25
        loose = np.convolve(np.pad((least > 0.45).astype(float), 9, mode="edge"), k2 / k2.sum(), "valid")
        wr[:, 2] += self.drop * held * (not again)
        near = np.maximum(0, least * self.arm_len - np.linalg.norm(wr - sh, axis=1))
        near = np.convolve(np.pad(near, 9, mode="edge"), k2 / k2.sum(), "valid")
        away = np.array(Vector((0.55 if s == "L" else -0.55, -0.8, -0.2)).normalized())
        delta = np.array((self.ctl.matrix_world @ self.rest[self.chest]).inverted())[:3, :3]
        wr2 = wr + near[:, None] * 1.4 * np.einsum("fij,j->fi", C @ delta, away)
        self.moved = getattr(self, "moved", {})
        self.moved[s] = float(np.linalg.norm(wr2 - wr, axis=1).max())
        ax = wr2 - sh
        ax /= np.linalg.norm(ax, axis=1, keepdims=True)
        d = S["pole_elbow." + s][:, :3, 3] - sh
        d = d - ax * np.einsum("ij,ij->i", d, ax)[:, None]
        n = len(d)
        k = np.exp(-0.5 * (np.arange(-9, 10) / 3.0) ** 2)
        phi, ref = np.zeros(n), Vector(d[0]).normalized()
        for i in range(n):
            x = Vector(ax[i])
            if i:
                ref = Vector(ax[i - 1]).rotation_difference(x) @ ref
            v = Vector(d[i])
            if v.length < 0.12 * self.arm_len and i:
                phi[i] = phi[i - 1]
            else:
                phi[i] = math.atan2(ref.cross(v).dot(x), ref.dot(v))
        phi, k1 = np.unwrap(phi), 1.0 if s == "L" else -1.0
        refs, r0 = [], Vector(d[0]).normalized()
        for i in range(n):
            if i:
                r0 = Vector(ax[i - 1]).rotation_difference(Vector(ax[i])) @ r0
            refs.append(r0.copy())
        la, lb = (self.J["forearm." + s] - self.J["upperarm." + s]).length, (self.J["hand." + s] - self.J["forearm." + s]).length
        # the forearm's turn is counted as an arm counts it: 0 with the thumb up and the elbow bent, above 0 the palm turned up, below 0 turned down.
        # Neither goes much past 90 degrees, so a turn between two poses always has one way to go, and it is not the short one when that is the wrong one
        o0 = self.rest["forearm." + s].to_3x3().col[1].normalized()
        u0 = self.rest["pole_elbow." + s].to_translation() - self.J["forearm." + s]
        h0 = o0.cross(u0).normalized()
        n0 = (self.rest["hand." + s].to_3x3().col[1].normalized().rotation_difference(o0) @ Vector(self.palm[s])).normalized()
        turned0 = math.atan2(-n0.dot(h0.cross(o0)), -k1 * n0.dot(h0))

        def placed(i, phi_i):
            """Elbow, wrist, and how the upper arm and the forearm are turned from rest, with the elbow on that side."""
            side = Quaternion(Vector(ax[i]), phi_i) @ refs[i]
            v = Vector(wr2[i] - sh[i])
            D, full = v.length, la + lb
            if D > 0.96 * full:  # an arm that hangs almost straight throws its elbow out at every breath: a hand on nothing gives a little instead
                D += loose[i] * (0.96 * full + 0.04 * full * (1 - math.exp(-(D / full - 0.96) / 0.04)) - D)
            D = min(max(D, abs(la - lb) + 1e-3), full * 0.9995)
            x = v.normalized()
            side = (side - x * side.dot(x)).normalized()
            p = (la * la - lb * lb + D * D) / (2 * D)
            e = Vector(sh[i]) + x * p + side * math.sqrt(max(0.0, la * la - p * p))
            w_ = Vector(sh[i]) + x * D
            turns = []  # each bone from its rest line and hinge to the new line and hinge, so nothing depends on how the solver got there
            for r, b0, b1 in (("upperarm.", Vector(sh[i]), e), ("forearm.", e, w_)):
                o, t = self.rest[r + s].to_3x3().col[1].normalized(), (b1 - b0).normalized()
                a0, a1 = o.cross(u0), x.cross(side)
                a0, a1 = (a0 - o * a0.dot(o)).normalized(), (a1 - t * a1.dot(t)).normalized()
                F0, F1 = (Matrix((f, h, f.cross(h))).transposed() for f, h in ((o, a0), (t, a1)))
                turns.append(F1 @ F0.transposed())
            return e, w_, turns

        def turned(i, R):
            """How far the hand is turned on a forearm turned from rest by R, and how it is bent."""
            g = (R.inverted() @ Matrix(H[i, :3, :3]) @ self.rest["hand." + s].to_3x3().inverted()).to_quaternion()
            tw = 2 * math.atan2(Vector(g[1:]).dot(o0), g[0])
            w = Quaternion(o0, tw).inverted() @ g
            return (turned0 - k1 * tw + math.pi) % (2 * math.pi) - math.pi, (-w if w.w < 0 else w).to_exponential_map()

        # a hand asked to lie further round than a forearm turns is helped by its elbow, as a shoulder does
        eased = np.zeros(len(at))
        for j, f in enumerate(at):
            if sure[j]:
                continue
            for go in sorted(range(-70, 71, 5), key=abs):
                if -80 <= math.degrees(turned(f, placed(f, phi[f] + math.radians(go))[2][1])[0]) <= 115:
                    eased[j] = math.radians(go)
                    break
        if eased.any():
            phi += np.interp(np.arange(n), at, eased)
        # from one key to the next the elbow swings from the side it is on to the side it goes to, whatever the line to the pole does on the way
        rest_c = np.array((self.ctl.matrix_world @ self.rest[self.chest]).to_3x3())
        for i in moves:
            a, b = at[i], at[i + 1]
            to = (phi[b] - phi[a] + math.pi) % (2 * math.pi) - math.pi
            if abs(to) > math.radians(150):  # both ways round are as long: the one that keeps the elbow low and outside
                def bad(way):
                    worst = 0.0
                    for w in (0.25, 0.5, 0.75):
                        f = int(round(a + (b - a) * w))
                        v = rest_c @ np.linalg.inv(C[f]) @ np.array(Quaternion(Vector(ax[f]), phi[a] + way * w) @ refs[f])
                        worst = max(worst, max(v[2], 0.0) + max(-k1 * v[0], 0.0) + 0.3 * max(v[1], 0.0))
                    return worst
                other = to - math.copysign(2 * math.pi, to)
                to = other if bad(other) + 0.05 < bad(to) else to
            phi[b:] += phi[a] + to - phi[b]
        # where an elbow is on the way through a big move: low, and outside
        for i, f, y in self._between(at, phi[at], moves, {i: 1 + 0.35 * v for i, v in led.items()}) if moves else ():
            much = min(max((abs(math.degrees(phi[at[i + 1]] - phi[at[i]])) - 45) / 45, 0.0), 1.0)
            for g, v, u in zip(f, y[:, 0], np.linspace(0, 1, len(f))):
                e = Vector(C[g] @ np.linalg.inv(rest_c) @ np.array((0.7 * k1, 0.1, -0.9)))
                x = Vector(ax[g])
                e = e - x * e.dot(x)
                to = math.atan2(refs[g].cross(e).dot(x), refs[g].dot(e)) - v
                to = (to + math.pi) % (2 * math.pi) - math.pi
                phi[g] = v + much * math.sin(math.pi * u) ** 2 * min(1.0, e.length / 0.5) * max(0.0, math.cos(to / 2)) * to
        smooth = np.convolve(np.pad(phi, 9, mode="edge"), k / k.sum(), "valid")
        going = np.zeros(n)  # a move is smooth already, and smoothing it again would take the top off a quick one
        for i in moves:
            going[max(0, at[i] - 6):at[i + 1] + 7] = 1.0
        going = np.convolve(np.pad(going, 9, mode="edge"), k2 / k2.sum(), "valid")
        smooth += going * (phi - smooth) + self.swung.get(s, 0.0)
        before = np.linalg.inv(H)
        rolls, bends = [], []
        for i in range(n):
            e, w_, turns = placed(i, smooth[i])
            for r, M, b0, R in (("upperarm.", U, Vector(sh[i]), turns[0]), ("forearm.", Fo, e, turns[1])):
                M[i, :3, :3] = np.array(R @ self.rest[r + s].to_3x3())
                M[i, :3, 3] = b0
            turn, bend = turned(i, turns[1])
            rolls.append(turn)
            bends.append(bend)
            H[i, :3, 3] = w_
        ways = np.concatenate([np.array(rolls)[:, None], np.array(bends)], 1)
        going = np.gradient(wr2 - sh, axis=0) * self.fps / self.arm_len if n > 1 else np.zeros_like(wr2)  # arm lengths a second
        for i, f, y in self._between(at, ways[at], moves, {i: 1 - 0.25 * v for i, v in led.items()}) if moves else ():
            ways[f] = y
            for g, row in zip(f[1:-1], y[1:-1]):  # the wrist goes from pose to pose with the arm it is on
                R = Matrix(Fo[g, :3, :3]) @ self.rest["forearm." + s].to_3x3().inverted()
                q = Quaternion(o0, -k1 * (row[0] - turned0)) @ Quaternion(Vector(row[1:]))
                turn = R @ q.to_matrix()
                if i in led:  # and between two things it hangs behind the wrist a little, more the faster it goes
                    way = (turn @ self.rest["hand." + s].to_3x3().col[1]).normalized()
                    v = Vector(going[g])
                    v -= way * v.dot(way)
                    u = (g - at[i]) / (at[i + 1] - at[i])
                    back = min(math.radians(9) * v.length, math.radians(20)) * min(1.0, 6 * u * (1 - u)) * led[i]
                    if v.length > 1e-6:
                        turn = Quaternion(way.cross(-v).normalized(), back).to_matrix() @ turn
                H[g, :3, :3] = np.array(turn @ self.rest["hand." + s].to_3x3())
        turns = np.unwrap(ways[:, 0])
        turns -= 2 * math.pi * round(float(np.median(turns)) / (2 * math.pi))
        # half of it belongs to the forearm
        roll = np.convolve(np.pad(-k1 * (turns - turned0), 9, mode="edge"), k / k.sum(), "valid") * 0.5
        for i in range(n):
            Fo[i, :3, :3] = np.array(Quaternion(Vector(H[i, :3, 3] - Fo[i, :3, 3]), roll[i]).to_matrix()) @ Fo[i, :3, :3]
        mv = H @ before
        for r, _, _, side in self.finger_bones:
            if side == s:
                S[r] = mv @ S[r]
        # the wrist
        q = quats(H)
        step = np.degrees(2 * np.arccos(np.clip(np.abs(np.einsum("ij,ij->i", q[1:], q[:-1])), 0, 1)))
        hot = np.zeros(n)
        hot[1:] = step > limit
        if hot.any():
            m = np.clip(np.convolve(hot, np.exp(-0.5 * (np.arange(-10, 11) / 4.0) ** 2), "same"), 0, 1)
            qp = np.pad(q, ((9, 9), (0, 0)), mode="edge")
            qs = np.stack([np.convolve(qp[:, i], k / k.sum(), "valid") for i in range(4)], 1)
            qn = q * (1 - m[:, None]) + qs * m[:, None]
            before = np.linalg.inv(H)
            for i in np.nonzero(m > 0.01)[0]:
                H[i, :3, :3] = np.array(Quaternion(qn[i] / np.linalg.norm(qn[i])).to_matrix())
            mv = H @ before
            for r, _, _, side in self.finger_bones:
                if side == s:
                    S[r] = mv @ S[r]

    def bake(self, name, seconds, spring=()):
        """Controls to the character's own bones, a key a frame. `spring` = [(bones, frequency, damping)] lags loose parts."""
        n = self.sample(seconds)
        bones, mw = self.arm.data.bones, self.mw
        order, todo = [], [b for b in bones if b.parent is None]
        while todo:
            b = todo.pop(0)
            order.append(b)
            todo.extend(b.children)
        rest_inv = {r: np.array((self.ctl.matrix_world @ self.rest[r]).inverted()) for r in self.S}
        delta = {r: self.S[r] @ rest_inv[r] for r in self.S}
        # the clip is written in place: where the body goes is `path` (left, forward, turn), given to the scene beside the clip
        R = delta["root"]
        yaw = np.degrees(np.unwrap(np.arctan2(R[:, 1, 0], R[:, 0, 0])))
        self.path = np.stack([R[:, 0, 3], -R[:, 1, 3], yaw], 1)
        self.home = np.linalg.inv(R)
        delta = {r: self.home @ m for r, m in delta.items()}
        world, W0 = {}, {b.name: np.array(mw @ b.matrix_local) for b in order}
        for b in order:
            r = self.role_of[b.name]
            world[b.name] = delta[r] @ W0[b.name]
        for loose, hz, damp in spring:
            self._spring(world, loose, hz, damp)
        act, slot = new_action(self.arm, name)
        fcs = curves(act, slot)
        frames = np.arange(1, n + 1, dtype=float)
        inv = np.linalg.inv
        for b in order:
            m0 = np.array(b.matrix_local)
            pb = self.arm.pose.bones[b.name]
            if b.parent:
                basis = inv(m0) @ np.array(b.parent.matrix_local) @ inv(world[b.parent.name]) @ world[b.name]
            else:
                basis = inv(m0) @ inv(np.array(mw)) @ world[b.name]
            q = quats(basis)
            path = 'pose.bones["%s"].' % b.name
            pb.rotation_mode = "QUATERNION"
            for i in range(4):
                write_curve(fcs, path + "rotation_quaternion", i, frames, q[:, i])
            if np.abs(basis[:, :3, 3]).max() > 1e-5:
                for i in range(3):
                    write_curve(fcs, path + "location", i, frames, basis[:, i, 3])
        act.use_frame_range = True
        act.frame_start, act.frame_end = 1, n
        self.world = world
        return act

    def _spring(self, world, loose, hz, damp):
        """Drag: each bone in the chain turns after the part it hangs from, as a damped spring on its direction."""
        dt = 1.0 / self.fps
        w = 2 * math.pi * hz
        for i, b in enumerate(loose):
            M = world[b].copy()
            y = M[:, :3, 1] / np.linalg.norm(M[:, :3, 1], axis=1, keepdims=True)
            tip, vel = y[0].copy(), np.zeros(3)
            out = np.empty_like(y)
            for k in range(len(y)):
                for _ in range(4):
                    acc = w * w * (y[k] - tip) - 2 * damp * w * vel
                    vel += acc * dt / 4
                    tip = tip + vel * dt / 4
                out[k] = tip / np.linalg.norm(tip)
            for k in range(len(y)):
                R = np.array(Vector(y[k]).rotation_difference(Vector(out[k])).to_matrix())
                piv = world[b][k][:3, 3].copy()
                for d in loose[i:]:
                    world[d][k][:3, :3] = R @ world[d][k][:3, :3]
                    world[d][k][:3, 3] = piv + R @ (world[d][k][:3, 3] - piv)
            w *= 0.85


def frame(f, n):
    x = f.cross(n).normalized()
    n2 = x.cross(f).normalized()
    m = Matrix((x, f, n2)).transposed()
    return m.to_quaternion()


def quats(m):
    """(F,4,4) -> (F,4) wxyz, sign-continuous."""
    q = np.array([Matrix(k[:3, :3]).to_quaternion()[:] for k in m])
    for i in range(1, len(q)):
        if np.dot(q[i], q[i - 1]) < 0:
            q[i] = -q[i]
    return q


# ---- retargeting onto the control skeleton ---------------------------------------------------------------------------

def retarget(char, src, roles, action, name, frames=None, src_fps=None, align=("upperarm", "forearm", "hand", "thigh", "shin")):
    """One of the source armature's actions onto `char`'s controls as a new action. `roles` is bones.guess's answer for the source. Limbs are lined
    up by direction first, so an A-pose and a T-pose source both land. Feet go through the leg solver, so they stay where the source plants them on
    legs of another length. Returns (action, seconds)."""
    sc = bpy.context.scene
    src_map = {**roles["joints"], "spine": roles["spine"]}
    to, _, _ = names.canonical(src, roles)
    ad = src.animation_data_create()
    ad.action, ad.action_slot = action, action.slots[0]
    mw = to @ src.matrix_world
    B, PB = src.data.bones, src.pose.bones
    f0, f1 = frames or (action.frame_range[0], action.frame_range[1])
    fps0 = src_fps or sc.render.fps / sc.render.fps_base
    n = int((f1 - f0) / fps0 * char.fps + 1e-6) + 1
    J0 = {r: mw @ B[b].head_local for r, b in src_map.items() if isinstance(b, str)}
    chest_src = src_map["spine"][-1]
    nxt = {"upperarm": "forearm", "forearm": "hand", "thigh": "shin", "shin": "foot"}
    A = {}
    for s, _ in SIDES:
        for r in align:
            k = r + "." + s
            if r in nxt:
                d_s = J0[nxt[r] + "." + s] - J0[k]
                d_t = char.J[nxt[r] + "." + s] - char.J[k]
            else:
                d_s = J0["hand." + s] - J0["forearm." + s]
                d_t = char.J["hand." + s] - char.J["forearm." + s]
            A[k] = d_t.rotation_difference(d_s)
    rest_q = {b: (mw @ B[b].matrix_local).to_quaternion() for b in [x for v in src_map.values() for x in (v if isinstance(v, list) else [v])]}
    rest_ankle = {s: J0["foot." + s] for s, _ in SIDES}
    leg = sum(((J0["thigh.L"] - J0["shin.L"]).length, (J0["shin.L"] - J0["foot.L"]).length))
    scale = char.leg_len / leg
    act2, slot = new_action(char.ctl, name)
    fcs = curves(act2, slot)
    # a capture's rest pose often hangs at the origin instead of standing on the floor; the feet say how far
    low = 1e9
    for i in range(0, n, 3):
        sc.frame_set(int(f0 + i / char.fps * fps0))
        low = min(low, *((mw @ PB[src_map["foot." + s]].head).z - rest_ankle[s].z for s, _ in SIDES))
    lift = Vector((0, 0, low)) if abs(low) > 0.05 else Vector((0, 0, 0))
    data = {}
    put = lambda path, i, v: data.setdefault((path, i), []).append(v)
    last = {}
    floor0 = None
    for i in range(n):
        ft = f0 + i / char.fps * fps0
        sc.frame_set(int(math.floor(ft)), subframe=ft - math.floor(ft))
        D = {}
        for r, b in src_map.items():
            if isinstance(b, str):
                D[r] = (mw @ PB[b].matrix).to_quaternion() @ rest_q[b].inverted()
        dc = (mw @ PB[chest_src].matrix).to_quaternion() @ rest_q[chest_src].inverted()
        ns = len(char.spine)
        for j, r in enumerate(char.spine):
            D[r] = D["hips"].slerp(dc, (j + 1) / ns)
        W = {"root": Quaternion()}
        for r in ["hips"] + char.spine + ["neck", "head"] + [x + "." + s for s, _ in SIDES for x in ("shoulder", "upperarm", "forearm", "hand", "thigh", "shin", "foot", "toe")] + [x[0] for x in char.finger_bones]:
            pb = char.ctl.pose.bones.get(r)
            if pb is None:
                continue
            parent = pb.parent.name
            if r in D:
                W[r] = D[r] @ A.get(r, Quaternion())
            else:
                W[r] = W[parent]
            qr = char.rest[r].to_quaternion()
            q = qr.inverted() @ (W[parent].inverted() @ W[r]) @ qr
            if r in last:
                q.make_compatible(last[r])
            last[r] = q
            for a in range(4):
                put('pose.bones["%s"].rotation_quaternion' % r, a, q[a])
        hp = mw @ PB[src_map["hips"]].head
        d = (hp - J0["hips"] - lift) * scale
        if i == 0:
            origin = Vector((d.x, d.y, 0))
        d = d - origin
        loc = char.rest["hips"].to_3x3().inverted() @ d
        for a in range(3):
            put('pose.bones["hips"].location', a, loc[a])
        for s, _ in SIDES:
            an = (mw @ PB[src_map["foot." + s]].head - rest_ankle[s] - lift) * scale
            b = "ik_foot." + s
            loc = char.rest[b].to_3x3().inverted() @ (an - origin)
            for a in range(3):
                put('pose.bones["%s"].location' % b, a, loc[a])
            qr = char.rest[b].to_quaternion()
            q = qr.inverted() @ D["foot." + s] @ qr
            if b in last:
                q.make_compatible(last[b])
            last[b] = q
            for a in range(4):
                put('pose.bones["%s"].rotation_quaternion' % b, a, q[a])
    fr = np.arange(1, n + 1, dtype=float)
    for (p, i), v in list(data.items()):
        if p.endswith("rotation_quaternion") and np.mean(data[(p, 0)]) < 0 and i:
            data[(p, i)] = [-x for x in v]
    for (p, i), v in list(data.items()):
        if p.endswith("rotation_quaternion") and i == 0 and np.mean(v) < 0:
            data[(p, i)] = [-x for x in v]
    for (p, i), v in data.items():
        write_curve(fcs, p, i, fr, v)
    infl = lambda pairs: [write_curve(fcs, 'pose.bones["%s"].constraints["ik"].influence' % (b + s), 0, [1.0, float(n)], [v, v]) for s, _ in SIDES for b, v in pairs]
    infl((("shin.", 1.0), ("foot.", 1.0), ("forearm.", 0.0), ("hand.", 0.0)))
    ad.action = None
    for x in PB:
        x.matrix_basis = Matrix.Identity(4)
    char.ctl.animation_data.action, char.ctl.animation_data.action_slot = act2, slot
    # the arms again as hand targets carried by the chest, so a clip's arms and authored hands blend in the same terms
    # A straight arm has no elbow to see. Until it is clearly bent, the way the elbow looks comes from how the upper arm is turned.
    ci, arms = char.anchors.index(char.chest), {}
    chest0 = char.rest[char.chest].inverted()
    pb = char.ctl.pose.bones
    carried = {s: char.rest["upperarm." + s].to_quaternion().inverted() @ (char.rest["pole_elbow." + s].to_translation() - char.J["forearm." + s]) for s, _ in SIDES}
    for i in range(n):
        sc.frame_set(1 + i)
        un = (pb[char.chest].matrix @ chest0).inverted()
        for s, _ in SIDES:
            sh, el, wr = (un @ pb[x + "." + s].head for x in ("upperarm", "forearm", "hand"))
            ax = (wr - sh).normalized()
            side = lambda v: v - ax * v.dot(ax)
            seen, told = side(el - sh), side((un @ pb["upperarm." + s].matrix).to_quaternion() @ carried[s])
            w = min(1.0, max(0.0, seen.length / char.arm_len / 0.06 - 0.25))
            d = (seen.normalized() * w + told.normalized() * (1.0 - w)).normalized()
            for b, m in (("ik_hand." + s, un @ pb["hand." + s].matrix), ("pole_elbow." + s, Matrix.Translation(el + d * char.arm_len))):
                basis = char.rest[b].inverted() @ m
                arms.setdefault((b, "location"), []).append(basis.to_translation()[:])
                if b.startswith("ik"):
                    arms.setdefault((b, "rotation_quaternion"), []).append(np.array(basis))
    for (b, what), v in arms.items():
        v = quats(np.array(v)) if what != "location" else np.array(v)
        for a in range(v.shape[1]):
            write_curve(fcs, 'pose.bones["%s"].%s' % (b, what), a, fr, v[:, a])
        for a in range(len(char.anchors)):
            w = 1.0 if a == ci else 0.0
            write_curve(fcs, 'pose.bones["%s"].constraints["anchors"].targets[%d].weight' % (b, a), 0, [1.0, float(n)], [w, w])
    infl((("forearm.", 1.0), ("hand.", 1.0)))
    for fc in [c for c in fcs if c.data_path.endswith("rotation_quaternion") and c.data_path.split('"')[1] in char.bent]:
        fcs.remove(fc)
    char.prebend()
    char.ctl.animation_data.action = None
    act2.use_frame_range = True
    act2.frame_start, act2.frame_end = 1, n
    return act2, (n - 1) / char.fps
