"""Tests for score.py. Written first. Run: PY=<lab venv python>; $PY -m pytest tools/music_lab/score

Everything here is made-up data: a 60 s song at 120 BPM, and estimates made by changing it."""
import copy
import json
import os
import sys

import pytest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import score  # noqa: E402


def make_truth(**over):
    beats = [round(0.5 + 0.5 * i, 4) for i in range(119)]          # 0.5 .. 59.5
    t = {
        "format": "avgen-music-lab-truth", "version": 1, "id": "t1", "title": "t", "origin": "generated",
        "use": "tune", "licence": "ours", "durationSeconds": 60.0,
        "audio": {"mix": "mix.wav", "stems": {"kick": {"file": "kick.wav", "role": "drums"}}},
        "tempo": [{"start": 0.5, "end": 59.5, "bpm": 120.0, "bpmEnd": 120.0}],
        "meter": [{"start": 0, "beatsPerBar": 4, "beatUnit": 4}],
        "beats": beats, "downbeats": beats[::4],
        "sections": [
            {"start": 0, "end": 15, "label": "intro", "group": "A", "occurrence": 0},
            {"start": 15, "end": 30, "label": "verse", "group": "B", "occurrence": 0},
            {"start": 30, "end": 45, "label": "intro", "group": "A", "occurrence": 1},
            {"start": 45, "end": 60, "label": "outro", "group": "C", "occurrence": 0}],
        "keys": [{"start": 0, "end": 60, "tonic": "A", "mode": "minor"}],
        "chords": [{"start": 0, "end": 30, "label": "A:min"}, {"start": 30, "end": 60, "label": "C:maj"}],
        "events": [{"type": "drop", "start": 20.0, "end": 24.0, "stems": ["kick"], "ambiguous": False},
                   {"type": "build", "start": 40.0, "end": 44.0, "stems": [], "ambiguous": True}],
        "activity": {"kick": [[0.0, 20.0], [30.0, 50.0]]},
        "onsets": {"kick": [1.0, 2.0, 3.0, 4.0, 30.5]},
        "relations": [{"a": "kick", "b": "bass", "type": "together", "lagMs": 20, "start": 0, "end": 60},
                      {"a": "kick", "b": "pad", "type": "unrelated", "lagMs": 0, "start": 0, "end": 60}],
        "provenance": {k: "generated" for k in
                       ("tempo", "meter", "beats", "downbeats", "sections", "keys", "chords", "events",
                        "activity", "onsets", "relations")},
    }
    t.update(over)
    return t


def perfect_estimate(truth, **over):
    e = {"format": "avgen-music-lab-estimate", "version": 1, "id": truth["id"], "method": "m", "input": "mix"}
    for k in ("tempo", "meter", "beats", "downbeats", "keys", "chords", "events", "activity", "onsets", "relations"):
        if k in truth:
            e[k] = copy.deepcopy(truth[k])
    if "sections" in truth:
        e["sections"] = [dict(s, group=str(i)) for s, i in
                         zip(truth["sections"], [{"A": 0, "B": 1, "C": 2}[s["group"]] for s in truth["sections"]])]
    e.update(over)
    return e


def sc(truth, est, **kw):
    return score.score_song(truth, est, **kw)


M = lambda r: r["measures"]  # noqa: E731


def test_perfect_estimate_scores_one_on_every_measure():
    t = make_truth()
    r = sc(t, perfect_estimate(t))
    m = M(r)
    expect = ["beatF", "cmlt", "amlt", "downbeatF", "boundaryF05", "boundaryF3", "groupingF", "keyExact",
              "keyWeighted", "chordRoot", "chordMajmin", "eventPrecision", "eventRecall", "activityOverlap",
              "activityF1", "onsetF", "relationRecall", "relationDecoyClear"]
    for k in expect:
        assert k in m, k
    for k, v in m.items():
        assert v == pytest.approx(1.0), (k, v)
    assert r["tempo"]["class"] == "right"
    assert r["notGiven"] == {}


def test_shuffled_and_shifted_beats_score_low():
    import random
    t = make_truth()
    rng = random.Random(3)
    shuffled = sorted(rng.uniform(0.5, 59.5) for _ in t["beats"])
    r = sc(t, perfect_estimate(t, beats=shuffled))
    assert M(r)["beatF"] < 0.4
    assert M(r)["cmlt"] < 0.2
    off = [b + 0.25 for b in t["beats"]]                       # half a beat late: every beat misses at 70 ms
    r = sc(t, perfect_estimate(t, beats=off))
    assert M(r)["beatF"] < 0.05
    # downbeats one beat late: right beats, wrong bar line
    r = sc(t, perfect_estimate(t, downbeats=[d + 0.5 for d in t["downbeats"]]))
    assert M(r)["downbeatF"] < 0.05 and M(r)["beatF"] == pytest.approx(1.0)


