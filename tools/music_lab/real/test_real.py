"""Tests for the real-music tools, on small made-up inputs. Run: python -m pytest tools/music_lab/real"""
import io, json, os, sys, zipfile, hashlib
import numpy as np
import pytest
import soundfile as sf

sys.path.insert(0, os.path.dirname(__file__))
import labio, convert, verify, fetch


def tone(seconds, rate=1000, level=0.5):
    n = int(seconds * rate)
    return (level * np.sin(2 * np.pi * 50 * np.arange(n) / rate)).astype(np.float64)


# ---- safe unzip -------------------------------------------------------------
def make_zip(path, names):
    with zipfile.ZipFile(path, "w") as z:
        for n in names:
            z.writestr(n, b"x")


def test_unsafe_names_refused(tmp_path):
    for bad in ["/etc/passwd", "../evil.txt", "a/../../evil.txt", "a\\..\\b"]:
        z = tmp_path / "bad.zip"
        make_zip(z, [bad])
        with pytest.raises(labio.UnsafeArchive):
            labio.safe_unzip(str(z), str(tmp_path / "out"))
    assert not (tmp_path / "evil.txt").exists()


def test_unzip_skips_junk_and_extracts(tmp_path):
    z = tmp_path / "ok.zip"
    make_zip(z, ["a/b.txt", "__MACOSX/a/._b.txt", "a/.DS_Store"])
    out = tmp_path / "out"
    done = labio.safe_unzip(str(z), str(out))
    assert done == ["a/b.txt"] and (out / "a" / "b.txt").exists()


def test_unzip_refuses_nonempty_dest(tmp_path):
    z = tmp_path / "ok.zip"
    make_zip(z, ["a.txt"])
    out = tmp_path / "out"
    out.mkdir()
    (out / "x").write_text("1")
    with pytest.raises(labio.UnsafeArchive):
        labio.safe_unzip(str(z), str(out))


# ---- activity rule ----------------------------------------------------------
def test_activity_rule_basic():
    rate = 1000
    sil = np.zeros(2 * rate)
    x = np.concatenate([sil, tone(3, rate), sil, tone(2, rate), sil])  # on 2-5 and 7-9
    spans = labio.activity_spans(x[:, None], rate)
    assert len(spans) == 2
    assert spans[0][0] == pytest.approx(2.0, abs=0.03) and spans[0][1] == pytest.approx(5.0, abs=0.03)
    assert spans[1][0] == pytest.approx(7.0, abs=0.03)


def test_activity_joins_short_gaps_and_drops_short_bursts():
    rate = 1000
    z = lambda s: np.zeros(int(s * rate))
    # two tones 0.5 s apart join; a 0.1 s blip is dropped
    x = np.concatenate([tone(1, rate), z(0.5), tone(1, rate), z(2), tone(0.1, rate), z(1)])
    spans = labio.activity_spans(x[:, None], rate)
    assert len(spans) == 1 and spans[0][1] - spans[0][0] == pytest.approx(2.5, abs=0.05)


def test_activity_relative_threshold():
    rate = 1000
    # a very quiet part 50 dB under a loud one is outside the 45 dB window
    loud = tone(1, rate, 0.5)
    quiet = tone(1, rate, 0.5 * 10 ** (-50 / 20))  # about -56 dBFS rms: above -60, but 50 dB down
    gap = np.zeros(2000)
    spans = labio.activity_spans(np.concatenate([loud, gap, quiet])[:, None], rate)
    assert len(spans) == 1 and spans[0][1] < 1.1


def test_activity_silent_file_is_empty():
    assert labio.activity_spans(np.zeros((5000, 1)), 1000) == []


def test_activity_below_absolute_floor():
    x = tone(3, 1000, 10 ** (-70 / 20))
    assert labio.activity_spans(x[:, None], 1000) == []


