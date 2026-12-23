"""Tests for the E4 scoring pieces. Run: <lab venv-models python> -m pytest tools/music_lab/providers/models"""
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import score_basic_pitch as sb  # noqa: E402
import common  # noqa: E402

REF = [[i * 0.5, i * 0.5 + 0.4, 60 + i] for i in range(16)]                 # a rising line over 8 s


def est(notes):
    return [[s, e, p, 0.5] for s, e, p in notes]


def test_perfect():
    r = sb.score_stem(REF, est(REF), 8.0)
    assert r["noteF"] == r["pitchClassF"] == r["onsetF"] == 1.0
    assert r["rangeWithin2"] and r["direction"]["agree"] == r["direction"]["windows"] == 1


def test_octave_error_costs_pitch_but_not_class():
    up = [[s, e, p + 12] for s, e, p in REF]
    r = sb.score_stem(REF, est(up), 8.0)
    assert r["noteF"] == 0.0 and r["pitchClassF"] == 1.0 and r["onsetF"] == 1.0
    assert r["lowErr"] == 12 and not r["rangeWithin2"]
    assert r["direction"]["agree"] == 1                     # the line still rises


def test_onset_window_is_50ms():
    late = [[s + 0.04, e, p] for s, e, p in REF]
    assert sb.score_stem(REF, est(late), 8.0)["noteF"] == 1.0
    late = [[s + 0.06, e, p] for s, e, p in REF]
    assert sb.score_stem(REF, est(late), 8.0)["noteF"] == 0.0


def test_pitch_class_does_not_forgive_a_semitone():
    off = [[s, e, p + 1] for s, e, p in REF]
    assert sb.score_stem(REF, est(off), 8.0)["pitchClassF"] == 0.0


def test_falling_estimate_is_opposite_and_empty_is_silent():
    fall = [[s, e, 80 - i] for i, (s, e, p) in enumerate(REF)]
    assert sb.score_stem(REF, est(fall), 8.0)["direction"]["opposite"] == 1
    r = sb.score_stem(REF, [], 8.0)
    assert r["noteF"] == 0.0 and r["direction"]["silent"] == 1


def test_no_reference_notes_is_not_scored():
    assert sb.score_stem([], est(REF), 8.0)["noteF"] is None


def test_trial_selection_refuses_holdout_and_r3(tmp_path):
    import json
    for name, use in (("aam-1", "tune"), ("r3-lithium", "holdout"), ("r1-x", "score"), ("jazz-00-alt", "score"),
                      ("jazz-01", "score"), ("g1-house", "tune"), ("r9-x", "score")):
        (tmp_path / name).mkdir()
        (tmp_path / name / "truth.json").write_text(json.dumps({"id": name, "use": use}))
    got = [i for i, _, _ in common.select_songs([str(tmp_path)])]
    assert got == ["aam-1", "g1-house", "jazz-01", "r1-x"]


def test_tempo_from_beats():
    b = [i * 0.5 for i in range(10)]
    assert common.tempo_from_beats(b, 5)[0]["bpm"] == 120.0
    assert common.tempo_from_beats([0.0, 1.0], 5) == []
