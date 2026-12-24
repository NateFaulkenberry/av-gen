"""A shared control skeleton for any two-legged character, in headless Blender. Proof code, not product code.

Every character gets the SAME control armature (same bone names), built from its own joints. Clips are retargeted onto it,
poses are keyed on it, layers are stacked on it (NLA), and the result is baked to the character's own bones. The bake works
in world space, so it does not care about bone names, bone rolls, or a rig whose bones are not each other's parents.

Axes: Blender's (metres, Z up); a character faces -Y, so its left is +X. Angles are degrees (pitch forward, turn to its
left, lean to its left). Hand places are (out, forward, up) in arm lengths from a landmark, so a pose carries across bodies.
"""
import json, math
import bpy
import numpy as np
from mathutils import Euler, Matrix, Quaternion, Vector

FINGERS = ("thumb", "index", "middle", "ring", "pinky")
SIDES = (("L", 1.0), ("R", -1.0))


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
    """cfg: {"joints": {role: deform bone}, "follow": {deform bone: role}, "parents": {bone: logical parent}, "spine": [...],
    "ends": {role: (x, y, z)}, "palm": {"L": (x, y, z)}} -- the only thing that is written per character."""

    def __init__(self, name, arm, cfg, fps=30):
        self.name, self.arm, self.cfg, self.fps = name, arm, cfg, fps
        self.arm.rotation_mode = "QUATERNION"
        self.meshes = [o for o in bpy.data.objects if o.type == "MESH" and
                       any(m.type == "ARMATURE" and m.object == arm for m in o.modifiers)]
        self._build()

    # ---- the control skeleton ----
    def _build(self):
        c, bones, mw = self.cfg, self.arm.data.bones, self.arm.matrix_world
        at = lambda b: mw @ bones[b].head_local
        J = {r: at(b) for r, b in c["joints"].items()}
        spine = ["spine%d" % (i + 1) for i in range(len(c["spine"]))]
        for r, b in zip(spine, c["spine"]):
            J[r] = at(b)
        self.spine, self.chest = spine, spine[-1]
        ends = {k: Vector(v) for k, v in c.get("ends", {}).items()}
        self.J = J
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
        add("head", J["head"], ends.get("head", J["head"] + Vector((0, 0, 0.2))), "neck")
        self.roles = ["hips"] + spine + ["neck", "head"]
        self.finger_bones = []
        for s, k in SIDES:
            for r, nxt, p in (("shoulder", "upperarm", self.chest), ("upperarm", "forearm", "shoulder." + s), ("forearm", "hand", "upperarm." + s)):
                add(r + "." + s, J[r + "." + s], J[nxt + "." + s], p)
            wrist = J["hand." + s]
            hand_end = ends.get("hand." + s, wrist + (wrist - J["forearm." + s]).normalized() * 0.1)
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
                chain = c.get("fingers", {}).get(f, [])
                for i, pat in enumerate(chain):
                    b = pat.replace("{s}", "l" if s == "L" else "r")
                    h = at(b)
                    t = at(chain[i + 1].replace("{s}", "l" if s == "L" else "r")) if i + 1 < len(chain) else h + (h - at(chain[i - 1].replace("{s}", "l" if s == "L" else "r")))
                    r = "%s%d.%s" % (f, i + 1, s)
                    add(r, h, t, p)
                    J[r] = h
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
        self.partners = {}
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

    def anchor_partner(self, name, obj, bone):
        """Lets a hand follow something outside this character (another character's hand, an empty)."""
        for s, _ in SIDES:
            t = self.ctl.pose.bones["ik_hand." + s].constraints["anchors"].targets.new()
            t.target, t.subtarget, t.weight = obj, bone, 0.0
        self.partners[name] = len(self.anchors)
        self.anchors.append(name)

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
        n0 = Vector(self.cfg["palm"][s]).normalized()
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
        e = "pole_elbow." + s
        ep = conv(elbow or (0.7, -0.1, -0.9)) * self.arm_len + self.landmark("shoulder", s)
        self.ctl.pose.bones[e].location = self.rest[e].to_3x3().inverted() @ (ep - self.rest[e].to_translation())
        self.ctl.pose.bones[e].keyframe_insert("location", frame=self.f(t), group=e)
        self.ik("arm", s, t, 1.0)

    def _weights(self, b, t, anchor):
        k = self.ctl.pose.bones[b].constraints["anchors"]
        for i, a in enumerate(self.anchors):
            w = 1.0 if a == anchor else 0.0
            tr = k.targets[i]
            tr.weight = w
            self.ctl.keyframe_insert('pose.bones["%s"].constraints["anchors"].targets[%d].weight' % (b, i), frame=self.f(t), group=b)

    def foot(self, s, t, out=0.0, forward=0.0, up=0.0, turn=0.0, pitch=0.0):
        """The ankle moved from where it stands (metres), the foot turned; planted when `up` is 0."""
        k = 1.0 if s == "L" else -1.0
        b = "ik_foot." + s
        self.move(b, t, out * k, -forward, up)
        r = self.rest[b].to_quaternion()
        self._key_q(b, t, r.inverted() @ rot(pitch, turn, 0) @ r)
        self.ik("leg", s, t, 1.0)

    def curl(self, s, t, amount, thumb=None):
        for r, f, i, side in self.finger_bones:
            if side != s:
                continue
            c = (thumb if (f == "thumb" and thumb is not None) else amount * (0.6 if f == "thumb" else 1.0))
            rest = self.rest[r]
            fd = rest.to_3x3().col[1].normalized()
            axis = fd.cross(Vector(self.cfg["palm"][s]).normalized())
            if axis.length < 1e-3:
                continue
            q = Quaternion(axis.normalized(), math.radians(75 * c * (0.8 if i == 0 else 1.0)))
            q0 = rest.to_quaternion()
            self._key_q(r, t, q0.inverted() @ q @ q0)

    SPINE_LAG, HEAD_LAG, HAND_LAG = 0.045, 0.08, 0.07

    def pose(self, t, hips=(0, 0, 0), hips_turn=(0, 0, 0), spine=(0, 0, 0), head=(0, 0, 0), shoulders=None, hands=None, curl=None, lead=0.0):
        """One storytelling pose. Parts arrive one after another (hips, chest, head, hands), which is what overlapping action is;
        `lead` moves the head ahead of the body instead (attention arrives before the turn)."""
        L = self.leg_len
        self.move("hips", t, hips[0] * L, -hips[1] * L, hips[2] * L)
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
        sc = bpy.context.scene
        self.prebend()
        n = int(round(seconds * self.fps)) + 1
        out = {r: [] for r in self.roles + ["root", "pole_elbow.L", "pole_elbow.R"]}
        for i in range(n):
            sc.frame_set(1 + i)
            for r in out:
                out[r].append(np.array(self.ctl.matrix_world @ self.ctl.pose.bones[r].matrix))
        self.S = {r: np.array(v) for r, v in out.items()}
        for s, _ in SIDES:
            self._steady_arm(s)
            self._plant(s)
        return n

    def _plant(self, s, speed=1.35, low=0.035, ease=4):
        """A foot that is on the ground and nearly still is held still: the slide that blending and pacing leave is taken out of the
        leg, over a few frames either side. The ball of the foot is what is held; a skid (fast and low) is left alone."""
        S = self.S
        T, F, K, H = (S[r + "." + s] for r in ("toe", "foot", "shin", "thigh"))
        if "toe." + s not in S:
            return
        p, z0 = T[:, :3, 3].copy(), self.J["toe." + s].z
        n = len(p)
        v = np.zeros(n)
        v[1:] = np.linalg.norm(np.diff(p[:, :2], axis=0), axis=1) * self.fps
        v[0] = v[1] if n > 1 else 0
        still = (v < speed) & (p[:, 2] < z0 + low * self.leg_len / 0.9)
        D = np.zeros((n, 3))
        got = np.zeros(n)
        i, spans = 0, []
        while i < n:
            if still[i]:
                j = i
                while j + 1 < n and still[j + 1]:
                    j += 1
                if j - i >= 3:
                    spans.append((i, j))
                i = j + 1
            else:
                i += 1
        for a, b in spans:
            hold = np.median(p[a:b + 1, :2], axis=0)
            for f in range(max(0, a - ease), min(n, b + ease + 1)):
                w = 1.0 if a <= f <= b else 1 - (a - f if f < a else f - b) / (ease + 1)
                w = w * w * (3 - 2 * w)
                if w > got[f]:
                    got[f], ref = w, min(max(f, a), b)
                    D[f, :2] = (hold - p[ref, :2]) * w
        D[:, 2] = np.maximum(0, z0 - 0.004 - p[:, 2])
        # between two places it stands, a foot steps: it never slides across, however little the source lifted it
        for (_, a), (b, _) in zip(spans, spans[1:]):
            xy = p[a:b + 1, :2] + D[a:b + 1, :2]
            step = np.linalg.norm(np.diff(xy, axis=0), axis=1)
            far = np.linalg.norm(xy[-1] - xy[0])
            if far < 0.03 or b - a < 2:
                continue
            u = np.concatenate([[0], np.cumsum(step)]) / step.sum()
            arc = z0 + min(0.11, 0.3 * far) * self.leg_len / 0.9 * np.sqrt(np.clip(4 * u * (1 - u), 0, 1))
            low_by = arc - p[a:b + 1, 2]
            low_by[[0, -1]] = 0
            D[a:b + 1, 2] = np.maximum(D[a:b + 1, 2], low_by)
        self.planted = getattr(self, "planted", {})
        self.planted[s] = [(a + 1, b + 1) for a, b in spans]
        for f in np.nonzero(np.abs(D).max(1) > 1e-5)[0]:
            hip, kn, an = (Vector(M[f, :3, 3]) for M in (H, K, F))
            an2 = an + Vector(D[f])
            la, lb = (kn - hip).length, (an - kn).length
            side = kn - hip
            x = (an2 - hip).normalized()
            L = min((an2 - hip).length, (la + lb) * 0.9995)
            side = (side - x * side.dot(x)).normalized()
            q = (la * la - lb * lb + L * L) / (2 * L)
            kn2 = hip + x * q + side * math.sqrt(max(0.0, la * la - q * q))
            an2 = hip + x * L
            for M, o, d in ((H, kn - hip, kn2 - hip), (K, an - kn, an2 - kn2)):
                M[f, :3, :3] = np.array(o.rotation_difference(d).to_matrix()) @ M[f, :3, :3]
            K[f, :3, 3] = kn2
            T[f, :3, 3] += np.array(an2 - an)
            F[f, :3, 3] = an2

    def _steady_arm(self, s, limit=25.0):
        """An elbow has one free turn (about the shoulder-wrist line) and a solver can spin it in a frame when the hand crosses the
        line to the pole. The elbow's side is smoothed in the chest's own frame, trusting frames where the arm is clearly bent; the
        wrist does not move. A wrist that turns too fast is eased only where it does."""
        S = self.S
        U, Fo, H = (S[r + "." + s] for r in ("upperarm", "forearm", "hand"))
        C = S[self.chest][:, :3, :3]
        sh, el, wr = U[:, :3, 3], Fo[:, :3, 3].copy(), H[:, :3, 3].copy()
        # a hand that passes too near its own shoulder whips the arm round: pass in front instead
        k2 = np.exp(-0.5 * (np.arange(-9, 10) / 2.0) ** 2)
        near = np.maximum(0, 0.5 * self.arm_len - np.linalg.norm(wr - sh, axis=1))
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
        phi = np.unwrap(phi)
        smooth = np.convolve(np.pad(phi, 9, mode="edge"), k / k.sum(), "valid")
        la, lb = (self.J["forearm." + s] - self.J["upperarm." + s]).length, (self.J["hand." + s] - self.J["forearm." + s]).length
        before = np.linalg.inv(H)
        rolls = []
        refs, r0 = [], Vector(d[0]).normalized()
        for i in range(n):
            if i:
                r0 = Vector(ax[i - 1]).rotation_difference(Vector(ax[i])) @ r0
            refs.append(r0.copy())
        for i in range(n):
            side = Quaternion(Vector(ax[i]), smooth[i]) @ refs[i]
            v = Vector(wr2[i] - sh[i])
            D = min(max(v.length, abs(la - lb) + 1e-3), (la + lb) * 0.9995)
            x = v.normalized()
            side = (side - x * side.dot(x)).normalized()
            p = (la * la - lb * lb + D * D) / (2 * D)
            e = Vector(sh[i]) + x * p + side * math.sqrt(max(0.0, la * la - p * p))
            w_ = Vector(sh[i]) + x * D
            # each bone from its rest line and hinge to the new line and hinge, so nothing depends on how the solver got there
            for r, M, b0, b1 in (("upperarm.", U, Vector(sh[i]), e), ("forearm.", Fo, e, w_)):
                R0 = self.rest[r + s].to_3x3()
                o, t = R0.col[1].normalized(), (b1 - b0).normalized()
                u0 = self.rest["pole_elbow." + s].to_translation() - self.J["forearm." + s]
                n0, n1 = o.cross(u0), x.cross(side)
                n0, n1 = (n0 - o * n0.dot(o)).normalized(), (n1 - t * n1.dot(t)).normalized()
                F0, F1 = (Matrix((f, h, f.cross(h))).transposed() for f, h in ((o, n0), (t, n1)))
                R = F1 @ F0.transposed()
                if r == "forearm.":  # half of the wrist's roll belongs to the forearm
                    g = (Matrix(H[i, :3, :3]) @ self.rest["hand." + s].to_3x3().inverted() @ R.inverted()).to_quaternion()
                    tw = 2 * math.atan2(Vector(g[1:]).dot(t), g[0])
                    rolls.append((tw + math.pi) % (2 * math.pi) - math.pi)
                M[i, :3, :3] = np.array(R @ R0)
                M[i, :3, 3] = b0
            H[i, :3, 3] = w_
        roll = np.convolve(np.pad(np.unwrap(rolls), 9, mode="edge"), k / k.sum(), "valid") * 0.5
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
        bones = self.arm.data.bones
        mw = self.arm.matrix_world
        c = self.cfg
        role_of = {b: r for r, b in c["joints"].items()}
        role_of.update({b: "spine%d" % (i + 1) for i, b in enumerate(c["spine"])})
        for s in "lr":
            for f, chain in c.get("fingers", {}).items():
                for i, pat in enumerate(chain):
                    role_of[pat.replace("{s}", s)] = "%s%d.%s" % (f, i + 1, s.upper())
        for b, r in c.get("follow", {}).items():
            role_of[b] = r
        order, todo = [], [b for b in bones if b.parent is None]
        while todo:
            b = todo.pop(0)
            order.append(b)
            todo.extend(b.children)
        rest_inv = {r: np.array((self.ctl.matrix_world @ self.rest[r]).inverted()) for r in self.S}
        delta = {r: self.S[r] @ rest_inv[r] for r in self.S}
        world, W0 = {}, {b.name: np.array(mw @ b.matrix_local) for b in order}
        for b in order:
            r = role_of.get(b.name)
            if r is None:  # follows the nearest ancestor that has a role
                p = b.parent
                while p is not None and role_of.get(p.name) is None:
                    p = p.parent
                r = role_of[p.name] if p is not None else "root"
            world[b.name] = delta[r] @ W0[b.name]
        for names, hz, damp in spring:
            self._spring(world, W0, names, hz, damp)
        act, slot = new_action(self.arm, name)
        fcs = curves(act, slot)
        frames = np.arange(1, n + 1, dtype=float)
        inv = np.linalg.inv
        for b in order:
            m0 = np.array(b.matrix_local)
            if b.parent:
                basis = inv(m0) @ np.array(b.parent.matrix_local) @ inv(world[b.parent.name]) @ world[b.name]
            else:
                basis = inv(m0) @ inv(np.array(mw)) @ world[b.name]
            q = quats(basis)
            path = 'pose.bones["%s"].' % b.name
            self.arm.pose.bones[b.name].rotation_mode = "QUATERNION"
            for i in range(4):
                write_curve(fcs, path + "rotation_quaternion", i, frames, q[:, i])
            if np.abs(basis[:, :3, 3]).max() > 1e-5:
                for i in range(3):
                    write_curve(fcs, path + "location", i, frames, basis[:, i, 3])
        act.use_frame_range = True
        act.frame_start, act.frame_end = 1, n
        self.world = world
        return act

    def _spring(self, world, W0, names, hz, damp):
        """Drag: each bone in the chain turns after the part it hangs from, as a damped spring on its direction."""
        dt = 1.0 / self.fps
        w = 2 * math.pi * hz
        for i, b in enumerate(names):
            M = world[b].copy()
            y = M[:, :3, 1].copy()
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
                for d in names[i:]:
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