# ---- mix and lag ------------------------------------------------------------
def test_mix_scale_peak_minus_one(tmp_path):
    a, b = tmp_path / "a.wav", tmp_path / "b.wav"
    sf.write(a, tone(1, 8000, 0.9), 8000, subtype="PCM_24")
    sf.write(b, tone(1, 8000, 0.9), 8000, subtype="PCM_24")
    out = tmp_path / "mix.wav"
    scale = labio.write_sum_mix([str(a), str(b)], str(out))
    y, _ = sf.read(out)
    assert np.max(np.abs(y)) == pytest.approx(10 ** (-1 / 20), abs=1e-3)
    assert scale == pytest.approx(10 ** (-1 / 20) / 1.8, rel=1e-2)


def test_lag_and_gain():
    rng = np.random.default_rng(1)
    s = rng.standard_normal(20000)
    master = np.concatenate([np.zeros(37), 0.5 * s])[:20000]
    lag, gain = labio.lag_gain(master, s)
    assert lag == 37 and gain == pytest.approx(0.5, rel=0.02)
    lag, gain = labio.lag_gain(s, master)
    assert lag == -37


def test_stem_lag_survives_takes_the_master_leaves_out():
    """The master holds two of the stems, one inverted; the sum also holds a loud repeating take it does not."""
    rate, rng = 8000, np.random.default_rng(3)
    n = 20 * rate

    def hits(times, seed):
        x, r = np.zeros(n), np.random.default_rng(seed)
        for t in times:
            i = int(t * rate)
            x[i:i + 400] += r.standard_normal(400) * np.exp(-np.arange(400) / 80.0)
        return x
    kick = hits(np.sort(rng.uniform(0.5, 19, 40)), 1)
    hat = hits(np.sort(rng.uniform(0.5, 19, 60)), 2)
    unused = 4.0 * np.sin(2 * np.pi * 50 * np.arange(n) / rate)
    hum = 2.0 * np.sin(2 * np.pi * 50 * np.arange(n) / rate + 1.0)   # held bass in both, at another phase
    late = 271
    master = np.concatenate([np.zeros(late), kick - hat])[:n] + hum
    stems = [("kick", kick), ("hat", hat), ("unused", unused)]
    got = labio.stem_lag(master, stems, rate)
    assert got["lag"] == late and got["stems"] == 2
    whole, _ = labio.lag_gain(master, kick + hat + unused)           # why the sum is not used
    assert abs(whole - late) > 8
    assert labio.stem_lag(master, [("noise", rng.standard_normal(n))], rate) is None


# ---- truth validation -------------------------------------------------------
def good_truth():
    return {"format": "avgen-music-lab-truth", "version": 1, "id": "x", "title": "t", "origin": "real",
            "use": "score", "licence": "CC BY-NC-SA 4.0", "durationSeconds": 10.0,
            "audio": {"mix": "mix.wav", "stems": {"k": {"file": "k.wav", "role": "drums", "label": "K"}}},
            "tempo": [{"start": 0, "end": 10, "bpm": 120, "bpmEnd": 120}],
            "keys": [{"start": 0, "end": 10, "tonic": "C", "mode": "major"}],
            "sections": [{"start": 0, "end": 5, "label": "a", "group": "A", "occurrence": 0}],
            "beats": [0.0, 0.5], "provenance": {"tempo": "published"}}


def test_validate_accepts_good():
    assert verify.check_truth(good_truth()) == []


def test_validate_rejects_bad():
    t = good_truth(); t["keys"][0]["tonic"] = "Db"
    assert any("tonic" in e for e in verify.check_truth(t))
    t = good_truth(); t["audio"]["stems"]["k"]["role"] = "guitar"
    assert any("role" in e for e in verify.check_truth(t))
    t = good_truth(); t["use"] = "tune"
    assert any("non-commercial" in e for e in verify.check_truth(t))
    t = good_truth(); t["sections"][0]["end"] = -1
    assert any("span" in e for e in verify.check_truth(t))
    t = good_truth(); t["beats"] = [1.0, 0.5]
    assert any("beats" in e for e in verify.check_truth(t))
    t = good_truth(); t["format"] = "x"
    assert verify.check_truth(t)


