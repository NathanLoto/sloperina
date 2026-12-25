#!/usr/bin/env python3
"""Replay HSS diagnostic logs without a game or new tests.

Pairs a stored hookshot with an explicit storage-consumption event and
the next observed shot result. Pre-fire comparison requires a logged
estimate error on that exact storage frame. The stored HUD is a proxy
for clank vs miss (both cause normal flight), NOT independent ground
truth for that distinction. The direct-pull observation is independent.
"""
import argparse
from collections import Counter
from dataclasses import dataclass
from pathlib import Path
import re
from math import dist
from statistics import mean

DETERMINATE = {"success", "clank", "miss"}
SAMPLED = {"sampled_miss": "miss", "sampled_clank": "clank", "sampled_success": "success"}
NOMINAL = {"near": "miss", "near_success": "success", "near_clank": "clank", **SAMPLED}


@dataclass
class Setup:
    frame: int
    stored: str
    pre: str = "unobserved"
    error: float | None = None
    actual: str = "unobserved"
    outcome: str = "unobserved"
    baseline_error: float | None = None
    boundary_mask: int = 0


def parse(path):
    setups = []
    pending = consumed = None
    release_frame = -1
    release_prediction = "unobserved"
    release_boundary = 0
    in_pre = False
    baseline = stored_position = None
    by_frame = {}
    for line in path.open(errors="replace"):
        m = re.search(r"f(\d+)\] (.*)", line)
        if not m:
            continue
        frame, s = int(m[1]), m[2]
        if s.startswith("HSS aim: BEGIN PRE-RELEASE"):
            release_frame, release_prediction, in_pre = frame, "unobserved", True
            baseline = None
            release_boundary = 0
        elif s.startswith("HSS aim: END PRE-RELEASE"):
            in_pre = False
        elif in_pre and s.startswith("HSS aim: displayed prediction="):
            release_prediction = s.split("=")[-1]
        elif in_pre and s.startswith("HSS aim: boundary mask="):
            release_boundary = int(s.split("=")[-1])
        elif in_pre and s.startswith("HSS aim: BASELINE "):
            values = s.split()[3:]
            if len(values) == 3:
                baseline = tuple(map(float,values))
        elif (m := re.match(r"HSS aim: STORED hookshot ([-\d.]+) ([-\d.]+) ([-\d.]+).*contact=(-?\d+) hookable=(-?\d+)", s)):
            stored_position = tuple(map(float,m.groups()[:3]))
            contact, hookable = map(int, m.groups()[3:])
            stored = ("miss" if contact == 0 else
                      "success" if contact == 1 and hookable == 1 else
                      "clank" if contact == 1 and hookable == 0 else "unknown")
            pending = Setup(frame, stored)
            setups.append(pending)
            by_frame[frame] = pending
            consumed = None
        elif (m := re.match(r"HSS aim: ESTIMATE ERROR hookshot .*distance=([\d.]+)", s)):
            # Error only appears for a calibrated forced setup; it is
            # important not to treat a consumption shot as a setup.
            if pending and pending.frame == frame and 0 <= frame-release_frame <= 5:
                pending.pre = release_prediction
                pending.boundary_mask = release_boundary
                pending.error = float(m[1])
                if baseline is not None and stored_position is not None:
                    pending.baseline_error = dist(baseline,stored_position)
        elif s.startswith("hs storage: hookshot off (a shot used it)"):
            consumed, pending = pending, None
        elif s.startswith("hs storage: hookshot off"):
            consumed = pending = None
        elif (m := re.match(r"hs storage: hookshot result: (direct pull|normal flight)", s)):
            if consumed:
                consumed.outcome = m[1]
                consumed = None
        elif (m := re.match(r"HSS material: SUMMARY phase=ACTUAL requestFrame=(\d+) result=(\w+)", s)):
            target = by_frame.get(int(m[1]))
            if target:
                target.actual = m[2]
    return setups


