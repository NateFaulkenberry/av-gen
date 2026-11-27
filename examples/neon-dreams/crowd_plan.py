#!/usr/bin/env python3
"""Neon Dreams' crowd plan (115 Stage B): who goes to the show, who stays, in what groups and when.

    python3 examples/neon-dreams/crowd_plan.py [--check]

Writes the `crowd` block of art/population.json: data for the crowd navigation system (115, Agent 3) to consume in
Stage C. **Nothing reads it yet**: build.py and nd_cast.py read `spots`, `paths`, `groups`, `riders` and `flyers`,
so the generated scene is unchanged by it. Deterministic (seeded); --check exits 1 if the file is not what this
script writes.

The concept (Stage A report, section 3): the town's one walkable spine -- Pier, Plaza and Station, Quay, Steps,
Garden, Stage -- is the journey camera's own route. The crowd walks it toward the band, in the lens's direction and
slower, and the audience is complete when the lens arrives (43.6 s). Not everyone goes: the fishers, the stall
keepers, the lighthouse keepers, the Condensery's workers and everyone on a roof, a balcony or an isle off the spine
stay where they are.

- `destinations`: named places on the spine, with a position, a radius, a capacity and what an arrival does there.
- `residents`: spot ids that stay all song (their current spot and clip).
- `travellers`: travel groups (2-5, from the population's own rings where they are on the spine, else pairs and
  singles), each with its members (spot or walker ids), its home, its destination and its departure (seconds),
  timed by the song's sections: the Pier and the Market from the start, the Station on the arrival crashes
  (23.16 / 25.26 s), the Quay and the Stacks after, the stragglers last.
- `audience`: the band spots split into `early` (there from the start) and `slots` (filled by arrivals).
"""
from __future__ import annotations

import argparse
import json
import os
import random
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
POP = os.path.join(HERE, "art", "population.json")

CRASH_ARRIVAL = (23.16, 25.26)   # nd_audio CRASH[1:3]
LENS_AT_STAGE = 43.6             # the band dwell begins (layout camera note)

DESTINATIONS = [
    {"id": "D-pier-rail", "district": "pier", "pos": [-215.0, 131.0, 105.0], "radius_m": 140.0, "capacity": 15,
     "on_arrival": ["ND_Fish", "ND_Watch", "ND_Lean"], "note": "along the Pier's span; residents, not a goal"},
    {"id": "D-station", "district": "station", "pos": [-114.0, 134.0, 14.0], "radius_m": 6.0, "capacity": 15,
     "on_arrival": ["ND_Watch", "Idle"], "note": "the arrivals point: it empties onto the Quay on the arrival crashes"},
    {"id": "D-plaza", "district": "plaza", "pos": [-102.0, 131.0, 6.0], "radius_m": 18.0, "capacity": 20,
     "on_arrival": ["ND_Talk_a", "ND_Talk_b", "ND_Point"]},
    {"id": "D-lantern", "district": "great_lantern", "pos": [-128.0, 137.0, -33.0], "radius_m": 10.0, "capacity": 12,
     "on_arrival": ["ND_Look_up", "Idle_turn"], "note": "heads to the bell on the bass (ADR-2117 rings)"},
    {"id": "D-market", "district": "lampmarket", "pos": [-255.0, 135.0, -82.0], "radius_m": 35.0, "capacity": 25,
     "on_arrival": ["Take_from_table", "ND_Point", "ND_Talk_a"]},
    {"id": "D-quay-pockets", "district": "quay", "pos": [10.0, 129.0, -8.0], "radius_m": 40.0, "capacity": 15,
     "points": [[-27.0, 131.0, -17.0], [26.0, 128.0, -6.0], [47.0, 128.0, -2.0]],
     "on_arrival": ["ND_Watch", "ND_Talk_b", "ND_Film"], "note": "brief stops at the signs on the way"},
    {"id": "D-steps", "district": "steps", "pos": [67.0, 123.0, 24.0], "radius_m": 11.0, "capacity": 0,
     "through": [[56.0, 123.0, 16.0], [78.0, 124.0, 34.0]], "note": "a through-route, the bottleneck before the Garden"},
    {"id": "D-garden", "district": "garden", "pos": [109.0, 122.0, 27.0], "radius_m": 14.0, "capacity": 20,
     "on_arrival": ["ND_Watch", "ND_Sway"], "note": "the overflow before the stage"},
    {"id": "D-stage", "district": "band", "pos": [146.0, 122.6, 38.0], "radius_m": 15.0, "inner_radius_m": 4.0,
     "capacity": 160, "front": [-0.94, 0.0, -0.342],
     "on_arrival": ["ND_Clap", "ND_Sway", "ND_Nod", "ND_Groove", "ND_Arms_up"],
     "note": "the audience disc in front of the stage; the 47.02 s crash releases the held breath (Crazy, ND_Jump)"},
]

# districts on the walkable spine (Agent 3's voxel spike, nd-walkable-mooring-400m.png); the rest are islands
SPINE = {"pier", "plaza", "station", "quay", "pocket_n0", "pocket_n1", "pocket_n2", "pockets", "low_walk", "stacks",
         "lantern_deck", "great_lantern", "lampmarket", "steps", "garden", "gangway", "promenade"}