def test_commercial_flag():
    assert verify.is_non_commercial("CC BY-NC-SA 4.0")
    assert not verify.is_non_commercial("CC BY 4.0")
    assert not verify.is_non_commercial("CC0 1.0")


# ---- fetch ------------------------------------------------------------------
def test_checksum_mismatch_refused(tmp_path):
    f = tmp_path / "a.bin"; f.write_bytes(b"hello")
    good = hashlib.sha256(b"hello").hexdigest()
    assert fetch.verify_file(str(f), good, 5)
    assert not fetch.verify_file(str(f), "0" * 64, 5)
    assert not fetch.verify_file(str(f), good, 6)


def test_fetch_local_url_and_refuses_bad(tmp_path):
    src = tmp_path / "src.bin"; src.write_bytes(b"data" * 100)
    sha = hashlib.sha256(src.read_bytes()).hexdigest()
    ok = fetch.fetch_one("file://" + str(src), str(tmp_path / "d1"), "src.bin", sha, 400)
    assert ok and (tmp_path / "d1" / "src.bin").read_bytes() == src.read_bytes()
    # second call is a no-op on a verified file
    assert fetch.fetch_one("file://" + str(src), str(tmp_path / "d1"), "src.bin", sha, 400)
    with pytest.raises(fetch.ChecksumMismatch):
        fetch.fetch_one("file://" + str(src), str(tmp_path / "d2"), "src.bin", "0" * 64, 400)
    assert not (tmp_path / "d2" / "src.bin").exists()


def test_sources_json_has_no_local_paths():
    p = os.path.join(os.path.dirname(__file__), "sources.json")
    if os.path.exists(p):
        txt = open(p).read()
        assert "/Users/" not in txt and "/home/" not in txt


# ---- EIF (CC0 stems with a master) ------------------------------------------
def make_eif_zip(path, rate=8000, seconds=6, master_trim=0.25):
    """Three stems and a master that is the stem sum, trimmed at the start by master_trim seconds."""
    n = int(rate * seconds)
    t = np.arange(n) / rate
    kick = np.where((t % 1.0) < 0.1, 0.6 * np.sin(2 * np.pi * 60 * t), 0.0)
    bass = np.where(t > 2.0, 0.3 * np.sin(2 * np.pi * 110 * t), 0.0)
    vox = np.where((t > 3) & (t < 5), 0.2 * np.sin(2 * np.pi * 440 * t), 0.0)
    total = kick + bass + vox
    master = total[int(master_trim * rate):]
    def wav(x):
        b = io.BytesIO(); sf.write(b, np.stack([x, x], 1), rate, format="WAV", subtype="PCM_24"); return b.getvalue()
    with zipfile.ZipFile(path, "w") as z:
        z.writestr("9.Test_STEMS/9.Test_Master.wav", wav(master))
        z.writestr("9.Test_STEMS/9.Test_Stem_KICK.wav", wav(kick))
        z.writestr("9.Test_STEMS/9.Test_Stem_SY BASS.wav", wav(bass))
        z.writestr("9.Test_STEMS/9.Test_Stem_VOX LEAD.wav", wav(vox))
        z.writestr("9.Test_STEMS/README.md", b"x")
        z.writestr("__MACOSX/9.Test_STEMS/._9.Test_Master.wav", b"x")


EIF_TEST = {"id": "rt", "title": "Test", "prefix": "9.Test", "zip": "t.zip", "folder": "eif-test", "bpm": 120.0,
            "tonic": "G", "mode": "minor", "use": "tune", "groups": "rt"}
EIF_GROUPS = {"rt": {"drums": {"role": "drums", "label": "Drums", "members": ["kick"]},
                     "bass": {"role": "bass", "label": "Bass", "members": ["sy_bass"]},
                     "vocal": {"role": "vocal", "label": "Voice", "members": ["vox_lead"]}}}


