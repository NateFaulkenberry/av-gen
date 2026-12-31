"""The way a hand goes (ADR-3441). Two things a person sees at once, and no pose says: a hand that goes through the leg it comes to lie on, and one that
goes to a thing in strokes, over it, a stop, straight down.

`flow`: the places on the way to a thing and from it are passed and not stopped at. Each stroke has a soft start and a soft end, and the next one begins
while the one before it still goes, as in a real reach; so the way is a bow and has one top speed. `clear_legs`: a hand lifts off, goes over and settles
from above. The places where a hand is to be, and the seconds, stay as the poses have them.
"""
import math
import numpy as np
from mathutils import Matrix, Vector
import takepart

OVERLAP = (1.2, 1.0, 0.85, 0.7, 0.55, 0.4, 0.2, 0.0)  # how far the strokes run into each other: as far as keeps the hand out of the thing


def chains(moves):
    """{side: [the moves of one reach]}: those that pass over a place by a thing (`back`) on the way to it or from it, from rest to rest."""
    out = {}
    for s in ("L", "R"):
        run, mine = [], [m for _, ms in moves for m in ms if m["side"] == s]
        for m in mine + [None]:
            if run and (m is None or run[-1]["lands"] or m["from"] - run[-1]["to"] > 0.05 or m["from"] < run[-1]["to"] - 0.2):
                if len(run) > 1 and any(x["passes"] for x in run):
                    out.setdefault(s, []).append(run)
                run = []
            if m is not None:
                run.append(m)
    return out


def one_reach(moves):
    """The body has its part in a reach once and not in each of its strokes: `moves` with every chain made one move. Returns the chains' seconds by side."""
    found = chains(moves)
    for runs in found.values():
        for run in runs:
            last = run[-1]
            last["parts"] = [(m["from"], m["to"], m["passes"]) for m in run]
            last["from"], last["bore"], last["stays"] = run[0]["from"], run[0]["bore"], max(m["stays"] for m in run)
            last["looks"] = any(m["looks"] for m in run)
            for _, mine in moves:
                mine[:] = [m for m in mine if not any(m is x for x in run[:-1])]
    return {s: [r[-1]["parts"] for r in runs] for s, runs in found.items()}


def flow(char, s, wr):
    """The wrist's way with the strokes of each reach run together."""
    out, n = wr.copy(), len(wr)
    for parts in char.flows.get(s, ()):
        at = [min(int(round(parts[0][0] * char.fps)), n - 1)] + [min(int(round(b * char.fps)), n - 1) for _, b, _ in parts]
        soft = [False] + [p for _, _, p in parts]  # a place over the thing is only on the way
        soft, at = zip(*[(p, f) for i, (p, f) in enumerate(zip(soft, at)) if not i or f > at[i - 1]])
        at = list(at)
        # a place where the hand turns back is one it was to be at: a wave, a stroke
        P = wr[at]
        cut = [0] + [i for i in range(1, len(at) - 1) if not soft[i] and (P[i] - P[i - 1]) @ (P[i + 1] - P[i]) < -0.35 * np.linalg.norm(P[i] - P[i - 1]) * np.linalg.norm(P[i + 1] - P[i])] + [len(at) - 1]
        for a, b in zip(cut, cut[1:]):
            if b - a < 2:
                continue
            much = [OVERLAP[char.overlap.get(f, 0)] for f in at[a:b + 1]]
            if any(much[1:-1]):
                out[at[a]:at[b] + 1] = strokes(wr, at[a:b + 1], much)
    return out


