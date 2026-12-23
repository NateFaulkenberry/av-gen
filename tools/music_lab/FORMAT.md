# Music Lab files

Two JSON files, the same shape: **truth** (what a song contains) and **estimate** (what a method says it contains). The
scorer compares one with the other and knows nothing about where either came from.

Folders:

```
<songs>/<id>/truth.json        generated songs: written by generate/; real songs: committed under real/truth/
<songs>/<id>/mix.wav           plus one file per stem
<estimates>/<method>/<id>.json
```

Third-party audio lives outside the repo. Truth we wrote ourselves for a real song may be committed. Annotations
published by a dataset stay in the lab folder and are converted there, never committed.

## Rules

- Times are seconds from the start of the mix file. Spans are `[start, end)`.
- **A missing field means "not known" and is not scored. An empty list means "known to be none" and is.**
- Numbers are written with enough digits to land on the same sample at 48 kHz.
- Unknown fields are ignored, so either side can add notes.

## truth.json

```json
{
  "format": "avgen-music-lab-truth",
  "version": 1,
  "id": "g1-house",
  "title": "House with a build and a drop",
  "origin": "generated",
  "use": "tune",
  "licence": "ours",
  "durationSeconds": 92.9,
  "audio": {
    "mix": "mix.wav",
    "stems": { "kick": { "file": "kick.wav", "role": "drums", "label": "Kick" } }
  },
  "tempo": [ { "start": 0, "end": 92.9, "bpm": 124, "bpmEnd": 124 } ],
  "meter": [ { "start": 0, "beatsPerBar": 4, "beatUnit": 4 } ],
  "beats": [0.0, 0.484],
  "downbeats": [0.0],
  "sections": [ { "start": 0, "end": 15.5, "label": "intro", "group": "A", "occurrence": 0 } ],
  "keys": [ { "start": 0, "end": 92.9, "tonic": "A", "mode": "minor" } ],
  "chords": [ { "start": 0, "end": 1.94, "label": "A:min" } ],
  "events": [ { "type": "build", "start": 46.5, "end": 62.0, "stems": ["riser"], "ambiguous": false } ],
  "activity": { "kick": [ [0, 46.5], [62.0, 92.9] ] },
  "onsets": { "kick": [0.0, 0.484] },
  "relations": [ { "a": "kick", "b": "bass", "type": "together", "lagMs": 20, "start": 0, "end": 92.9 } ],
  "provenance": { "sections": "generated" },
  "notes": []
}
```

| Field | Values |
|---|---|
| `origin` | `generated`, `real` |
| `use` | `tune` may set a threshold in the product. `score` only judges. `holdout` is not looked at until the end |
| `licence` | `ours`, or the licence's short name. Anything non-commercial must have `use: score` |
| `tempo` | An empty list means the song has no tempo |
| `sections[].label` | Lower case, free text. Scored by `group`, not by name |
| `keys[].tonic` | `C C# D D# E F F# G G# A A# B`; `mode` is `major` or `minor` |
| `events[].type` | `build`, `drop`, `break`, `entrance`, `exit`, `silence` |
| `events[].ambiguous` | True: neither a hit nor a miss counts |
| `relations[].type` | `together`, `alternating`, `same grid`, `unrelated`. `lagMs` is how far `b` comes after `a` |
| `provenance` | Per field: `generated`, `published` (by the dataset), `rule` (computed from the stems), `read` (marked from pictures and numbers, not heard), `heard` |

`read` answers are reported apart from the rest, because nobody listened.

## Estimate

The same fields, plus:

```json
{
  "format": "avgen-music-lab-estimate",
  "version": 1,
  "id": "g1-house",
  "method": "engine",
  "methodVersion": "commit or release",
  "input": "mix",
  "beatsConfidence": 0.8,
  "sections": [ { "start": 0, "end": 15.5, "label": "intro", "group": "0", "confidence": 0.6 } ],
  "unavailable": [ { "what": "sections", "reason": "fewer than 8 beats" } ],
  "cost": { "seconds": 1.2, "peakMemoryMb": 210, "cached": false }
}
```

`input` is `mix`, `stems`, or `stem:<key>`. A method that heard the stems is never compared with one that heard only the
mix without saying so. `confidence` may sit on any item, and is absent when the method gives none. A field the method
cannot produce is missing and named in `unavailable`; a field it produced and found empty is `[]`.

### Fields the engine writes beyond the truth's

```json
{
  "steadyBeat": { "steady": true, "confidence": 0.8, "periodicity": 0.31, "consistency": 0.92, "windows": 12, "basis": "..." },
  "stemsHeard": true,
  "keys": [ { "start": 0, "end": 92.9, "tonic": "A", "mode": "minor", "confidence": 0.7, "alternatives": [ { "name": "C major", "relation": "relative" } ] } ],
  "sectionKeys": [ { "section": "s1", "start": 0, "end": 15.5, "tonic": "A", "mode": "minor", "confidence": 0.6 } ],
  "events": [ { "type": "build", "start": 61.9, "end": 77.4, "stems": ["riser"], "confidence": 0.75, "basis": ["..."] } ],
  "activity": { "kick": [ [0, 46.5], [62.0, 92.9] ] },
  "loudness": { "integratedLufs": -9.1, "shortTermMaxLufs": -6.8, "rangeLu": 5.2, "truePeakDbtp": -0.4 }
}
```

- `steadyBeat`: the engine's judgement of whether the music has a steady beat. When `steady` is false the engine claims no
  tempo, beats, bar lines or meter: they are written as empty lists, which the scorer reads as "none".
- `stemsHeard` is true when the method heard the stems as well as the mix (`input` is then `mix+stems`). Only then are
  entrances and exits (events of those types, one stem each) scored, stem by stem, against the edges of the truth's
  `activity` spans (`edgePrecision`, `edgeRecall`, `edgeF1`, within one second). Builds, drops, breaks and silences are
  scored apart as `structEventPrecision` and `structEventRecall`, within one bar.
- `keys` holds the whole song's key, or is empty when the engine says "no clear key". `sectionKeys` are per detected
  section and are scored as `sectionKeyWeighted` against the truth key in force at each section's middle.
- `loudness` has no truth in the lab; it is checked against synthesised reference signals in the unit tests.