def test_stem_key():
    assert convert.stem_key("3.Sodium_Stem_K & SN.wav", "3.Sodium") == "k_sn"
    assert convert.stem_key("3.Sodium_Stem_MINILOGUE_SYNTH.wav", "3.Sodium") == "minilogue_synth"
    assert convert.stem_key("2.Lithium_Stem_BGVOX 1.wav", "2.Lithium") == "bgvox_1"


def test_groups_must_cover_every_stem_once():
    convert.check_groups(["a", "b"], {"g": {"role": "drums", "members": ["a", "b"]}})
    with pytest.raises(ValueError):
        convert.check_groups(["a", "b"], {"g": {"role": "drums", "members": ["a"]}})
    with pytest.raises(ValueError):
        convert.check_groups(["a"], {"g": {"role": "drums", "members": ["a"]}, "h": {"role": "other", "members": ["a"]}})
    with pytest.raises(ValueError):
        convert.check_groups(["a"], {"g": {"role": "guitar", "members": ["a"]}})
    with pytest.raises(ValueError):
        convert.check_groups(["a"] * 1, {f"g{i}": {"role": "other", "members": ["a"] if i == 0 else []} for i in range(9)})


def test_convert_eif_end_to_end(tmp_path):
    lab = tmp_path / "lab"
    (lab / "downloads" / "eif-test").mkdir(parents=True)
    make_eif_zip(str(lab / "downloads" / "eif-test" / "t.zip"))
    res = convert.convert_eif(str(lab), EIF_TEST, EIF_GROUPS)
    d = lab / "songs" / "rt"
    t = json.load(open(d / "truth.json"))
    assert verify.check_truth(t) == []
    errs, rep = verify.check_song(str(d))
    assert errs == []
    assert set(t["audio"]["stems"]) == {"drums", "bass", "vocal"}
    assert len(t["audio"]["allStems"]) == 3
    assert t["tempo"][0]["bpm"] == 120.0 and t["keys"][0]["tonic"] == "G"
    assert "sections" not in t and "events" not in t
    # the master starts 0.25 s later than the stems in file time: lag is -0.25 s of stems vs master
    assert res["lagSeconds"] == pytest.approx(-0.25, abs=0.002)
    # kick is active from 0 in stem time, which is 0 (clipped) in mix time; vocal 3..5 in stems is 2.75..4.75 in mix
    v = t["activity"]["vocal"]
    assert v[0][0] == pytest.approx(2.75, abs=0.05) and v[0][1] == pytest.approx(4.75, abs=0.05)
    assert t["provenance"]["activity"] == "rule" and t["provenance"]["tempo"] == "published"
    assert (d / "groups" / "drums.wav").exists() and (d / "stems" / "kick.wav").exists()
    assert not os.path.exists(str(lab / "unpacked" / "eif-test" / "9.Test_STEMS" / "9.Test_Master.wav"))


def test_convert_eif_holdout_skips_nothing_but_marks_use(tmp_path):
    lab = tmp_path / "lab"
    (lab / "downloads" / "eif-test").mkdir(parents=True)
    make_eif_zip(str(lab / "downloads" / "eif-test" / "t.zip"))
    spec = dict(EIF_TEST, use="holdout")
    convert.convert_eif(str(lab), spec, EIF_GROUPS)
    assert json.load(open(lab / "songs" / "rt" / "truth.json"))["use"] == "holdout"


# ---- bulk sets: candombe, tiny AAM, GiantSteps+, mshoxxDB ------------------------------------------------------
def test_parse_candombe():
    beats, downs, per = convert.parse_candombe("0.5,1.1\n1.0,1.2\n1.5,1.3\n2.0,1.4\n2.5,2.1\n")
    assert beats == [0.5, 1.0, 1.5, 2.0, 2.5] and downs == [0.5, 2.5] and per == 4


def test_parse_candombe_ignores_blank_and_bad_lines():
    beats, downs, per = convert.parse_candombe("\n0.5,1.1\nnot,a line\n1.0,1.2\n")
    assert beats == [0.5, 1.0] and downs == [0.5] and per == 2