def test_sections_shifted_and_grouping_by_partition_not_name():
    t = make_truth()
    secs = [dict(s) for s in perfect_estimate(t)["sections"]]
    for s in secs:                                              # every boundary 2 s late: misses 0.5 s, hits 3 s
        s["start"] += 2.0
        s["end"] = min(s["end"] + 2.0, 60.0)
    secs[0]["start"] = 0.0
    r = sc(t, perfect_estimate(t, sections=secs))
    assert M(r)["boundaryF05"] < 0.1 and M(r)["boundaryF3"] > 0.9
    # names differ from truth's, partition is the same: still perfect. Wrong partition: lower.
    names = [dict(s, group=g) for s, g in zip(perfect_estimate(t)["sections"], ["x", "y", "x", "z"])]
    assert M(sc(t, perfect_estimate(t, sections=names)))["groupingF"] == pytest.approx(1.0)
    wrong = [dict(s, group=g) for s, g in zip(perfect_estimate(t)["sections"], ["x", "x", "y", "y"])]
    assert M(sc(t, perfect_estimate(t, sections=wrong)))["groupingF"] < 0.7


def test_half_and_double_tempo_are_named():
    t = make_truth()
    def tempo(bpm):
        return [{"start": 0.5, "end": 59.5, "bpm": bpm, "bpmEnd": bpm}]
    assert sc(t, perfect_estimate(t, tempo=tempo(60.0)))["tempo"]["class"] == "half"
    assert sc(t, perfect_estimate(t, tempo=tempo(240.0)))["tempo"]["class"] == "double"
    assert sc(t, perfect_estimate(t, tempo=tempo(124.0)))["tempo"]["class"] == "right"      # 3.3 % off
    assert sc(t, perfect_estimate(t, tempo=tempo(126.5)))["tempo"]["class"] == "wrong"      # 5.4 % off
    assert sc(t, perfect_estimate(t, tempo=tempo(90.0)))["tempo"]["class"] == "wrong"


def test_empty_list_versus_missing_field():
    t = make_truth()
    # empty list is a claim of none: scored, and wrong here
    r = sc(t, perfect_estimate(t, beats=[]))
    assert M(r)["beatF"] == 0.0 and "beats" not in r["notGiven"]
    # missing with a reason: reported as not given, never as zero
    e = perfect_estimate(t)
    del e["beats"]
    e["unavailable"] = [{"what": "beats", "reason": "no audio"}]
    r = sc(t, e)
    assert "beatF" not in M(r) and r["notGiven"]["beats"] == "no audio"
    # missing without a reason: still not zero, and it says so
    e = perfect_estimate(t)
    del e["keys"]
    r = sc(t, e)
    assert "keyExact" not in M(r) and "no reason" in r["notGiven"]["keys"]
    # the alias "key" in unavailable names the keys field
    e = perfect_estimate(t)
    del e["keys"]
    e["unavailable"] = [{"what": "key", "reason": "not detected today"}]
    assert sc(t, e)["notGiven"]["keys"] == "not detected today"
    # a field the truth does not have is not scored at all
    t2 = make_truth()
    del t2["keys"]
    r = sc(t2, perfect_estimate(make_truth()))
    assert "keyExact" not in M(r) and "keys" not in r["notGiven"]


def test_ambiguous_events_count_neither_way():
    t = make_truth()
    bar = 2.0
    # drop found, ambiguous build not reported: recall counts only the unambiguous drop
    e = perfect_estimate(t, events=[t["events"][0]])
    r = sc(t, e)
    assert M(r)["eventRecall"] == 1.0 and M(r)["eventPrecision"] == 1.0
    # the method reports the ambiguous build: neither a hit nor a false alarm
    r = sc(t, perfect_estimate(t))
    assert M(r)["eventPrecision"] == 1.0
    # a drop a bar and a bit late (3 s) misses; 1.5 s late (within one bar) hits
    late = [dict(t["events"][0], start=21.5), t["events"][1]]
    assert M(sc(t, perfect_estimate(t, events=late)))["eventRecall"] == 1.0
    far = [dict(t["events"][0], start=23.0), t["events"][1]]
    r = sc(t, perfect_estimate(t, events=far))
    assert M(r)["eventRecall"] == 0.0 and M(r)["eventPrecision"] == 0.0
    # a false alarm lowers precision, and is counted
    extra = [t["events"][0], dict(t["events"][0], type="drop", start=50.0)]
    r = sc(t, perfect_estimate(t, events=extra))
    assert M(r)["eventPrecision"] == 0.5 and r["events"]["falseAlarms"] == 1
    # wrong type does not match
    r = sc(t, perfect_estimate(t, events=[dict(t["events"][0], type="break")]))
    assert M(r)["eventRecall"] == 0.0
    assert bar > 0


