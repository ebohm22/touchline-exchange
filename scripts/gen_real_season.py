#!/usr/bin/env python3
"""Generate config/season_2024_25.json from football-data.co.uk E0.csv (2024/25).

Real matchups + real full-time scores, grouped into gameweeks by assigning each
match (in date order) to the lowest-numbered round in which BOTH teams are still
free -- a valid reconstruction where no team plays twice per gameweek. Kickoff
times are placeholders (the sim's RealWorldProvider recomputes them from its own
weekly calendar), so only gameweek/home/away/score matter here.
"""
import csv, json, sys
from datetime import datetime

NAME_TO_SYMBOL = {
    "Arsenal": "ARS", "Aston Villa": "AVL", "Bournemouth": "BOU", "Brentford": "BRE",
    "Brighton": "BHA", "Chelsea": "CHE", "Crystal Palace": "CRY", "Everton": "EVE",
    "Fulham": "FUL", "Ipswich": "IPS", "Leicester": "LEI", "Liverpool": "LIV",
    "Man City": "MCI", "Man United": "MUN", "Newcastle": "NEW", "Nott'm Forest": "NFO",
    "Southampton": "SOU", "Tottenham": "TOT", "West Ham": "WHU", "Wolves": "WOL",
}

src = sys.argv[1] if len(sys.argv) > 1 else "/tmp/E0_2425.csv"
rows = []
with open(src, encoding="utf-8-sig") as f:
    for r in csv.DictReader(f):
        if not r.get("HomeTeam"):
            continue
        rows.append(r)

# Chronological order (Date is dd/mm/yyyy, plus Time when present).
def keyf(r):
    d = datetime.strptime(r["Date"], "%d/%m/%Y")
    t = r.get("Time") or "00:00"
    hh, mm = (int(x) for x in t.split(":")) if ":" in t else (0, 0)
    return (d.year, d.month, d.day, hh, mm)
rows.sort(key=keyf)

rounds_busy = []  # rounds_busy[i] = set of symbols already playing in round i
assignments = []  # (round_index, home_sym, away_sym, hg, ag)
for r in rows:
    h = NAME_TO_SYMBOL[r["HomeTeam"].strip()]
    a = NAME_TO_SYMBOL[r["AwayTeam"].strip()]
    gi = 0
    while True:
        if gi == len(rounds_busy):
            rounds_busy.append(set())
        if h not in rounds_busy[gi] and a not in rounds_busy[gi]:
            rounds_busy[gi].update((h, a))
            assignments.append((gi, h, a, int(r["FTHG"]), int(r["FTAG"])))
            break
        gi += 1

assignments.sort(key=lambda x: x[0])
fixtures, results = [], []
FIRST_KICKOFF = 1786012800
WEEK = 7 * 24 * 3600
for fid, (gi, h, a, hg, ag) in enumerate(assignments, start=1):
    gw = gi + 1
    fixtures.append({"fixture_id": fid, "gameweek": gw, "home": h, "away": a,
                     "kickoff_epoch_s": FIRST_KICKOFF + (gw - 1) * WEEK})
    results.append({"fixture_id": fid, "home_goals": hg, "away_goals": ag, "final": True})

out = {"fixtures": fixtures, "results": results}
with open("config/season_2024_25.json", "w") as f:
    json.dump(out, f, indent=1)

# Diagnostics
sizes = {}
for gi, *_ in assignments:
    sizes[gi + 1] = sizes.get(gi + 1, 0) + 1
print(f"matches={len(assignments)} gameweeks={len(sizes)}")
print("gameweek sizes:", {k: sizes[k] for k in sorted(sizes)})
# every team plays 38
from collections import Counter
played = Counter()
for _, h, a, *_ in assignments:
    played[h] += 1; played[a] += 1
bad = {k: v for k, v in played.items() if v != 38}
print("teams:", len(played), "non-38:", bad or "none")