ARFF_BEATS = """@RELATION 'Beat information of 0001'

@ATTRIBUTE 'Start time in seconds' NUMERIC
@ATTRIBUTE 'Bar count' NUMERIC
@ATTRIBUTE 'Quarter count' NUMERIC
@ATTRIBUTE 'Chord name' STRING

@DATA
0.0,1,1,'Fmaj'
0.5,1,2,'Fmaj'
1.0,1,3,'A#maj'
1.5,1,4,'A#maj'
2.0,2,1,'Amin'
"""
ARFF_SEG = """@RELATION 'Segment information of 0001'
@ATTRIBUTE 'Start time in seconds' NUMERIC
@ATTRIBUTE 'Mark' STRING
@ATTRIBUTE 'Tempo' NUMERIC
@ATTRIBUTE 'Key' STRING
@ATTRIBUTE 'Instruments' STRING
@ATTRIBUTE 'Generator' STRING
@DATA
0.0,'A',120,'Fmaj','[TenorSax,Ukulele]','[MelodyBow,ChordArpeggios]'
2.0,'A',120,'Fmaj','[TenorSax,Ukulele]','[MelodyBow,ChordArpeggios]'
4.0,'C',100,'Gmin','[Drums]','[x]'
6.0,'end',0,'','[]','[]'
"""


def test_parse_arff():
    attrs, rows = convert.parse_arff(ARFF_BEATS)
    assert attrs[0] == "Start time in seconds" and len(rows) == 5 and rows[2][3] == "A#maj"


def test_aam_annotations():
    t = convert.aam_truth_fields(ARFF_BEATS, ARFF_SEG, duration=6.0)
    assert t["beats"] == [0.0, 0.5, 1.0, 1.5, 2.0] and t["downbeats"] == [0.0, 2.0]
    assert t["meter"][0]["beatsPerBar"] == 4
    assert t["chords"][0] == {"start": 0.0, "end": 1.0, "label": "F:maj"}
    assert t["chords"][1]["label"] == "A#:maj" and t["chords"][-1]["label"] == "A:min" and t["chords"][-1]["end"] == 6.0
    assert [s["label"] for s in t["sections"]] == ["a", "a", "c"]
    assert [s["occurrence"] for s in t["sections"]] == [0, 1, 0]
    assert t["sections"][-1]["end"] == 6.0 and t["sections"][1]["end"] == 4.0
    assert [k["tonic"] + k["mode"] for k in t["keys"]] == ["Fmajor", "Gminor"]
    assert [x["bpm"] for x in t["tempo"]] == [120.0, 100.0]


def test_aam_onsets():
    arff = ("@RELATION 'x'\n@ATTRIBUTE 'Onset time in seconds' NUMERIC\n@ATTRIBUTE 'Onset events of Drums' STRING\n"
            "@ATTRIBUTE 'Onset events of Cello' STRING\n@DATA\n0.0,'[36]','[]'\n0.5,'[]','[+40]'\n1.0,'[38]','[40]'\n")
    assert convert.aam_onsets(arff) == {"Drums": [0.0, 1.0], "Cello": [1.0]}


def test_key_names():
    assert convert.key_of("G minor") == ("G", "minor")
    assert convert.key_of("C Major") == ("C", "major")
    assert convert.key_of("Ab minor phrygian") == ("G#", "minor")
    assert convert.key_of("C minor dorian") == ("C", "minor")
    assert convert.key_of("C major ionian") == ("C", "major")
    assert convert.key_of("D mixolydian") == ("D", "major")
    assert convert.key_of("A minor | C major") == ("A", "minor")
    assert convert.key_of("F# minor") == ("F#", "minor")
    assert convert.key_of("nonsense") is None
    assert convert.key_of("E_ major ionian") == ("D#", "major") and convert.key_of("Eb^ minor") == ("D#", "minor")
    assert convert.key_of("Bb other") is None and convert.key_of("X") is None