def test_beatless_song():
    t = make_truth(tempo=[], beats=[], downbeats=[], meter=[])
    # claims beats on a beatless song: penalised
    claims = perfect_estimate(make_truth())
    r = sc(t, claims)
    assert M(r)["beatF"] == 0.0 and M(r)["downbeatF"] == 0.0
    assert r["tempo"]["class"] == "claimed"
    # says no tempo: right
    says_none = perfect_estimate(t, tempo=[], beats=[], downbeats=[])
    r = sc(t, says_none)
    assert M(r)["beatF"] == 1.0 and M(r)["downbeatF"] == 1.0 and r["tempo"]["class"] == "right"
    # and a song with a tempo, where the method says none, missed it
    r = sc(make_truth(), perfect_estimate(make_truth(), tempo=[]))
    assert r["tempo"]["class"] == "missed"


def test_beats_before_five_seconds_are_not_trimmed():
    t = make_truth(beats=[0.5, 1.0, 1.5, 2.0, 2.5, 3.0], downbeats=[0.5, 2.5], tempo=[], sections=[])
    del t["sections"]
    r = sc(t, perfect_estimate(t))
    assert M(r)["beatF"] == 1.0 and M(r)["cmlt"] == 1.0
    assert r["trimming"]["beats"] == "none"


def test_onsets_use_fifty_milliseconds_and_mix_is_scored_against_all_stems():
    t = make_truth()
    near = {"kick": [x + 0.04 for x in t["onsets"]["kick"]]}
    assert M(sc(t, perfect_estimate(t, onsets=near)))["onsetF"] == 1.0
    far = {"kick": [x + 0.07 for x in t["onsets"]["kick"]]}
    assert M(sc(t, perfect_estimate(t, onsets=far)))["onsetF"] == 0.0
    mix = {"mix": sorted(t["onsets"]["kick"])}
    assert M(sc(t, perfect_estimate(t, onsets=mix)))["onsetF"] == 1.0


def test_relations_and_the_decoy():
    t = make_truth()
    found = [t["relations"][0]]
    r = sc(t, perfect_estimate(t, relations=found))
    assert M(r)["relationRecall"] == 1.0 and M(r)["relationDecoyClear"] == 1.0
    assert r["relations"]["lagErrorMs"] == [0.0]
    decoy = found + [dict(t["relations"][0], b="pad")]
    assert M(sc(t, perfect_estimate(t, relations=decoy)))["relationDecoyClear"] == 0.0
    assert M(sc(t, perfect_estimate(t, relations=[])))["relationRecall"] == 0.0


def test_activity_overlap_and_frame_f1():
    t = make_truth()
    half = {"kick": [[0.0, 20.0]]}
    r = sc(t, perfect_estimate(t, activity=half))
    assert M(r)["activityOverlap"] == pytest.approx(20 / 40, abs=0.01)
    assert 0.6 < M(r)["activityF1"] < 0.7


def test_key_exact_and_weighted():
    t = make_truth()
    fifth = [{"start": 0, "end": 60, "tonic": "E", "mode": "minor"}]
    r = sc(t, perfect_estimate(t, keys=fifth))
    assert M(r)["keyExact"] == 0.0 and M(r)["keyWeighted"] == pytest.approx(0.5)
    rel = [{"start": 0, "end": 60, "tonic": "C", "mode": "major"}]
    assert M(sc(t, perfect_estimate(t, keys=rel)))["keyWeighted"] == pytest.approx(0.3)