def strokes(wr, at, much):
    """The way through these frames: the sum of its strokes, each longer than from key to key and begun before the one before it has ended; `much`: by how
    much, at each."""
    first, last = at[0], at[-1]
    f, P = np.arange(first, last + 1), wr[at]
    out = np.repeat(P[:1], len(f), 0)
    for i in range(len(at) - 1):
        a, b = float(at[i]), float(at[i + 1])
        if i:
            a -= 0.75 * much[i] * (at[i] - at[i - 1])
        if i < len(at) - 2:
            b += 0.6 * much[i + 1] * (at[i + 2] - at[i + 1])
        out += (P[i + 1] - P[i]) * takepart.smooth(f, a, b)[:, None]
    # what the hand had of speed before and has after, from the body it hangs on
    u, long = ((f - first) / (last - first))[:, None], last - first
    v0 = wr[first] - wr[max(first - 1, 0)]
    v1 = wr[min(last + 1, len(wr) - 1)] - wr[last]
    return out + long * (v0 * u * (1 - u) ** 5 + v1 * -(1 - u) * u ** 5)


def touches(char, s, least=0.003):
    """The places on its reaches near which the hand goes into a thing it meets, as frames."""
    import acting
    import lying
    met = [m for m in char.meets.values() if m["hands"][0] == [char.name, s] and not m["hands"][1][1] and not char.things[m["hands"][1][0]].get("gives")]
    skin = still(char, lying.skins(char, s))
    on = lambda f: any(m["from"] * char.fps - 2 <= f <= m["to"] * char.fps + 2 for m in met)
    out = set()
    for name in {m["hands"][1][0] for m in met}:
        thing = char.things[name]
        box = Matrix.Translation(acting.on_stage((thing["at"][0], thing.get("up", 0.0), thing["at"][1]))) @ Matrix.Rotation(math.radians(thing.get("heading", 0.0)), 4, "Z")
        half = 0.5 * np.array([thing["size"][0], thing["size"][2], thing["size"][1]])
        for parts in char.flows.get(s, ()):
            for f in range(max(0, int(parts[0][0] * char.fps)), min(len(char.S["hips"]), int(parts[-1][1] * char.fps) + 1)):
                if on(f):
                    continue
                to = box.inverted() @ char.stage @ acting.gone(char, f)
                P = np.concatenate([v @ char.S[r][f].T for r, v in skin.items()]) @ np.array(to).T
                q = half - np.abs(P[:, :3] - np.array([0, 0, half[2]]))
                if float(q.min(1).max()) / to.to_scale()[0] * char.unit > least:
                    out.add(min((int(round(b * char.fps)) for _, b, _ in parts[:-1]), key=lambda x: abs(x - f)))
    return out


def still(char, skin):
    """The resting skin by control, as that control has it."""
    out = {}
    for r, v in skin.items():
        if r in char.S and v:
            out[r] = np.c_[np.array([p[:] for p in v]), np.ones(len(v))] @ np.array((char.ctl.matrix_world @ char.rest[r]).inverted()).T
    return out


def deep_in_legs(char, trees, i, P):
    """How deep each of these places is in the legs on a frame, 0 outside."""
    out = np.zeros(len(P))
    for tree, M, lo, hi in trees:
        Q = np.c_[P, np.ones(len(P))] @ np.linalg.inv(M[i]).T
        for j in np.flatnonzero(((Q[:, :3] > lo) & (Q[:, :3] < hi)).all(1)):
            q = Vector(Q[j, :3])
            co, normal, _, d = tree.find_nearest(q)
            if co is not None and (q - co).dot(normal) < 0 and tree.ray_cast(q, normal, 0.6 * char.arm_len)[0]:
                out[j] = max(out[j], d)
    return out * char.unit