STAY_ACTIVITIES = {"fish", "use", "keep", "work", "tend", "sit_edge"}
# when a district's travellers set off: (from, to) seconds
DEPART = {"pier": (3.0, 20.0), "lampmarket": (4.0, 24.0), "great_lantern": (10.0, 26.0), "lantern_deck": (10.0, 26.0),
          "station": CRASH_ARRIVAL, "plaza": (25.3, 31.0), "quay": (27.0, 35.8), "pocket_n0": (28.0, 35.8),
          "pocket_n1": (28.0, 35.8), "pocket_n2": (28.0, 35.8), "pockets": (28.0, 35.8), "low_walk": (30.0, 37.0),
          "stacks": (30.0, 38.0), "gangway": (32.0, 38.0), "promenade": (34.0, 40.0), "steps": (36.0, 41.0),
          "garden": (38.0, 44.0)}
EARLY = 40   # audience already at the stage when the song starts


def plan(pop):
    r = random.Random(115)
    spots = pop["spots"]
    home = lambda s: s["district"].split(":")[0]
    on_spine = lambda s: s["district"] in SPINE
    band = sorted([s for s in spots if s["district"] == "band"], key=lambda s: s["id"])
    residents = sorted(s["id"] for s in spots if s["district"] != "band" and (
        not on_spine(s) or s["activity"] in STAY_ACTIVITIES or (s["district"] == "pier" and s["activity"] != "gather")))
    movers = {s["id"]: s for s in spots if s["district"] != "band" and s["id"] not in set(residents)}
    groups, used = [], set()
    for g in pop.get("groups", []):
        members = [m for m in g["members"] if m in movers]
        if len(members) >= 2:
            groups.append({"members": members, "home": g["district"]})
            used.update(members)
    # the walkers on spine paths travel too, as individuals grouped like everyone else
    for p in pop["paths"]:
        if p["district"] in SPINE:
            for w in range(int(p.get("walkers", 1))):
                movers["%s_%d" % (p["id"], w)] = {"district": p["district"]}
    rest = sorted((sid for sid in movers if sid not in used), key=lambda sid: (movers[sid]["district"], sid))
    i = 0
    while i < len(rest):   # pairs and threes from neighbours in a district; about one in six alone
        d = movers[rest[i]]["district"]
        n = 1 if r.random() < 0.17 else r.choice((2, 2, 3, 3, 4))
        take = [sid for sid in rest[i:i + n] if movers[sid]["district"] == d] or rest[i:i + 1]
        groups.append({"members": take, "home": d})
        i += len(take)
    travellers = []
    for k, g in enumerate(sorted(groups, key=lambda g: (g["home"], g["members"][0]))):
        lo, hi = DEPART.get(g["home"], (5.0, 38.0))
        travellers.append(dict({"id": "trv_%03d" % k, "depart_s": round(r.uniform(lo, hi), 2),
                                "size": len(g["members"])}, **g))
    # destinations first come, first served: the stage's free slots, then the Garden, then they mill on the Quay
    free = {"D-stage": len(band) - EARLY, "D-garden": 20}
    for t in sorted(travellers, key=lambda t: (t["depart_s"], t["id"])):
        dest = next((d for d in ("D-stage", "D-garden") if free[d] >= t["size"]), "D-quay-pockets")
        if dest in free:
            free[dest] -= t["size"]
        t["destination"], t["via"] = dest, (["D-steps"] if dest in ("D-stage", "D-garden") else [])
    contra = [t for t in travellers if t["home"] in ("quay", "plaza") and t["size"] <= 2][:3]
    for t in contra:   # a few walk against the flow, out to the Market
        t["destination"], t["via"], t["note"] = "D-market", [], "against the flow"
    early = [s["id"] for s in band[::max(1, len(band) // EARLY)]][:EARLY]
    return {
        "_note": "115 Stage B (crowd_plan.py): data for the crowd navigation system; nothing reads it yet. "
                 "Positions in the engine frame (Y up, metres). Section times from the Sabertooth crashes; the lens "
                 "reaches the stage at %.1f s." % LENS_AT_STAGE,
        "version": 1,
        "spine": sorted(SPINE),
        "destinations": DESTINATIONS,
        "residents": residents,
        "travellers": travellers,
        "audience": {"destination": "D-stage", "early": early, "slots": [s["id"] for s in band if s["id"] not in set(early)]},
        "stats": {"residents": len(residents), "travel_groups": len(travellers),
                  "travelling_figures": sum(t["size"] for t in travellers),
                  "to_stage": sum(t["size"] for t in travellers if t["destination"] == "D-stage"),
                  "audience_early": len(early), "audience_slots": len(band) - len(early),
                  "group_sizes": {str(n): sum(1 for t in travellers if t["size"] == n)
                                  for n in sorted({t["size"] for t in travellers})}},
    }


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--check", action="store_true", help="exit 1 if art/population.json's crowd block is stale")
    a = ap.parse_args()
    raw = open(POP).read()
    pop = json.loads(raw)
    pop.pop("crowd", None)
    pop["crowd"] = plan(pop)
    text = json.dumps(pop, indent=1)   # the file's own format (blender/nd_population.py: indent 1, no newline)
    if a.check:
        ok = text == raw
        print("crowd plan", "up to date" if ok else "STALE")
        sys.exit(0 if ok else 1)
    with open(POP, "w") as f:
        f.write(text)
    print("wrote the crowd block:", json.dumps(pop["crowd"]["stats"]))


if __name__ == "__main__":
    main()