def test_confidence_bands():
    t = make_truth()
    e = perfect_estimate(t, beatsConfidence=0.9)
    e["sections"] = [dict(s, confidence=c) for s, c in zip(e["sections"], [0.9, 0.9, 0.1, 0.1])]
    e["sections"][2]["start"] += 5.0                              # one section start is wrong, at low confidence
    e["sections"][1]["end"] = e["sections"][2]["start"]
    r = sc(t, e)
    bands = {(c["kind"], c["band"]): c for c in r["confidence"]}
    assert bands[("beats", "high")]["right"] == 1 and bands[("beats", "high")]["n"] == 1
    assert bands[("sections", "low")]["n"] >= 1
    assert bands[("sections", "low")]["right"] < bands[("sections", "low")]["n"]
    assert bands[("sections", "high")]["right"] == bands[("sections", "high")]["n"]


# --- the run: files, splits, holdout, crashes -----------------------------------------------------------

def write_song(root, truth):
    d = root / truth["id"]
    d.mkdir(parents=True)
    (d / "truth.json").write_text(json.dumps(truth))


def write_est(root, method, est):
    d = root / method
    d.mkdir(parents=True, exist_ok=True)
    (d / (est["id"] + ".json")).write_text(json.dumps(est))


def test_holdout_is_refused_unless_opened(tmp_path):
    songs, ests = tmp_path / "songs", tmp_path / "est"
    a, b = make_truth(id="a1"), make_truth(id="r3-x", use="holdout")
    for t in (a, b):
        write_song(songs, t)
        write_est(ests, "m", perfect_estimate(t))
    rep = score.run([songs], ests, "m")
    assert [x["id"] for x in rep["refused"]] == ["r3-x"]
    assert "r3-x" not in [s["id"] for s in rep["songs"]]
    assert all(w["id"] != "r3-x" for g in rep["groups"] for ws in g["worst"].values() for w in ws)
    rep = score.run([songs], ests, "m", open_holdout=True)
    assert rep["refused"] == [] and "r3-x" in [s["id"] for s in rep["songs"]]


def test_one_crash_does_not_hide_the_others(tmp_path):
    songs, ests = tmp_path / "songs", tmp_path / "est"
    good, bad, broken = make_truth(id="g1"), make_truth(id="b1"), make_truth(id="c1")
    for t in (good, bad, broken):
        write_song(songs, t)
        write_est(ests, "m", perfect_estimate(t))
    (songs / "c1" / "truth.json").write_text("{not json")
    e = perfect_estimate(bad)
    e["beats"] = "garbage"                                        # a field of the wrong shape
    write_est(ests, "m", e)
    rep = score.run([songs], ests, "m")
    ids = {s["id"]: s for s in rep["songs"]}
    assert ids["g1"]["measures"]["beatF"] == 1.0
    assert {x["id"] for x in rep["errors"]} >= {"c1"}
    assert "b1" in ids or "b1" in {x["id"] for x in rep["errors"]}


def test_missing_estimate_file_is_not_given_not_zero(tmp_path):
    songs, ests = tmp_path / "songs", tmp_path / "est"
    t = make_truth(id="n1")
    write_song(songs, t)
    (ests / "m").mkdir(parents=True)
    rep = score.run([songs], ests, "m")
    s = rep["songs"][0]
    assert s["measures"] == {} and "no estimate" in s["notGiven"]["beats"]


def test_results_are_split_by_set_use_and_provenance(tmp_path):
    songs, ests = tmp_path / "songs", tmp_path / "est"
    ts = [make_truth(id="g1-a"), make_truth(id="aam-1", use="tune", origin="real"),
          make_truth(id="jazz-1", use="score", origin="real"),
          make_truth(id="r9-z", use="tune", origin="real",
                     provenance={"beats": "read", "downbeats": "read", "tempo": "read", "sections": "published"})]
    for t in ts:
        write_song(songs, t)
        write_est(ests, "m", perfect_estimate(t))
    rep = score.run([songs], ests, "m")
    keys = {(g["set"], g["use"], g["provenance"]) for g in rep["groups"]}
    assert ("generated", "tune", "generated") in keys
    assert ("aam", "tune", "generated") in keys or any(k[0] == "aam" for k in keys)
    assert any(k[0] == "jazz" and k[1] == "score" for k in keys)
    assert any(k[2] == "read" for k in keys)
    # no group mixes read with the rest, and nothing is averaged over everything
    for g in rep["groups"]:
        assert g["provenance"] in ("generated", "published", "rule", "read", "heard", "unknown")
    assert not any(g["set"] == "all" for g in rep["groups"])
    read = [g for g in rep["groups"] if g["provenance"] == "read"]
    assert read and "beatF" in read[0]["measures"] and "boundaryF05" not in read[0]["measures"]