def clear_legs(char, s, least=0.012):
    """How the wrist has to move on each frame so that a hand on its way goes round its own legs, or None where it does already: least off the front of the
    leg and to the outside, and as evenly as it can. Where the hand is held or lies it stays."""
    import lying
    n = len(char.S["hips"])
    at, moves, _ = char._moves(s, n)
    runs = []
    for i in moves:
        if runs and runs[-1][1] == at[i]:
            runs[-1][1] = at[i + 1]
        else:
            runs.append([at[i], at[i + 1]])
    skin = still(char, lying.skins(char, s))
    skin = {r: v[::max(1, len(v) // (40 if r[:4] == "hand" else 6))] for r, v in skin.items()}
    if not skin or not runs:
        return None
    trees, front = [], {}
    for r, tree in char._parts()[2].items():
        if r[:-2] in ("thigh", "shin"):
            V = np.array([v for v in char.thighs[r[-1]]]) if r[:-2] == "thigh" else None
            lo, hi = (V.min(0), V.max(0)) if V is not None else (np.full(3, -1e9), np.full(3, 1e9))
            trees.append((tree, char.S[r] @ np.array((char.ctl.matrix_world @ char.rest[r]).inverted()), lo, hi))
    k = 1.0 if s == "L" else -1.0
    hip, knee, other = (char.S[r][:, :3, 3] for r in ("thigh." + s, "shin." + s, "thigh." + ("R" if s == "L" else "L")))
    unit = lambda v: v / np.maximum(np.linalg.norm(v, axis=1, keepdims=True), 1e-9)
    down = unit(knee - hip)
    out = hip - other
    out = unit(out - down * np.einsum("ij,ij->i", out, down)[:, None])
    up = np.cross(down, out) * k  # off the front of the leg: up, on a seated one
    slides = [(a, b) for a, b, _ in char.slides.get(s, ())]
    lies = [(a, b) for a, b in char.lies.get(s, ())]
    tries = np.array([(a, b) for a in np.arange(0, 0.23, 0.025) for b in np.arange(0, 0.13, 0.03)]) / char.unit
    go, any_ = np.zeros((n, 3)), False
    for a, b in runs:
        frames = np.arange(a, b + 1)
        fixed = np.array([f in (a, b) or any(x * char.fps <= f <= y * char.fps for x, y in lies + slides) for f in frames])
        P = [np.concatenate([v @ char.S[r][f].T for r, v in skin.items()])[:, :3] for f in frames]
        now = np.array([0.0 if q else deep_in_legs(char, trees, f, p).max() for f, p, q in zip(frames, P, fixed)])
        if now.max() <= least:
            continue
        cost, far = [], (np.linalg.norm(tries, axis=1) * char.unit / 0.12) ** 2
        for f, p, q in zip(frames, P, fixed):
            row = np.full(len(tries), 1e6)
            row[0] = 0.0
            if not q:
                deep = np.array([deep_in_legs(char, trees, f, p + up[f] * x + out[f] * y).max() for x, y in tries])
                left = 0.012 * min(abs(f - g) for g in frames[fixed])  # it is back by the second it has to be there
                row = 3.0 * (deep / 0.01) ** 2 + 0.05 * far + 20.0 * np.maximum(0, np.linalg.norm(tries, axis=1) * char.unit / left - 1)
            cost.append(row)
        # the cheapest way through them, where a change costs as its square
        change = 0.25 * (np.linalg.norm(tries[:, None] - tries[None], axis=2) * char.unit / 0.02) ** 2
        best, came = cost[0], []
        for row in cost[1:]:
            through = best[:, None] + change
            came.append(through.argmin(0))
            best = through.min(0) + row
        path = [int(best.argmin())]
        for c in reversed(came):
            path.append(int(c[path[-1]]))
        o = tries[path[::-1]]
        w = np.exp(-0.5 * (np.arange(-6, 7) / 2.0) ** 2)
        soft = np.stack([np.convolve(np.pad(o[:, x], 6), w / w.sum(), "valid") for x in range(2)], 1)
        hold = np.array([0.0 if q else float(takepart.smooth(np.array(min(abs(i - j) for j in np.flatnonzero(fixed))), 0, 4)) for i, q in enumerate(fixed)])[:, None]
        soft *= hold
        go[a:b + 1] = up[a:b + 1] * soft[:, :1] + out[a:b + 1] * soft[:, 1:]
        any_ = True
    return go if any_ else None
