#!/usr/bin/env python3
"""Offline check of the native stationary-contact order hypothesis.
Pass original Sloperina diagnostic log(s); does not modify the game.
Checks only observed prefixes, never treats missing log rows as evidence.
"""
import argparse
import re
from collections import Counter, defaultdict
from pathlib import Path


def check(path):
    frames = defaultdict(lambda: {
        "raw": [], "raw_count": 0, "pair": {}, "stored": False,
        "count": None, "geometry": [], "overlap_only": True
    })
    for line in path.read_text(errors="replace").splitlines():
        match = re.search(r"f(\d+)\] (.*)", line)
        if not match:
            continue
        frame = frames[int(match[1])]
        s = match[2]
        if "HSS aim: STORED hookshot" in s:
            frame["stored"] = True
        if (m := re.search(r"HSS native: geometry weapon=hookshot .*counts=(\d+)/(\d+) copied=(\d+)/(\d+)", s)):
            overlap, sweep, copied_overlap, copied_sweep = map(int, m.groups())
            frame["raw_count"] += overlap + sweep
            frame["overlap_only"] &= sweep == 0
            frame["geometry"].append((overlap, copied_overlap))
        if (m := re.search(r"HSS native: raw hit list=(\d+) index=(\d+) .*keys=\w+/(\w+)", s)):
            frame["overlap_only"] &= m[1] == "0"
            frame["raw"].append((int(m[2]), m[3].lower()))
        if (m := re.search(r"HSS capsule native: order=(\d+) .*material=(\w+)", s)):
            frame["pair"][int(m[1])] = m[2].lower()
        if (m := re.search(r"HSS contactdiag: mode=1 count=(\d+)", s)):
            frame["count"] = int(m[1])

    result = Counter()
    for number, f in frames.items():
        if not f["stored"] or not f["pair"]:
            continue
        n = f["raw_count"]
        # Accept only the stationary overlap path, equal raw/processed
        # counts, contiguous processed indices, and a genuine raw prefix.
        expected_indices = []
        dropped = False
        coherent = True
        for count, copied in f["geometry"]:
            if copied > count or (dropped and copied):
                coherent = False
            expected_indices.extend(range(copied))
            dropped |= copied < count
        if (not f["overlap_only"] or not coherent or f["count"] != n
                or n == 0 or [i for i, _ in f["raw"]] != expected_indices
                or sorted(f["pair"]) != list(range(len(f["pair"])))
                or len(f["raw"]) < min(2, n)):
            result["skipped"] += 1
            continue
        raw = [key for _, key in f["raw"]]
        pair = [f["pair"][i] for i in sorted(f["pair"])]
        # Sort extraction with all equal priorities rotates left.
        # If the log is capped, the final element (old first) is not
        # adjacent to the observed prefix and must not be inferred.
        rotated = raw[1:] + raw[:1] if len(raw) == n else raw[1:]
        expected = rotated[:len(pair)]
        result["samples"] += 1
        result["full_raw"] += len(raw) == n
        result["partial_raw"] += len(raw) != n
        result["first_matches"] += expected[0] == pair[0]
        result["prefix_matches"] += expected == pair[:len(expected)]
        result["compared_keys"] += len(expected)
        if expected != pair[:len(expected)]:
            print(f"Mismatch {path.name} frame={number}: {expected} != {pair}")
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("logs", type=Path, nargs="+")
    args = parser.parse_args()
    total = Counter()
    for path in args.logs:
        result = check(path)
        total.update(result)
        if result:
            print(path.name, dict(result))
    print("Total:", dict(total))
    return int(total["samples"] == 0 or total["prefix_matches"] != total["samples"])


if __name__ == "__main__":
    raise SystemExit(main())
