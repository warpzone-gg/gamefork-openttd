#!/usr/bin/env python3
"""Rate the Warpzone bot pool with headless bot-vs-bot matches.

Each match is a fresh random 256x256 map with four bots of the pool
(packaging/warpzone/warpzone-bots.json) running for a few game years under
OpenTTD's null video driver, as fast as the CPU goes (WARPZONE_BOT_MATCH, see
src/warpzone_bots.cpp). Bots are placed by company value; ratings are Elo,
pairwise per match. A run is reproducible from its seed: matches get seeds
base+index, results are applied in schedule order.

    scripts/warpzone/bot-ladder.py [--matches 28] [--years 4] [--jobs 6] [--seed 42]

Needs the staged Linux build (scripts/warpzone/build-release.sh linux).
"""
import argparse
import concurrent.futures as cf
import json
import os
import random
import shutil
import subprocess
import sys
import tempfile
import time

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
POOL = os.path.join(ROOT, "packaging", "warpzone", "warpzone-bots.json")
STAGE = os.path.join(ROOT, "build", "stage-linux", "transport-tycoon-deluxe")
TICKS_PER_YEAR = 74 * 365

CONFIG = """[misc]
[gui]
autosave = off
[game_creation]
map_x = 8
map_y = 8
starting_year = 1950
landscape = temperate
[difficulty]
max_no_competitors = 0
[network]
participate_survey = no
"""


def run_match(index, seed, bots, years):
    home = tempfile.mkdtemp(prefix="wzbot-")
    try:
        os.makedirs(os.path.join(home, "cfg", "openttd"))
        cfg = os.path.join(home, "cfg", "openttd", "openttd.cfg")
        with open(cfg, "w") as f:
            f.write(CONFIG)
        spec = os.path.join(home, "match.json")
        out = os.path.join(home, "result.json")
        with open(spec, "w") as f:
            json.dump({"bots": bots, "out": out}, f)
        env = dict(os.environ, HOME=home, XDG_DATA_HOME=os.path.join(home, "data"), XDG_CONFIG_HOME=os.path.join(home, "cfg"),
                   WARPZONE_BOT_MATCH=spec, WARPZONE_REPLAYS="0", WARPZONE_SERVER="http://127.0.0.1:9")
        cmd = [os.path.join(STAGE, "openttd"), "-c", cfg, "-g", "-G", str(seed), "-v", "null:ticks=%d" % (years * TICKS_PER_YEAR),
               "-s", "null", "-m", "null", "-b", "8bpp-optimized"]
        t = time.time()
        p = subprocess.run(cmd, env=env, cwd=STAGE, capture_output=True, text=True, timeout=3600)
        if not os.path.exists(out):
            return index, None, "no result (exit %d): %s" % (p.returncode, (p.stderr or p.stdout)[-400:])
        with open(out) as f:
            return index, json.load(f), "%.0f s" % (time.time() - t)
    finally:
        shutil.rmtree(home, ignore_errors=True)


def schedule(pool, n, rng):
    """Four bots per match; the least played get a seat first."""
    played = {b["id"]: 0 for b in pool}
    matches = []
    for _ in range(n):
        ids = sorted(played, key=lambda i: (played[i], rng.random()))
        seats = ids[:4]
        rng.shuffle(seats)
        for s in seats:
            played[s] += 1
        matches.append(seats)
    return matches


def elo(ratings, result, k=32.0):
    comps = result["companies"]
    n = len(comps)
    deltas = {c["bot"]: 0.0 for c in comps}
    for a in comps:
        for b in comps:
            if a is b:
                continue
            ra, rb = ratings[a["bot"]], ratings[b["bot"]]
            expected = 1.0 / (1.0 + 10 ** ((rb - ra) / 400.0))
            score = 1.0 if a["value"] > b["value"] else (0.5 if a["value"] == b["value"] else 0.0)
            deltas[a["bot"]] += k / (n - 1) * (score - expected)
    for bot, d in deltas.items():
        ratings[bot] += d


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--matches", type=int, default=28)
    ap.add_argument("--years", type=int, default=4)
    ap.add_argument("--jobs", type=int, default=max(1, min(6, (os.cpu_count() or 2) - 2)))
    ap.add_argument("--seed", type=int, default=42)
    ap.add_argument("--fresh", action="store_true", help="start every bot at 1000 again")
    args = ap.parse_args()

    with open(POOL) as f:
        doc = json.load(f)
    pool = doc["bots"]
    if args.fresh:
        for b in pool:
            b["rating"], b["matches"] = 1000, 0
    ratings = {b["id"]: float(b.get("rating", 1000)) for b in pool}
    counts = {b["id"]: int(b.get("matches", 0)) for b in pool}
    rng = random.Random(args.seed)
    plan = schedule(pool, args.matches, rng)

    results = {}
    t0 = time.time()
    with cf.ThreadPoolExecutor(max_workers=args.jobs) as ex:
        futs = [ex.submit(run_match, i, args.seed * 1000 + i, bots, args.years) for i, bots in enumerate(plan)]
        for fut in cf.as_completed(futs):
            i, res, note = fut.result()
            results[i] = res
            line = "match %2d %-40s %s" % (i, ",".join(plan[i]), note)
            if res:
                line += "  " + " ".join("%s=%d" % (c["bot"], c["value"]) for c in sorted(res["companies"], key=lambda c: -c["value"]))
            print(line, flush=True)
    for i in range(len(plan)):
        if results.get(i) and len(results[i]["companies"]) >= 2:
            elo(ratings, results[i])
            for c in results[i]["companies"]:
                counts[c["bot"]] += 1
    for b in pool:
        b["rating"] = round(ratings[b["id"]], 1)
        b["matches"] = counts[b["id"]]
    pool.sort(key=lambda b: b["rating"])
    with open(POOL, "w") as f:
        json.dump(doc, f, indent=1, ensure_ascii=False)
        f.write("\n")
    print("\n%d matches in %.0f s" % (sum(1 for r in results.values() if r), time.time() - t0))
    for b in pool:
        print("%-12s %7.1f  (%d matches)" % (b["id"], b["rating"], b["matches"]))
    return 0 if any(results.values()) else 1


if __name__ == "__main__":
    sys.exit(main())
