"""Shared pieces of the generated music-lab songs: the Song builder (stems -> mix + truth.json), a few synths, and
small music helpers. Reuses the Audio Response Lab's instruments and WAV writer (tools/audio_lab/make_fixtures.py,
read only). Standard library and numpy only."""
import hashlib
import json
import sys
from pathlib import Path

sys.dont_write_bytecode = True
HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parents[1] / "audio_lab"))

import numpy as np  # noqa: E402

import make_fixtures as mf  # noqa: E402

RATE = mf.RATE
AUDIBLE = 2.0e-3      # a sample counts as sound for an activity span above this (about -60 dB RMS for a sine, panned)
BRIDGE = 2.0          # activity: a gap shorter than this does not end a span
PEAK_CEILING = 0.95   # the whole song is scaled by one constant if it would exceed this (a gain, not a limiter)
NAMES = ["C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"]

ACTIVITY_NOTE = ("activity: spans where the stem is above -60 dB RMS (50 ms windows); a gap shorter than 2 s does not "
                 "end a span. onsets: the sample at which each note or hit was written (attack 3 ms or faster).")


def q(t):
    """A time rounded to the sample it lands on, written with enough digits to land there again."""
    return round(int(round(t * RATE)) / RATE, 7)


def mtof(m):
    return 440.0 * 2.0 ** ((m - 69) / 12.0)


CHORDS = {"maj": (0, 4, 7), "min": (0, 3, 7), "maj7": (0, 4, 7, 11), "min7": (0, 3, 7, 10), "dom7": (0, 4, 7, 10),
          "min9": (0, 3, 7, 10, 14), "maj9": (0, 4, 7, 11, 14), "sus2": (0, 2, 7)}


def chord_label(pc, quality):
    return "%s:%s" % (NAMES[pc % 12], "min" if quality.startswith("min") else "maj")


def voicing(pc, quality, low=55, span=None, invert=0):
    """Midi notes of a chord, root at the lowest note >= low, optionally inverted (lowest notes moved up an octave)."""
    root = low + ((pc - low) % 12)
    notes = [root + i for i in CHORDS[quality]]
    for _ in range(invert):
        notes = notes[1:] + [notes[0] + 12]
    return notes


def tt(dur):
    return np.arange(int(round(dur * RATE))) / RATE


def synth(hz, dur, partials=((1, 1.0),), attack=0.003, release=0.02, tau=None, amp=0.3, detune=(0.0,), vib=0.0,
          phases=None):
    """Additive voice: mono float64 that starts at its attack. `tau` is an exponential decay, `detune` a list of
    cents (one voice each), `vib` a vibrato depth in cents. The last `release` seconds fall linearly to zero."""
    t = tt(dur)
    out = np.zeros(len(t))
    wsum = 0.0
    for vi, c in enumerate(detune):
        f = hz * 2.0 ** (c / 1200.0)
        if vib:
            ph = 2 * np.pi * np.cumsum(f * 2.0 ** (vib / 1200.0 * np.sin(2 * np.pi * 5.3 * t))) / RATE
        else:
            ph = 2 * np.pi * f * t
        for pi_, (k, w) in enumerate(partials):
            if f * k > 14000.0:
                continue
            off = 0.0 if phases is None else phases[(vi * len(partials) + pi_) % len(phases)]
            out += w * np.sin(k * ph + off)
            wsum += w
    out *= amp / max(wsum / len(detune), 1e-9) / len(detune)
    env = np.minimum(1.0, t / max(attack, 1.0 / RATE))
    if tau:
        env = env * np.exp(-t / tau)
    r = min(len(t), int(release * RATE))
    if r > 0:
        env[-r:] *= np.linspace(1.0, 0.0, r)
    return out * env


def gated(notes, gap=0.03, until=None):
    """notes: sorted [(t, dur, ...)]; each duration is cut so it ends `gap` s before the next start (so every note
    starts from a quiet moment and shows an energy rise)."""
    out = []
    for i, n in enumerate(notes):
        d = n[1]
        if i + 1 < len(notes):
            d = min(d, notes[i + 1][0] - n[0] - gap)
        elif until is not None:
            d = min(d, until - n[0] - gap)
        if d > 0.02:
            out.append((n[0], d) + tuple(n[2:]))
    return out