def test_gs_keys_global_and_change():
    ks = convert.gs_keys("C minor", None, 120.0)
    assert ks == [{"start": 0, "end": 120.0, "tonic": "C", "mode": "minor"}]
    import datetime
    ks = convert.gs_keys("C minor", ("C major", datetime.time(1, 11)), 120.0)
    assert [(k["start"], k["end"], k["tonic"], k["mode"]) for k in ks] == [(0, 71.0, "C", "minor"), (71.0, 120.0, "C", "major")]
    ks = convert.gs_keys("C major", ("G major", "1:05-1:50"), 120.0)
    assert [(k["start"], k["end"], k["tonic"]) for k in ks] == [(0, 65.0, "C"), (65.0, 110.0, "G"), (110.0, 120.0, "C")]
    assert convert.gs_keys("junk", None, 120.0) is None


def write_midi(path, events, tpb=480):
    import mido
    m = mido.MidiFile(ticks_per_beat=tpb)
    tr = mido.MidiTrack(); m.tracks.append(tr)
    last = 0
    for tick, msg in events:
        msg.time = tick - last; last = tick; tr.append(msg)
    m.save(path)


def test_midi_tempo_meter_and_beats(tmp_path):
    import mido
    p = str(tmp_path / "a.mid")
    # 120 bpm for 2 bars of 4/4 (8 beats = 4 s), then 60 bpm in 3/4
    write_midi(p, [(0, mido.MetaMessage("set_tempo", tempo=mido.bpm2tempo(120))),
                   (0, mido.MetaMessage("time_signature", numerator=4, denominator=4)),
                   (3840, mido.MetaMessage("set_tempo", tempo=mido.bpm2tempo(60))),
                   (3840, mido.MetaMessage("time_signature", numerator=3, denominator=4)),
                   (3840 + 1440 * 2, mido.MetaMessage("end_of_track"))])
    mp = convert.midi_map(p)
    assert mp.seconds(3840) == pytest.approx(4.0) and mp.seconds(3840 + 480) == pytest.approx(5.0)
    tempo, meter, beats, downs = convert.midi_grid(mp, mp.seconds(3840 + 2880))
    assert [(round(x["bpm"]), x["start"]) for x in tempo] == [(120, 0), (60, 4.0)]
    assert meter[0]["beatsPerBar"] == 4 and meter[1]["beatsPerBar"] == 3 and meter[1]["start"] == 4.0
    assert beats[:3] == [0.0, 0.5, 1.0] and downs == [0.0, 2.0, 4.0, 7.0]


def test_midi_tempo_ramp_becomes_one_segment(tmp_path):
    import mido
    p = str(tmp_path / "r.mid")
    ev = [(0, mido.MetaMessage("set_tempo", tempo=mido.bpm2tempo(100))), (0, mido.MetaMessage("time_signature", numerator=4, denominator=4))]
    for i in range(1, 20):
        ev.append((i * 24, mido.MetaMessage("set_tempo", tempo=mido.bpm2tempo(100 + i))))
    ev.append((4800, mido.MetaMessage("end_of_track")))
    mp = convert.midi_map(p if write_midi(p, ev) is None else p)
    tempo, _, _, _ = convert.midi_grid(mp, mp.seconds(4800))
    assert len(tempo) == 2  # one ramp then the held end tempo
    assert tempo[0]["bpm"] == 100 and tempo[0]["bpmEnd"] > 100


def test_midi_onsets(tmp_path):
    import mido
    p = str(tmp_path / "n.mid")
    write_midi(p, [(0, mido.MetaMessage("set_tempo", tempo=mido.bpm2tempo(120))),
                   (0, mido.Message("note_on", note=60, velocity=80)), (240, mido.Message("note_off", note=60)),
                   (480, mido.Message("note_on", note=62, velocity=80)), (960, mido.Message("note_on", note=62, velocity=0))])
    mp = convert.midi_map(p)
    assert convert.midi_onsets(p, mp) == [0.0, 0.5]


