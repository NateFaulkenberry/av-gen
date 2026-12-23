"""Tests for decide.py. Run: <lab venv python> -m pytest tools/music_lab/providers/test_decide.py

All data is made up: 60 s songs at 120 BPM in four sets, and estimates made by damaging the truth."""
import copy
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(HERE, "..", "score"))
import decide  # noqa: E402
import test_score as ts  # noqa: E402

SETS = ("aam", "cand", "jazz", "msx")


def songs(n=10, sets=SETS):
    out = {}
    for st in sets:
        for i in range(n):
            t = ts.make_truth(id="%s-%02d" % (st, i), origin="real", use="score")
            out[t["id"]] = t
    return out


def est_of(truth, beats=None, downbeats=None, tempo=True):
    e = {"format": "avgen-music-lab-estimate", "version": 1, "id": truth["id"], "method": "m", "input": "mix"}
    e["beats"] = copy.deepcopy(truth["beats"]) if beats is None else beats
    e["downbeats"] = copy.deepcopy(truth["downbeats"]) if downbeats is None else downbeats
    if tempo:
        e["tempo"] = copy.deepcopy(truth["tempo"])
    return e


def half(truth):
    return truth["beats"][::2]


def run(truths, fa, fb, deciding=True):
    ea = {i: fa(t) for i, t in truths.items()}
    eb = {i: fb(t) for i, t in truths.items()}
    return decide.decide(truths, ea, eb, deciding, "A", "B")


def verdict(rep, cap, variant=None):
    e = rep["capabilities"][cap]
    return e["variants"][variant or e["decidingVariant"]]


def test_clear_win():
    T = songs()
    rep = run(T, lambda t: est_of(t, beats=half(t)), lambda t: est_of(t))
    v = verdict(rep, "beats")
    assert v["clearly"] and v["failing"] is None
    assert v["meanGain"] > 0.3 and v["lo"] > 0.3
    assert v["sets"]["aam"]["n"] == 10


def test_equal_methods_not_better():
    T = songs()
    v = verdict(run(T, est_of, est_of), "beats")
    assert not v["clearly"] and "least gain" in v["failing"]
    assert v["meanGain"] == 0


def test_large_but_unreliable_gain():
    # three songs of forty gain a full 1.0, the rest are equal: the mean (0.075) clears 0.05 but the interval touches zero
    T = songs()
    lucky = set(list(T)[:3])
    rep = run(T, lambda t: est_of(t, beats=[] if t["id"] in lucky else t["beats"]), est_of)
    v = verdict(rep, "beats")
    assert v["meanGain"] >= 0.05
    assert v["lo"] <= 0
    assert not v["clearly"]
    assert "interval" in v["failing"] and "least gain" not in v["failing"]


def test_one_set_loses():
    T = songs()
    # B is perfect on three sets and shifts every other beat on cand: the pooled gain is large, one set loses 0.33
    ea = {i: est_of(t, beats=half(t) if not i.startswith("cand") else None) for i, t in T.items()}
    eb = {i: est_of(t, beats=half(t) if i.startswith("cand") else None) for i, t in T.items()}
    rep = decide.decide(T, ea, eb, True, "A", "B")
    v = verdict(rep, "beats")
    assert v["meanGain"] > 0.05 and v["lo"] > 0
    assert not v["clearly"]
    assert "set cand loses" in v["failing"]
    assert v["worstSet"]["set"] == "cand"


def test_small_set_loss_is_not_judged():
    T = songs(10)
    T.update(songs(5, ("jazz2",)))          # a set of five songs: too small to veto
    ea = {i: est_of(t) if i.startswith("jazz2") else est_of(t, beats=half(t)) for i, t in T.items()}
    eb = {i: est_of(t, beats=half(t)) if i.startswith("jazz2") else est_of(t) for i, t in T.items()}
    rep = decide.decide(T, ea, eb, False, "A", "B")
    assert verdict(rep, "beats")["sets"]["jazz2"]["gain"] < -0.3
    assert verdict(rep, "beats")["worstSet"]["set"] != "jazz2"


def test_constant_offset_shifted_vs_plain():
    T = songs()
    late = lambda t: est_of(t, beats=[b + 0.15 for b in t["beats"]], downbeats=[b + 0.15 for b in t["downbeats"]])  # noqa: E731
    rep = run(T, late, est_of)               # A is 150 ms late, B is exact
    plain, shifted = verdict(rep, "beats", "plain"), verdict(rep, "beats", "shifted")
    assert plain["meanGain"] > 0.9 and plain["clearly"]
    assert abs(shifted["meanGain"]) < 1e-9 and not shifted["clearly"]
    assert rep["capabilities"]["beats"]["decidingVariant"] == "shifted"
    assert verdict(rep, "bar lines", "shifted")["meanGain"] == 0
    assert "shifted" not in rep["capabilities"]["tempo"]["variants"]


