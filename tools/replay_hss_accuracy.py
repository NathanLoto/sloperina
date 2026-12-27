#!/usr/bin/env python3
"""Score manually observed HSS shots, not the HUD's own contact as ground truth."""
import argparse
from collections import Counter, defaultdict
from pathlib import Path
import re
import math

CLASSES = {"hookable", "clank", "no"}
FIELDS = re.compile(r"(\w+)=([^\s]+)")


def parse(path):
    sessions = []
    shots = {}
    histories = {}
    for line in path.read_text(errors="replace").splitlines():
        if "HSS history: " in line:
            event, _, payload = line.split("HSS history: ", 1)[1].partition(" ")
            fields = dict(FIELDS.findall(payload))
            if not fields.get("id", "").isdigit():
                continue
            ident = int(fields["id"])
            if event == "BEGIN":
                histories[ident] = {"frames": {}, "begin": fields}
            elif ident in histories:
                history = histories[ident]
                if event == "RELEASE":
                    history["release"] = fields
                elif event in {"POSE", "BONES", "RESULT", "QUERY", "CHECKS"} and fields.get("frame", "").isdigit():
                    history["frames"].setdefault(int(fields["frame"]), {})[event] = fields
            continue
        if "HSS accuracy: " not in line:
            continue
        event, _, payload = line.split("HSS accuracy: ", 1)[1].partition(" ")
        if event == "ENABLED":
            shots = {}
            sessions.append(shots)
            continue
        if event == "DISABLED":
            continue
        fields = dict(FIELDS.findall(payload))
        if not fields.get("id", "").isdigit():
            continue
        if not sessions:
            sessions.append(shots)
        ident = int(fields["id"])
        if event == "START":
            shots[ident] = {"START": fields}
            history = histories.get(int(fields.get("history", "0")))
            # Bind only a segment released on this exact shot frame.
            if history and history.get("release", {}).get("frame") == fields.get("frame"):
                shots[ident]["HISTORY"] = history
        elif ident in shots:
            if event == "MAP":
                fields["map"] = payload.partition("map=")[2]
            shots[ident][event] = fields
    return sessions


def score(rows):
    """Return coverage and accuracy separately (unknown is not correct/wrong)."""
    known = [r for r in rows if r[0] in r[2]]
    correct = sum(pred == actual for pred, actual, _ in known)
    return len(rows), len(known), correct, Counter((actual, pred) for pred, actual, _ in known)


def report(label, rows):
    total, known, correct, matrix = score(rows)
    pct = f"{100*correct/known:.1f}%" if known else "n/a"
    print(f"{label}: {correct}/{known} correct ({pct}); {known}/{total} classifiable, {total-known} unavailable")
    for (actual, pred), count in sorted(matrix.items()):
        print(f"  actual={actual:9s} reported={pred:9s} {count}")


def setup_prediction(shots, shot):
    """Return preceding eligible forecast, or None for an unmatched setup."""
    start = shot["START"]
    previous = shots.get(int(start.get("previous", "0")), {})
    if not previous or "END" not in previous or "ABORT" in previous:
        return None
    if (previous["START"].get("weapon") != start.get("weapon")
            or previous["START"].get("held") != "no"
            or previous["START"].get("mode") == "load"
            or previous["START"].get("predictorShown") != "1"
            or start.get("weapon") != "hookshot"
            or not previous.get("MAP", {}).get("map")
            or previous.get("MAP", {}).get("map") != shot.get("MAP", {}).get("map")
            or previous.get("OBSERVED", {}).get("contact") == "discard"):
        return None
    return previous.get("PREDICT", {})


def binary(contact):
    if contact == "hookable":
        return "pull"
    if contact in {"clank", "no"}:
        return "nonpull"
    return None