def retarget(char, src, src_map, name, frames=None, align=("upperarm", "forearm", "hand", "thigh", "shin"), travel=True, src_fps=None):
    """The source armature's active action onto `char`'s controls as an action. `src_map` = {role: source bone}, with "spine" a list
    and "ends" none. Limbs are lined up by direction first, so an A-pose and a T-pose source both land. Feet go through IK, so they
    stay where the source plants them on legs of another length."""
    sc = bpy.context.scene
    mw = src.matrix_world
    B, PB = src.data.bones, src.pose.bones
    act = src.animation_data.action
    f0, f1 = frames or (act.frame_range[0], act.frame_range[1])
    fps0 = src_fps or sc.render.fps
    n = int((f1 - f0) / fps0 * char.fps) + 1
    J0 = {r: mw @ B[b].head_local for r, b in src_map.items() if isinstance(b, str)}
    tail = {r: mw @ B[b].tail_local for r, b in src_map.items() if isinstance(b, str)}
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
        if travel:
            d = d - origin
        else:
            d.x = d.y = 0
        loc = char.rest["hips"].to_3x3().inverted() @ d
        for a in range(3):
            put('pose.bones["hips"].location', a, loc[a])
        for s, _ in SIDES:
            an = (mw @ PB[src_map["foot." + s]].head - rest_ankle[s] - lift) * scale
            if travel:
                an = an - origin
            stance = Vector((0, 0, 0))
            b = "ik_foot." + s
            loc = char.rest[b].to_3x3().inverted() @ (an + stance)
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
    # the arms again as hand targets carried by the chest, so a clip's arms and authored hands blend in the same terms
    ci, last, arms = char.anchors.index(char.chest), {}, {}
    chest0 = char.rest[char.chest].inverted()
    pb = char.ctl.pose.bones
    for i in range(n):
        sc.frame_set(1 + i)
        un = (pb[char.chest].matrix @ chest0).inverted()
        for s, _ in SIDES:
            sh, el, wr = (un @ pb[x + "." + s].head for x in ("upperarm", "forearm", "hand"))
            ax = (wr - sh).normalized()
            d = (el - sh) - ax * (el - sh).dot(ax)
            d = d.normalized() if d.length > 0.02 * char.arm_len or s not in last else last[s]
            last[s] = d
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