def test_shift_limit():
    t = ts.make_truth()
    assert abs(decide.beat_shift(t["beats"], [b + 0.12 for b in t["beats"]]) - 0.12) < 1e-9
    assert decide.beat_shift(t["beats"], [b + 0.24 for b in t["beats"]]) == 0.0   # over 200 ms: not a constant offset
    assert decide.beat_shift([], [1.0]) == 0.0


def test_no_answer_counts_zero():
    T = songs()
    ea = {i: est_of(t) for i, t in T.items()}
    eb = {i: est_of(t) for i, t in T.items() if not i.startswith("msx")}   # B has nothing for msx
    rep = decide.decide(T, ea, eb, True, "A", "B")
    v = verdict(rep, "beats")
    assert v["sets"]["msx"]["meanB"] == 0 and v["sets"]["msx"]["gain"] < -0.9
    assert not v["clearly"] and "set msx loses" in v["failing"]


def test_missing_field_counts_zero_when_truth_has_it():
    T = songs()
    T["jazz-00"].pop("keys")                    # a song whose truth has no key is not counted for key
    # tempo: A gives none; B gives the right tempo
    rep = run(T, lambda t: est_of(t, tempo=False), est_of)
    v = verdict(rep, "tempo")
    assert v["sets"]["aam"]["meanA"] == 0 and v["sets"]["aam"]["meanB"] == 1 and v["clearly"]
    # key: the truth has a key, neither method gives one: gain 0
    rep = run(T, est_of, lambda t: dict(est_of(t), keys=t.get("keys", [])))
    v = verdict(rep, "key")
    assert v["n"] == 19 and v["meanGain"] == 1.0         # gs absent; aam 10 and jazz 9; A gives no key, so 0


def test_deciding_flag_excludes_generated_core_and_holdout():
    T = songs(10, ("aam",))
    g = ts.make_truth(id="g1-house", origin="generated", use="tune")
    r = ts.make_truth(id="r1-x", origin="real", use="score")
    h = ts.make_truth(id="aam-hold", origin="real", use="holdout")
    for t in (g, r, h):
        T[t["id"]] = t
    E = {i: est_of(t) for i, t in T.items()}
    d = decide.decide(T, E, E, True)
    x = decide.decide(T, E, E, False)
    assert d["songs"] == 10
    assert x["songs"] == 12                      # holdout is never counted, even when exploring
    assert set(verdict(d, "beats")["sets"]) == {"aam"}
    assert {"generated", "core-real"} <= set(verdict(x, "beats")["sets"])


def test_sections_need_both_scales():
    T = songs(10, ("aam", "jazz"))
    def est(t, shift=0.0):
        e = est_of(t)
        e["sections"] = [dict(s, start=s["start"] + (shift if s["start"] > 0 else 0), end=s["end"] + (shift if s["end"] < 60 else 0),
                              group=s["group"]) for s in t["sections"]]
        return e
    # B is 1 s off everywhere: right at 3 s, wrong at 0.5 s; A is exact at both -> no gain at 3 s, so not better
    rep = run(T, est, lambda t: est(t, 1.0))
    v = verdict(rep, "sections")
    assert not v["clearly"] and "at 0.5 s" in v["failing"]
    # A has no sections, B is exact: clear (and the baseline's silence counts as zero, not as "not offered")
    rep = run(T, est_of, est)
    assert verdict(rep, "sections")["clearly"]


def test_capability_the_candidate_never_answers_is_not_offered():
    T = songs(10, ("aam", "jazz"))
    rep = run(T, est_of, est_of)                       # neither gives sections or keys
    e = rep["capabilities"]["sections"]
    assert e["offeredByB"] is False and e["variants"] == {}
    assert rep["capabilities"]["beats"]["offeredByB"] is True
    assert "not offered" in decide.to_text(rep)


def test_bootstrap_is_fixed():
    g = [0.1, 0.0, 0.3, -0.1, 0.2] * 4
    assert decide.bootstrap(g) == decide.bootstrap(g)
    assert decide.bootstrap([]) == (None, None)


def test_text_report_names_the_failure():
    T = songs()
    txt = decide.to_text(run(T, est_of, est_of))
    assert "clearly better: no" in txt and "[shifted]" in txt and "[plain]" in txt
