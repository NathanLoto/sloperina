#!/usr/bin/env python3
"""Compare ordered shadow results with the live selector at identical frame/bullet.

No nearest-frame matching. Different observations on the same frame are
ambiguous. A refused native query, missing live sample, or unavailable
material is not a prediction error or a successful miss.
"""
import argparse
import collections
import re
from pathlib import Path

def compare(log):
    live = collections.defaultdict(list)
    shadow = {}
    stats = collections.Counter()
    for line in log.splitlines():
        frame = re.search(r"\bf(\d+)\]", line)
        if not frame:
            continue
        fields = dict(re.findall(r"(\w+)=([\w-]+)", line))
        if "HSS ordered live:" in line and "bullet" in fields:
            live[(int(frame[1]), fields["bullet"])].append(fields)
        elif "HSS ordered shadow: requestFrame=" in line and "bullet" in fields:
            key = (int(fields["requestFrame"]), fields["bullet"])
            if key in shadow and shadow[key] != fields:
                shadow[key] = None  # inconsistent repeated result
            else:
                shadow[key] = fields
    for key, s in shadow.items():
        prefix = f"f{key[0]} bullet={key[1]}"
        if s is None:
            label = "ambiguous-shadow"
        elif s.get("status") != "6":
            label = "refused"
            prefix += f" status={s.get('status')} gate={s.get('gate')}"
        elif s.get("executedFrame") != s.get("requestFrame"):
            label = "delayed-shadow"
        else:
            samples = {
                (v.get("selected"), v.get("key"), v.get("material"),
                 v.get("body") if v.get("bodyKnown") == "1" else None)
                for v in live[key] if v.get("complete") == "1"
            }
            if len(samples) != 1:
                label = "ambiguous-live" if samples else "no-live-sample"
            else:
                selected, mesh_key, material, body = samples.pop()
                if selected != s.get("selected"):
                    label = "contact-mismatch"
                elif selected == "0":
                    label = "match-miss"
                elif s.get("materialKnown") != "1":
                    label = "unknown-material"
                elif mesh_key != s.get("key") or material != s.get("material"):
                    label = "key-or-material-mismatch"
                elif body is not None and body != s.get("body"):
                    label = "body-mismatch"
                else:
                    label = "match-key-material-body" if body is not None else "match-key-material"
                prefix += f" live={mesh_key}/{material} shadow={s.get('key')}/{s.get('material')}"
        print(f"{prefix}: {label}")
        stats[label] += 1
    print(f"Total shadow requests: {len(shadow)}")
    for label, count in sorted(stats.items()):
        print(f"  {label}: {count}")
    return stats

if __name__ == "__main__":
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument("log", type=Path)
    compare(p.parse_args().log.read_text(errors="replace"))