def test_worst_three_have_reasons(tmp_path):
    songs, ests = tmp_path / "songs", tmp_path / "est"
    for i in range(5):
        t = make_truth(id="g%d-x" % i)
        write_song(songs, t)
        e = perfect_estimate(t)
        if i >= 2:
            e["beats"] = [b + 0.25 for b in t["beats"]]
        write_est(ests, "m", e)
    rep = score.run([songs], ests, "m")
    g = rep["groups"][0]
    w = g["worst"]["beatF"]
    assert len(w) == 3 and all(x["reason"] for x in w)
    assert "off-beat" in w[0]["reason"] or "half a beat" in w[0]["reason"]


def test_compare_flags_different_inputs(tmp_path):
    songs, ests = tmp_path / "songs", tmp_path / "est"
    t = make_truth(id="g1-x")
    write_song(songs, t)
    write_est(ests, "m", perfect_estimate(t))
    write_est(ests, "o", perfect_estimate(t, method="o", input="stem:kick", beats=[b + 0.25 for b in t["beats"]]))
    rep = score.run([songs], ests, "m", compare="o")
    c = rep["compare"]
    assert c["inputsDiffer"] is True and "not comparable" in c["note"]
    write_est(ests, "o", perfect_estimate(t, method="o", beats=[b + 0.25 for b in t["beats"]]))
    rep = score.run([songs], ests, "m", compare="o")
    assert rep["compare"]["inputsDiffer"] is False
    assert rep["compare"]["groups"][0]["delta"]["beatF"] > 0.9


def test_cost_and_unavailable_are_carried(tmp_path):
    songs, ests = tmp_path / "songs", tmp_path / "est"
    t = make_truth(id="g1-x")
    write_song(songs, t)
    e = perfect_estimate(t, cost={"seconds": 2.0, "peakMemoryMb": 300, "cached": False})
    del e["chords"]
    e["unavailable"] = [{"what": "chords", "reason": "not given today"}]
    write_est(ests, "m", e)
    rep = score.run([songs], ests, "m")
    g = rep["groups"][0]
    assert g["cost"]["secondsMedian"] == 2.0 and g["cost"]["peakMemoryMbMedian"] == 300
    assert g["notGiven"]["chords"]["n"] == 1 and g["notGiven"]["chords"]["reasons"] == ["not given today"]
    assert "chordRoot" not in g["measures"]


def test_grouping_when_truth_sections_do_not_start_at_zero():
    t = make_truth()
    t["sections"] = [dict(s, start=s["start"] + 1.5) for s in t["sections"]]
    t["sections"][-1]["end"] = 60.0
    r = sc(t, perfect_estimate(t))
    assert r["errors"] == [] and M(r)["groupingF"] == pytest.approx(1.0)


def test_tempo_only_song_still_gets_a_group_and_tempo_confidence_is_per_segment(tmp_path):
    songs, ests = tmp_path / "songs", tmp_path / "est"
    t = {"format": "avgen-music-lab-truth", "version": 1, "id": "r1-x", "origin": "real", "use": "tune",
         "durationSeconds": 60.0, "tempo": [{"start": 0, "end": 60, "bpm": 140.0, "bpmEnd": 140.0}],
         "provenance": {"tempo": "published"}}
    write_song(songs, t)
    write_est(ests, "m", {"id": "r1-x", "method": "m", "input": "mix", "tempo": [
        {"start": 0, "end": 30, "bpm": 140.0, "confidence": 0.9}, {"start": 30, "end": 60, "bpm": 70.0, "confidence": 0.9}]})
    rep = score.run([songs], ests, "m")
    g = rep["groups"][0]
    assert g["set"] == "core-real" and g["tempo"]["right"] == 1 and g["provenance"] == "published"
    assert {(c["band"], c["n"], c["right"]) for c in g["confidence"]} == {("high", 2, 1)}


# --- package G: structural events, entrances and exits by stem, section keys, steady beat ------------------------------

def test_structural_events_are_scored_apart_from_entrances_and_exits():
    t = make_truth()
    t["events"] = [{"type": "drop", "start": 24.0, "end": 24.0, "ambiguous": False},
                   {"type": "entrance", "start": 8.0, "end": 8.0, "stems": ["kick"], "ambiguous": False}]
    est = perfect_estimate(t, events=[{"type": "drop", "start": 24.0, "end": 24.0, "stems": []},
                                      {"type": "entrance", "start": 60.0, "end": 60.0, "stems": ["hats"]}])
    m = M(sc(t, est))
    assert m["structEventRecall"] == 1.0 and m["structEventPrecision"] == 1.0
    assert m["eventPrecision"] == 0.5 and m["eventRecall"] == 0.5     # the stem-blind measure still counts them all