# ---- what an agent needs to know about a result ----------------------------------------------------------------------

def jumps(char, limit=40.0):
    """Where a joint's turning speed changes too much from one frame to the next, joined into spans."""
    out = []
    for r, b in char.cfg["joints"].items():
        R = char.world[b][:, :3, :3]
        rel = np.einsum("fij,fik->fjk", R[:-1], R[1:])
        a = np.degrees(np.arccos(np.clip((np.trace(rel, axis1=1, axis2=2) - 1) / 2, -1, 1)))
        for i in np.nonzero(a > limit)[0]:
            out.append((r, int(i) + 1, round(float(a[i]))))
    return out


def measure(char, fps=None, stance=0.02):
    """Foot slide while planted, jumps, bone lengths, the floor. World metres and degrees."""
    fps = fps or char.fps
    w, out = char.world, {}
    slide = {}
    for s, _ in SIDES:
        b = char.cfg["joints"].get("toe." + s) or char.cfg["joints"]["foot." + s]
        p = w[b][:, :3, 3]
        low = p[:, 2] < p[:, 2].min() + stance
        d = np.linalg.norm(np.diff(p[:, :2], axis=0), axis=1)
        k = low[1:] & low[:-1]
        if getattr(char, "planted", {}).get(s):  # judged where the foot is meant to stand; a skid is a choice
            k = np.zeros(len(d), dtype=bool)
            for a, b in char.planted[s]:
                k[a - 1:b - 1] = True
        slide[s] = {"planted_frames": int(k.sum()), "total_m": round(float(d[k].sum()), 4), "worst_mm_per_frame": round(float(d[k].max() * 1000) if k.any() else 0, 2)}
    out["foot_slide"] = slide
    worst = (0, "", 0)
    for r, b in list(char.cfg["joints"].items()):
        R = w[b][:, :3, :3]
        rel = np.einsum("fij,fik->fjk", R[:-1], R[1:])
        ang = np.degrees(np.arccos(np.clip((np.trace(rel, axis1=1, axis2=2) - 1) / 2, -1, 1)))
        a = np.abs(np.diff(ang))
        if len(a) and a.max() > worst[0]:
            worst = (float(a.max()), r, int(a.argmax()) + 1)
    out["jumps"] = jumps(char)
    out["worst_turn_change_deg_per_frame"] = [round(worst[0], 1), worst[1], worst[2]]
    err = 0
    for a, b in (("upperarm", "forearm"), ("forearm", "hand"), ("thigh", "shin"), ("shin", "foot")):
        for s, _ in SIDES:
            A, B2 = (char.cfg["joints"][x + "." + s] for x in (a, b))
            L = np.linalg.norm(w[A][:, :3, 3] - w[B2][:, :3, 3], axis=1)
            err = max(err, float(np.abs(L - (char.J[a + "." + s] - char.J[b + "." + s]).length).max()))
    out["worst_bone_length_error_mm"] = round(err * 1000, 3)
    return out


def floor_depth(char, seconds, step=5):
    lo = (9, 0)
    dg = bpy.context.evaluated_depsgraph_get()
    for f in range(1, int(seconds * char.fps) + 2, step):
        bpy.context.scene.frame_set(f)
        dg.update()
        for o in char.meshes[:1]:
            e = o.evaluated_get(dg)
            m = e.to_mesh()
            v = np.empty(len(m.vertices) * 3)
            m.vertices.foreach_get("co", v)
            z = (v.reshape(-1, 3) @ np.array(e.matrix_world)[:3, :3].T + np.array(e.matrix_world)[:3, 3])[:, 2].min()
            e.to_mesh_clear()
            if z < lo[0]:
                lo = (float(z), f)
    return {"lowest_point_mm": round(lo[0] * 1000, 1), "frame": lo[1]}