def collect(sessions):
    presence, display, predictors = [], [], []
    confidence = defaultdict(list)
    stats = Counter()
    paths = Counter()
    auto_display, auto_predictor = [], []
    for shots in sessions:
        for shot in shots.values():
            stats["shots"] += 1
            if "END" not in shot or "ABORT" in shot:
                stats["incomplete"] += 1
                continue
            start = shot["START"]
            end = shot["END"]
            observed = shot.get("OBSERVED", {}).get("contact")
            if observed == "discard":
                stats["discarded"] += 1
                continue
            # Automatic two-class check, explicitly limited to shots the
            # detector said held storage. Never use it for presence accuracy
            # or for the clank/no split.
            path = end.get("path")
            if start.get("held") == "yes" and observed != "not_hss" and path in {"direct_pull", "normal_flight"}:
                actual = "pull" if path == "direct_pull" else "nonpull"
                classes = {"pull", "nonpull"}
                hud = shot.get("HUD", {})
                if start.get("statusShown") == "1":
                    auto_display.append((binary(hud.get("contact")) if hud.get("held") == "yes" else None, actual, classes))
                forecast = setup_prediction(shots, shot)
                if forecast is not None:
                    auto_predictor.append((binary(forecast.get("contact")), actual, classes))
            if observed not in CLASSES | {"not_hss"}:
                stats["unmarked"] += 1
                if start.get("held") == "yes":
                    paths[end.get("path", "unknown")] += 1
                continue
            stats["marked"] += 1
            hud = shot.get("HUD", {})
            if start.get("statusShown") == "1":
                presence.append((hud.get("held"), "no" if observed == "not_hss" else "yes", {"yes", "no"}))
                if observed in CLASSES:
                    display.append((hud.get("contact") if hud.get("held") == "yes" else None, observed, CLASSES))
            if observed not in CLASSES:
                continue
            # Only the immediately preceding completed shot on the same
            # weapon/controller, in the same map, may supply a setup forecast.
            pred = setup_prediction(shots, shot)
            if pred is None:
                stats["no_setup"] += 1
                continue
            row = (pred.get("contact"), observed, CLASSES)
            predictors.append(row)
            confidence[pred.get("confidence", "unavailable")].append(row)
    return presence, display, predictors, confidence, stats, paths, auto_display, auto_predictor


def xyz(text):
    try:
        v = tuple(map(float, text.split(",")))
        return v if len(v) == 3 and all(map(math.isfinite, v)) else None
    except (AttributeError, ValueError):
        return None


def stationary_suffix(history, angle_limit=0.02, feet_limit=0.001):
    """A contiguous pre-release suffix with camera and player position fixed.

    Estimated position and bone movement are deliberately not filters: these
    are the signals we want to measure. Stop on missing frames or pose data.
    """
    frames = history["frames"]
    sample = int(history.get("release", {}).get("sample", "-1"))
    pose = frames.get(sample, {}).get("POSE", {})
    feet = xyz(pose.get("feet"))
    if pose.get("angles") != "1" or feet is None:
        return []
    pitch, yaw = float(pose["pitch"]), float(pose["yaw"])
    result = []
    for frame in range(sample, min(frames, default=sample)-1, -1):
        row = frames.get(frame, {})
        p = row.get("POSE", {})
        pos = xyz(p.get("feet"))
        if p.get("angles") != "1" or pos is None or "RESULT" not in row:
            break
        dyaw = abs((float(p["yaw"])-yaw+180) % 360-180)
        if abs(float(p["pitch"])-pitch)>angle_limit or dyaw>angle_limit or math.dist(feet,pos)>feet_limit:
            break
        result.append(row)
    return result[::-1]


DEFAULT_SETTLE_FRAMES = 15
CONFIDENCE_ORDER = ("7/7", "strong", "uncertain", "mixed")


def settled_stationary_suffix(history, settle_frames=DEFAULT_SETTLE_FRAMES):
    """Discard the initial settling period; require three remaining frames."""
    rows = stationary_suffix(history)[settle_frames:]
    return rows if len(rows) >= 3 else []


def confidence_history_key(rows):
    """Known confidence levels shown after settling; unknown is coverage."""
    levels = {row["RESULT"]["confidence"] for row in rows}
    return "+".join(level for level in CONFIDENCE_ORDER if level in levels) or "unavailable"