def test_entrance_and_exit_edges_are_scored_stem_by_stem_within_a_second():
    t = make_truth()
    t["durationSeconds"] = 100.0
    t["activity"] = {"kick": [[0.0, 40.0], [60.0, 100.0]], "hats": [[10.0, 90.0]]}
    ev = lambda typ, stem, at: {"type": typ, "start": at, "end": at, "stems": [stem]}
    est = perfect_estimate(t, events=[ev("exit", "kick", 40.4), ev("entrance", "kick", 59.5), ev("entrance", "hats", 10.2),
                                      ev("exit", "hats", 80.0)])
    est["stemsHeard"] = True
    r = sc(t, est)
    m = M(r)
    # truth edges: kick exit 40, kick entrance 60, hats entrance 10, hats exit 90 (the song's own 0 and 100 are not edges)
    assert r["edges"]["edgeTruth"] == 4 and r["edges"]["edgeEstimated"] == 4 and r["edges"]["edgeHits"] == 3
    assert abs(m["edgeF1"] - 0.75) < 1e-9
    # a method that did not hear the stems is not scored on edges
    est2 = perfect_estimate(t, events=[])
    assert "edgeF1" not in M(sc(t, est2))


def test_section_keys_are_scored_against_the_truth_key_at_the_middle():
    t = make_truth()
    t["keys"] = [{"start": 0.0, "end": 50.0, "tonic": "C", "mode": "major"}, {"start": 50.0, "end": 100.0, "tonic": "A", "mode": "minor"}]
    est = perfect_estimate(t, keys=[{"start": 0.0, "end": 100.0, "tonic": "C", "mode": "major"}])
    est["sectionKeys"] = [{"start": 0.0, "end": 50.0, "tonic": "C", "mode": "major"},
                          {"start": 50.0, "end": 100.0, "tonic": "C", "mode": "major"}]   # relative major: 0.3
    m = M(sc(t, est))
    assert abs(m["sectionKeyWeighted"] - 0.65) < 1e-9


def test_steady_beat_is_right_when_it_agrees_with_whether_the_truth_has_a_tempo():
    t = make_truth()
    est = perfect_estimate(t)
    est["steadyBeat"] = {"steady": True, "confidence": 0.9}
    assert M(sc(t, est))["steadyBeatRight"] == 1.0
    est["steadyBeat"] = {"steady": False, "confidence": 0.9}
    r = sc(t, est)
    assert M(r)["steadyBeatRight"] == 0.0
    assert any(c["kind"] == "steadyBeat" and c["right"] == 0 for c in r["confidence"])
    t2 = make_truth()
    t2["tempo"] = []
    est2 = perfect_estimate(t2)
    est2["steadyBeat"] = {"steady": False, "confidence": 0.8}
    assert M(sc(t2, est2))["steadyBeatRight"] == 1.0


def test_confidence_counts_an_answer_at_the_number_it_was_given():
    import confidence
    truth = {"beats": [0.5 * i for i in range(40)], "tempo": [{"start": 0, "end": 20, "bpm": 120}],
             "keys": [{"start": 0, "end": 20, "tonic": "Db", "mode": "minor"}]}
    engine = {"beats": [1.0 * i for i in range(20)], "beatsConfidence": 0.9,  # half speed: not right
              "tempo": [{"start": 0, "end": 20, "bpm": 60, "confidence": 0.9}],
              "keys": [{"start": 0, "end": 20, "tonic": "C#", "mode": "minor", "confidence": 0.7}]}
    apple = {"keys": [{"start": 0, "end": 20, "tonic": "E", "mode": "major"}]}
    got = {k: (c, ok) for k, c, ok in confidence.items("jazz-x", truth, engine, None, apple)}
    assert got == {"engine beats": (0.9, False), "engine tempo": (0.9, False), "engine key": (0.7, True),
                   "apple key": (0.0, False)}
    assert confidence.set_of("g3-seven-eight") == "generated" and confidence.set_of("gs-12") == "gs"
    assert confidence.set_of("r8-x") == "core-real" and confidence.set_of("r10-x") == "late"