def report(name, setups):
    totals = Counter()
    stored_confusion = Counter()
    pre_confusion = Counter()
    actual_confusion = Counter()
    pre_pull_confusion = Counter()
    errors = []
    for row in setups:
        totals["stored setups"] += 1
        if row.outcome != "unobserved":
            totals["observed consumption outcome"] += 1
            stored_confusion[row.stored, row.outcome] += 1
        if row.error is not None:
            totals["calibrated aim setups"] += 1
            errors.append(row.error)
            pre_confusion[row.pre, row.stored] += 1
            if row.outcome != "unobserved":
                pre_pull_confusion[row.pre, row.outcome] += 1
        if row.actual != "unobserved":
            actual_confusion[row.actual, row.stored] += 1
    print(f"\n{name}:")
    for key, value in totals.items():
        print(f"  {key}: {value}")
    for label, table in (("stored -> observed outcome", stored_confusion),
                         ("aim HUD -> stored HUD", pre_confusion),
                         ("same-point private query -> stored HUD", actual_confusion),
                         ("aim HUD -> observed outcome", pre_pull_confusion)):
        if not table:
            continue
        print("  " + label + ":")
        for (a, b), n in sorted(table.items()):
            print(f"    {a:>12} -> {b:<14} {n}")
        if "observed outcome" in label:
            n = sum(v for (a,b),v in table.items() if a in DETERMINATE)
            correct = sum(v for (a,b),v in table.items() if a in DETERMINATE and
                          (a == "success") == (b == "direct pull"))
        else:
            n = sum(v for (a,b),v in table.items() if a in DETERMINATE and b in DETERMINATE)
            correct = sum(v for (a,b),v in table.items() if a in DETERMINATE and a == b)
        print(f"    determinate agreement: {correct}/{n} (excludes unknown, near, mixed, unobserved)")
    if pre_confusion:
        n = sum(pre_confusion.values())
        confident = sum(v for (a,b),v in pre_confusion.items() if a in DETERMINATE)
        nominal_n = sum(v for (a,b),v in pre_confusion.items()
                        if NOMINAL.get(a,a) in DETERMINATE and b in DETERMINATE)
        nominal_correct = sum(v for (a,b),v in pre_confusion.items()
                              if NOMINAL.get(a,a) == b and b in DETERMINATE)
        print(f"  confident coverage: {confident}/{n} (heuristic, not a probability)")
        print(f"  nominal agreement including uncertain labels: {nominal_correct}/{nominal_n}")
        sampled_n=sum(v for (a,b),v in pre_confusion.items() if a in SAMPLED)
        sampled_correct=sum(v for (a,b),v in pre_confusion.items() if a in SAMPLED and SAMPLED[a]==b)
        if sampled_n:
            print(f"  7/7 sampled-label agreement: {sampled_correct}/{sampled_n} (separate from definite)")
        print(f"  definite or 7/7 agreement: {sum(v for (a,b),v in pre_confusion.items() if a==b and a in DETERMINATE)+sampled_correct}/{confident+sampled_n} "
              f"(coverage {confident+sampled_n}/{n})")
        boundaries=[r for r in setups if r.error is not None and r.boundary_mask in (3,5,6,7) and r.stored in DETERMINATE]
        if boundaries:
            bits={"miss":1,"clank":2,"success":4}
            print(f"  observed boundary outcomes contained stored class: {sum(bool(r.boundary_mask & bits[r.stored]) for r in boundaries)}/{len(boundaries)} (not a single-class prediction)")
    if errors:
        print(f"  release-point error: mean {100*mean(errors):.2f} cm, max {100*max(errors):.2f} cm")
    paired = [r for r in setups if r.error is not None and r.baseline_error is not None]
    if paired:
        print(f"  same-pose comparison ({len(paired)}): old mean {100*mean(r.baseline_error for r in paired):.2f} cm, "
              f"new mean {100*mean(r.error for r in paired):.2f} cm; "
              f"old max {100*max(r.baseline_error for r in paired):.2f} cm, new max {100*max(r.error for r in paired):.2f} cm")


def report_cadence(path):
    """Count published AIM results by interval; old logs lack this field.
    This counts copied results, not every native callback or CPU cost.
    """
    interval_counts = Counter()
    intervals = {}
    moving_probe_windows = 0
    for line in path.open(errors="replace"):
        m = re.search(r"HSS aim ordered HUD: requestFrame=(\d+).* interval=(\d+)\s*$", line)
        if m:
            frame, interval = map(int,m.groups())
            intervals[frame] = interval
            interval_counts[interval] += 1
        elif m := re.search(r"HSS aim stability: requestFrame=(\d+).* tested=(\d+)", line):
            frame, tested = map(int,m.groups())
            if intervals.get(frame) in (1,2,3) and tested:
                moving_probe_windows += 1
    if interval_counts:
        print("  published adaptive aim results: " +
              ", ".join(f"{interval}-frame={n}" for interval,n in sorted(interval_counts.items())))
        print(f"  moving results with offset samples (expected 0): {moving_probe_windows}")


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("logs", type=Path, nargs="+")
    args = ap.parse_args()
    all_rows = []
    for path in args.logs:
        rows = parse(path)
        report(path.name, rows)
        report_cadence(path)
        all_rows.extend(rows)
    report("Combined", all_rows)


if __name__ == "__main__":
    main()