def test_stem_role_guess():
    assert convert.msx_role("drums") == "drums" and convert.msx_role("bass3slap") == "bass"
    assert convert.msx_role("mel1") == "synth" and convert.msx_role("strings2") == "other"
    assert convert.aam_role("Drums") == "drums" and convert.aam_role("ElectricBass") == "bass"
    assert convert.aam_role("Cello") == "other"


def test_parse_arff_without_data_line():
    attrs, rows = convert.parse_arff(ARFF_BEATS.replace("@DATA\n", ""))
    assert len(rows) == 5 and attrs[3] == "Chord name"


# ---- core songs built from loose stems (with or without a supplied mix) ------------------------------------------
def make_stems(d, rate=8000, seconds=5):
    os.makedirs(d, exist_ok=True)
    n = int(rate * seconds)
    t = np.arange(n) / rate
    sig = {"kick": np.where((t % 1.0) < 0.1, 0.9 * np.sin(2 * np.pi * 60 * t), 0.0),
           "bass": np.where(t > 1.0, 0.8 * np.sin(2 * np.pi * 110 * t), 0.0),
           "pad": np.where(t > 2.5, 0.5 * np.sin(2 * np.pi * 330 * t), 0.0)}
    paths = {}
    for k, x in sig.items():
        p = os.path.join(d, k + ".wav")
        sf.write(p, x, rate, subtype="PCM_24")
        paths[k] = p
    return paths


def test_build_core_sums_when_there_is_no_mix(tmp_path):
    lab = tmp_path / "lab"
    raw = make_stems(str(tmp_path / "src"))
    groups = {"drums": {"role": "drums", "label": "Drums", "members": ["kick"]},
              "rest": {"role": "other", "label": "Rest", "members": ["bass", "pad"]}}
    r = convert.build_core(str(lab), "rx", "Test", "CC BY 3.0", "tune", raw, mix_path=None, groups=groups)
    d = lab / "songs" / "rx"
    t = json.load(open(d / "truth.json"))
    assert verify.check_song(str(d))[0] == []
    mix, _ = sf.read(d / "mix.wav")
    assert np.max(np.abs(mix)) == pytest.approx(10 ** (-1 / 20), abs=2e-3)
    # stems carry the same scale: their plain sum is the mix
    total = sum(sf.read(d / "stems" / (k + ".wav"))[0] for k in raw)
    assert np.max(np.abs(total - mix)) < 1e-4
    assert any("sum of the stems" in n for n in t["notes"])
    assert t["audio"]["stems"].keys() == {"drums", "rest"} and len(t["audio"]["allStems"]) == 3
    assert t["provenance"]["activity"] == "rule" and "sections" not in t
    assert r["scale"] > 0


def test_build_core_keeps_supplied_mix_and_no_groups_when_few(tmp_path):
    lab = tmp_path / "lab"
    raw = make_stems(str(tmp_path / "src"))
    mixp = tmp_path / "m.wav"
    sf.write(mixp, sum(sf.read(p)[0] for p in raw.values()) * 0.5, 8000, subtype="PCM_24")
    convert.build_core(str(lab), "ry", "Test", "CC BY 3.0", "tune", raw, mix_path=str(mixp), groups=None,
                       roles={"kick": "drums", "bass": "bass", "pad": "other"})
    t = json.load(open(lab / "songs" / "ry" / "truth.json"))
    assert t["audio"]["mix"] == "mix.wav" and set(t["audio"]["stems"]) == {"kick", "bass", "pad"}
    assert t["audio"]["stems"]["bass"]["role"] == "bass"
    assert verify.check_song(str(lab / "songs" / "ry"))[0] == []


def test_cut_excerpt(tmp_path):
    rate = 1000
    x = np.arange(10 * rate) / (10 * rate)
    p = tmp_path / "a.wav"
    sf.write(p, x, rate, subtype="FLOAT")
    out = tmp_path / "cut.wav"
    labio.cut_excerpt(str(p), str(out), 2.0, 3.0)
    y, r = sf.read(out)
    assert r == rate and len(y) == 3000 and y[0] == pytest.approx(0.2, abs=1e-6)


