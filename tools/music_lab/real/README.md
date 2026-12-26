# Real test music

Downloads the approved real test songs into a lab folder outside the repo, unpacks them, and converts the published
annotations to the truth format in `../FORMAT.md`. Nothing here is audio or dataset data: only the tools, the list of
sources (`sources.json`) and the stem groupings (`groups.json`).

The lab folder (call it `LAB`) holds `downloads/<item>/` (archives, kept), `unpacked/` (working copies) and `songs/<id>/`
(audio, `truth.json`). It stays under 60 GB. The tools need a venv with numpy, scipy, soundfile, mido, openpyxl and
pytest, made with `uv` inside the lab folder (set `UV_PYTHON_INSTALL_DIR` and `UV_CACHE_DIR` there too).

```
LAB=~/Documents/GitHub/av-gen-music-lab
PY=$LAB/venv/bin/python

python3 fetch.py $LAB                  # download and verify everything in sources.json (resumable)
python3 fetch.py $LAB --check          # verify only
$PY -I convert.py $LAB eif r5 msx ...  # convert; sets below. --force starts a set again from the archive
$PY -I verify.py $LAB                  # every song loads, rates agree, FORMAT.md rules hold
$PY -m pytest tools/music_lab/real     # tests on small made-up inputs
```

`fetch.py` refuses a file whose size or sha256 differs from `sources.json` and deletes it. Downloads are untrusted data:
`convert.py` lists each archive first, refuses absolute or `..` paths and symbolic links, and never runs anything from
them. Run the converters and verifier with `python -I`.

`r10` is a 7z archive: unpack it first with `bsdtar xf $LAB/downloads/nin/LettingYouMulti-tracks.7z` inside an empty
`$LAB/unpacked/nin/`. AlbumDB's one song is read out of its large zip by byte range, so the rest is never downloaded.

## Convert sets

| Set | Songs | Truth fields |
|---|---|---|
| `eif` | `r1-sodium`, `r2-potassium`, `r3-lithium` | tempo, keys (published), activity (rule) |
| `r4` | `r4-take-five` | tempo, meter, beats, downbeats, chords, sections, soloists (extra field), activity |
| `r5` | `r5-ches` | tempo, meter, beats, downbeats, onsets (from MIDI), activity |
| `r6`, `r7`, `r8` | The Spheres excerpt, Ghostly Ambience, Living Room Floor | activity (rule); `r8` also tempo (uploader) |
| `r9`, `r10`, `r11` | Take On The Seas (rock), Letting You (industrial rock), Eat My Shorts (experimental) | sections, activity; `r10` also tempo, meter, beats, downbeats; `r11` tempo |
| `jazz` | `jazz-NN`, `jazz-NN-alt` | as `r4`, preferred and alternate take of each of the 50 async songs |
| `msx` | `msx-ms_NNN` | tempo, meter, beats, downbeats, onsets |
| `cand` | `cand-<name>` | beats, downbeats, meter |
| `aam` | `aam-NNNN` | beats, downbeats, meter, chords, sections, keys, tempo, onsets |
| `gs` | `gs-<id>` | keys |

Bulk songs link to the unpacked audio (symlinks inside the lab folder); core songs hold their own copies. Core songs with
many stems keep every original under `stems/` and add a grouping of at most 8 under `groups/`, listed as `audio.stems`
(the originals are `audio.allStems`). The groupings are in `groups.json`; roles are drums, bass, synth, vocal or other.
A song with no mix gets one: the plain sum of its stems scaled to a peak of -1 dBFS, with the same scale applied to the
stems.

## Rules the converters follow

- Activity is computed here from the stems: 20 ms RMS above -60 dBFS and within 45 dB of the stem's loudest window;
  gaps under 1 s are joined and bursts under 0.25 s dropped. Provenance `rule`.
- For the CC0 songs the supplied master stays as `mix.wav`; where the stems sit in it is
  agreed stem by stem on their attacks, stored in `masterAlignment`, and activity times are moved into master time.
- Sections nobody published are left out, except on `r6` to `r9` and `r11`: `READ_SECTIONS` in `convert.py` holds them, read
  from the stems' levels before any detector's answer was looked at, provenance `read`. Events are left out.
- Non-commercial material has `use: score`. `r3-lithium` is `holdout`.