class Song:
    def __init__(self, sid, title, duration, seed):
        self.id, self.title, self.seed = sid, title, seed
        self.n = int(round(duration * RATE))
        self.duration = self.n / RATE
        self.rng = np.random.Generator(np.random.PCG64(seed))
        self.stems = {}
        self.fade = None   # (t0, t1): a master fade-out applied as notes are written

    def sub_rng(self, code):
        return np.random.Generator(np.random.PCG64(np.random.SeedSequence([self.seed, code])))

    def stem(self, key, role, label, onsets=True):
        self.stems[key] = dict(role=role, label=label, buf=np.zeros((self.n, 2), np.float32), ext=[], on=[],
                               has_onsets=onsets)

    def add(self, key, t, seg, gain=1.0, pan=0.0, onset=None):
        st = self.stems[key]
        s = int(round(t * RATE))
        seg = np.asarray(seg, dtype=np.float64) * gain
        if s >= self.n or len(seg) == 0:
            return
        seg = seg[: self.n - s]
        if self.fade is not None:
            f0, f1 = self.fade
            tw = (s + np.arange(len(seg))) / RATE
            seg = seg * np.clip((f1 - tw) / (f1 - f0), 0.0, 1.0)
        l, r = mf.pan_gains(pan)
        st["buf"][s:s + len(seg), 0] += (seg * l).astype(np.float32)
        st["buf"][s:s + len(seg), 1] += (seg * r).astype(np.float32)
        loud = np.nonzero(np.abs(seg) * max(l, r) > AUDIBLE * 0.7)[0]
        if len(loud):
            st["ext"].append((s + int(loud[0]), s + int(loud[-1]) + 1))
        if onset is None:
            onset = st["has_onsets"]
        if onset:
            st["on"].append(s)

    def spans(self, key):
        ext = sorted(self.stems[key]["ext"])
        out = []
        for a, b in ext:
            if out and (a - out[-1][1]) / RATE < BRIDGE:
                out[-1][1] = max(out[-1][1], b)
            else:
                out.append([a, b])
        for i in range(len(out) - 1):
            gap = (out[i + 1][0] - out[i][1]) / RATE
            if 1.8 <= gap <= 2.2:
                raise ValueError("%s/%s: a %.2f s gap sits too near the 2 s bridge rule" % (self.id, key, gap))
        return [[q(a / RATE), q(b / RATE)] for a, b in out]

    def finish(self, out_dir, *, tempo, meter, beats, downbeats, sections, keys=None, chords=None, events=None,
               relations=None, notes=(), auto_events=(), extra_provenance=None):
        d = Path(out_dir) / self.id
        d.mkdir(parents=True, exist_ok=True)
        total = np.zeros((self.n, 2), np.float64)
        for st in self.stems.values():
            total += st["buf"]
        peak = float(np.abs(total).max())
        scale = min(1.0, PEAK_CEILING / peak) if peak > 0 else 1.0
        if scale < 1.0:
            for st in self.stems.values():
                st["buf"] *= np.float32(scale)
            total = np.zeros((self.n, 2), np.float64)
            for st in self.stems.values():
                total += st["buf"]
        mix = total.astype(np.float32)
        assert float(np.abs(mix).max()) < 0.98
        files = {"mix.wav": mix}
        for k, st in self.stems.items():
            files["%s.wav" % k] = st["buf"]
        info = {}
        for name, data in files.items():
            raw = mf.wav_bytes(data)
            (d / name).write_bytes(raw)
            info[name] = hashlib.sha256(raw).hexdigest()
        activity = {k: self.spans(k) for k in self.stems}
        ev = list(events or [])
        for k in auto_events:
            for a, b in activity[k]:
                if a > 0.05:
                    ev.append({"type": "entrance", "start": a, "end": a, "stems": [k], "ambiguous": False})
                if b < self.duration - 0.05:
                    ev.append({"type": "exit", "start": b, "end": b, "stems": [k], "ambiguous": False})
        ev.sort(key=lambda e: (e["start"], e["type"], e["stems"] if "stems" in e else []))
        onsets = {k: sorted(set(round(s / RATE, 7) for s in st["on"])) for k, st in self.stems.items()
                  if st["has_onsets"]}
        truth = {
            "format": "avgen-music-lab-truth", "version": 1, "id": self.id, "title": self.title,
            "origin": "generated", "use": "tune", "licence": "ours", "durationSeconds": self.duration,
            "audio": {"mix": "mix.wav", "stems": {k: {"file": "%s.wav" % k, "role": st["role"], "label": st["label"]}
                                                  for k, st in self.stems.items()}},
            "tempo": tempo, "meter": meter, "beats": beats, "downbeats": downbeats, "sections": sections,
        }
        if keys is not None:
            truth["keys"] = keys
        if chords is not None:
            truth["chords"] = chords
        truth["events"] = ev
        truth["activity"] = activity
        truth["onsets"] = onsets
        if relations is not None:
            truth["relations"] = relations
        truth["provenance"] = {k: "generated" for k in truth if k in (
            "tempo", "meter", "beats", "downbeats", "sections", "keys", "chords", "events", "activity", "onsets",
            "relations")}
        truth["notes"] = list(notes) + [ACTIVITY_NOTE]
        raw = json.dumps(truth, indent=1).encode()
        (d / "truth.json").write_bytes(raw + b"\n")
        info["truth.json"] = hashlib.sha256(raw + b"\n").hexdigest()
        return {"id": self.id, "durationSeconds": self.duration, "peak": float(np.abs(mix).max()), "files": info}


def beat_lists(times, per_bar, offset=0):
    """beats = every pulse time; downbeats = every per_bar-th (all rounded to the sample)."""
    beats = [q(t) for t in times]
    return beats, beats[offset::per_bar]


def sections_json(rows):
    """rows: (start, end, label, group) in order; occurrence counted per group."""
    seen, out = {}, []
    for a, b, label, group in rows:
        occ = seen.get(group, 0)
        seen[group] = occ + 1
        out.append({"start": q(a), "end": q(b), "label": label, "group": group, "occurrence": occ})
    return out