def history_choices(rows):
    contacts = Counter(r["RESULT"]["contact"] for r in rows)
    confidence = Counter(r["RESULT"]["confidence"] for r in rows)
    known = Counter({k:v for k,v in contacts.items() if k in CLASSES})
    majority = known.most_common(2)
    most = majority[0][0] if majority and (len(majority)==1 or majority[0][1]>majority[1][1]) else None
    # Strong-vs-7/7 is not an empirically calibrated probability ranking;
    # this is a comparison strategy only. Break equal rank by recency.
    rank = {"mixed": 0, "uncertain": 1, "strong": 2, "7/7": 3}
    ranked = [(rank.get(r["RESULT"]["confidence"], -1),i,r["RESULT"]["contact"])
              for i,r in enumerate(rows) if r["RESULT"]["contact"] in CLASSES]
    highest = max(ranked)[2] if ranked else None
    # Last contiguous known streak of at least 3 frames, not a stale sample
    # from a different aiming position.
    runs = []
    for row in rows:
        contact = row["RESULT"]["contact"]
        if runs and runs[-1][0]==contact:
            runs[-1][1]+=1
        else:
            runs.append([contact,1])
    stable = next((c for c,n in reversed(runs) if c in CLASSES and n>=3),None)
    return contacts,confidence,most,highest,stable


def report_history(sessions, settle_frames=DEFAULT_SETTLE_FRAMES):
    strategies = defaultdict(list)
    combinations = defaultdict(list)
    reasons = Counter()
    trials = 0
    short = 0
    unknown_history = 0
    for shots in sessions:
        for shot in shots.values():
            actual = shot.get("OBSERVED",{}).get("contact")
            if actual not in CLASSES or "END" not in shot or "ABORT" in shot:
                continue
            pred = setup_prediction(shots,shot)
            if pred is None:
                continue
            setup = shots[int(shot["START"]["previous"])]
            history = setup.get("HISTORY")
            if not history:
                short+=1
                continue
            rows = settled_stationary_suffix(history, settle_frames)
            if not rows:
                short+=1
                continue
            trials+=1
            contacts,confidence,most,highest,stable=history_choices(rows)
            # Score the actual forecast recorded at release, once per trial.
            last=pred.get("contact")
            for name,value in (("last",last),("most frequent",most),("highest confidence",highest),("last stable (3+ frames)",stable)):
                strategies[name].append((value,actual,CLASSES))
            levels=confidence_history_key(rows)
            combinations[levels].append((last,actual,CLASSES))
            unknown_history += "unavailable" in confidence
            reasons.update(r["RESULT"].get("reason","missing") for r in rows)
            estimates=[xyz(r["POSE"].get("estimate")) for r in rows]
            estimates=[e for e in estimates if e is not None]
            movement=max((math.dist(e,estimates[-1]) for e in estimates),default=0)
            print(f"  setup {setup['START']['id']} -> activation {shot['START']['id']}: {len(rows)} stationary frames; actual={actual}; contacts={dict(contacts)} confidence={dict(confidence)} estimator drift={movement*100:.2f} cm")
    if trials or short:
        print(f"Aim history: {trials} settled stationary suffixes (discard first {settle_frames} frames; >=3 remaining; 0.02 deg, 1 mm tolerances); {short} too short/missing")
        print(f"  Trials with unavailable confidence after settling: {unknown_history} (not a confidence category)")
        for name,rows in strategies.items():
            report("  "+name,rows)
        for levels,rows in sorted(combinations.items()):
            report("  Last prediction with confidence history "+levels,rows)
        print("  Query acceptance reasons:",dict(reasons))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("logs", nargs="+", type=Path)
    parser.add_argument("--settle-frames", type=int, default=DEFAULT_SETTLE_FRAMES,
                        help="stationary frames to discard before confidence-history grouping (default: 15)")
    args = parser.parse_args()
    if args.settle_frames < 0:
        parser.error("--settle-frames must be nonnegative")
    sessions = [session for path in args.logs for session in parse(path)]
    data = collect(sessions)
    presence, display, predictions, confidence, stats, paths, auto_display, auto_predictor = data
    print("Trial counts:", dict(stats))
    report("HSS presence display", presence)
    report("Held contact display", display)
    report("Pre-fire predictor", predictions)
    for name, rows in sorted(confidence.items()):
        report(f"  Confidence {name}", rows)
    print("Unmarked shots with detected HSS (not scored above):", dict(paths))
    print("Automatic binary check (detector said HSS held; not independent presence evidence):")
    report("  Held contact vs first flight state", auto_display)
    report("  Pre-fire forecast vs first flight state", auto_predictor)
    report_history(sessions, args.settle_frames)


if __name__ == "__main__":
    main()