def test_stem_names_from_files():
    assert convert.lrf_key("vasas-lrf-dm1-processed-full.wav") == "dm1_processed"
    assert convert.lrf_key("vasas-lrf-iSEM-bass-full.wav") == "isem_bass"
    assert convert.spheres_key("Violin_1_2.flac") == "violin_1_2"


# ---- JazzSAMBA ------------------------------------------------------------------------------------------------
JZ_SONG = {"title": "Take Five", "key_signature": "Eb minor", "time_signature_numerator": "5",
           "time_signature_denominator": "4"}
JZ_BARS = "bar,measure,start_time,end_time\n0,0,0.0,1.8\n1,1,1.8,3.6\n2,2,3.6,5.4\n3,1,5.4,7.2\n4,2,7.2,9.0\n"
JZ_CHORDS = ("chord,start_bar,start_fraction,end_bar,end_fraction,start_time,end_time,is_no_chord,root\n"
             "Eb-,1,0.0,1,0.6,1.8,2.88,False,Eb\nBb-7,1,0.6,2,0.0,2.88,3.6,False,Bb\nN.C.,2,0.0,3,0.0,3.6,5.4,True,NA\n")
JZ_SECTIONS = ("section_index,section,start_bar,start_fraction,end_bar,end_fraction,start_time,end_time,top_level_section,"
               "bottom_level_section,is_intro,is_outro,is_head,is_head_in,is_head_out,is_solo,soloist\n"
               "0,intro,1,0,3,0,1.8,5.4,intro,NA,True,False,False,False,False,False,NA\n"
               "1,head-in/A,3,0,5,0,5.4,9.0,head-in,A,False,False,True,True,False,False,NA\n")
JZ_SOLOS = ("solo_index,section,musician_id,instrument,start_bar,start_fraction,end_bar,end_fraction,start_time,end_time\n"
            "1,solos-trumpet,3,trumpet,3,0,5,0,5.4,9.0\n")


def test_jazz_fields():
    t = convert.jazz_fields(JZ_SONG, JZ_BARS, JZ_CHORDS, JZ_SECTIONS, JZ_SOLOS, duration=9.5)
    assert t["downbeats"] == [1.8, 3.6, 5.4, 7.2]
    assert t["beats"][:6] == [1.8, 2.16, 2.52, 2.88, 3.24, 3.6] and len(t["beats"]) == 20
    assert t["meter"] == [{"start": 1.8, "beatsPerBar": 5, "beatUnit": 4}]
    assert t["tempo"][0]["bpm"] == pytest.approx(166.667, abs=0.01) and len(t["tempo"]) == 1
    assert t["keys"] == [{"start": 0, "end": 9.5, "tonic": "D#", "mode": "minor"}]
    assert [c["label"] for c in t["chords"]] == ["Eb-", "Bb-7", "N"]
    assert [s["label"] for s in t["sections"]] == ["intro", "head-in/a"]
    assert [s["group"] for s in t["sections"]] == ["intro", "A"] and t["sections"][1]["occurrence"] == 0
    assert t["soloists"] == [{"start": 5.4, "end": 9.0, "instrument": "trumpet"}]


def test_jazz_tempo_segments_split_on_change():
    bars = "bar,measure,start_time,end_time\n1,1,0,2\n2,2,2,4\n3,3,4,5\n4,4,5,6\n"   # 4/4: 120 bpm then 240 bpm
    t = convert.jazz_fields(dict(JZ_SONG, time_signature_numerator="4"), bars, "chord\n", JZ_SECTIONS.split("\n")[0] + "\n",
                            "solo_index\n", duration=6)
    assert [(x["start"], x["end"], round(x["bpm"])) for x in t["tempo"]] == [(0, 4, 120), (4, 6, 240)]
