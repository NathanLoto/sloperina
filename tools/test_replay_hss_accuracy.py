"""Exercise scoring without relying on emulator state or historical logs."""
import tempfile
import unittest
from pathlib import Path

from replay_hss_accuracy import collect, parse, score, stationary_suffix, history_choices, settled_stationary_suffix, confidence_history_key


class AccuracyReplayTest(unittest.TestCase):
    def test_matching_coverage_and_sessions(self):
        lines = ["ENABLED"]

        def shot(i, previous, held, report, actual=None, predicted="unavailable",
                 confidence="unavailable", map_name="DMT", complete=True):
            lines.extend([
                f"START id={i} previous={previous} weapon=hookshot mode=hit held={held} contact={report} statusShown=1 predictorShown=1",
                f"HUD id={i} held={held} contact={report}",
                f"MAP id={i} map={map_name}",
                f"PREDICT id={i} contact={predicted} confidence={confidence}",
            ])
            if complete:
                lines.append(f"END id={i} path=normal_flight held=no")
                if actual:
                    lines.append(f"OBSERVED id={i} contact={actual}")

        shot(1, 0, "no", "unknown", predicted="clank", confidence="7/7")
        shot(2, 1, "yes", "hookable", "clank")
        shot(3, 2, "no", "unknown", predicted="no", confidence="uncertain")
        shot(4, 3, "no", "unknown", "no")  # missed presence detection
        shot(5, 4, "no", "unknown", "not_hss")
        shot(6, 5, "no", "unknown", predicted="hookable", confidence="strong")
        shot(7, 6, "yes", "hookable", "hookable", map_name="DMC")
        shot(8, 7, "yes", "clank", "discard")
        shot(9, 8, "yes", "no", complete=False)
        lines.append("ABORT id=9 reason=read_failed")
        lines.append("ENABLED")  # IDs may start over in a new session.
        shot(1, 0, "no", "unknown", predicted="unknown")
        shot(2, 1, "yes", "no", "no")
        with tempfile.TemporaryDirectory() as d:
            path = Path(d) / "log.txt"
            path.write_text("\n".join("[0 f1] HSS accuracy: " + line for line in lines))
            presence, display, prediction, confidence, stats, _, auto_display, auto_predictor = collect(parse(path))
        self.assertEqual(score(presence)[:3], (5, 5, 4))
        self.assertEqual(score(display)[:3], (4, 3, 2))
        self.assertEqual(score(prediction)[:3], (3, 2, 2))
        self.assertEqual(score(confidence["7/7"])[:3], (1, 1, 1))
        self.assertEqual(stats["discarded"], 1)
        self.assertEqual(stats["incomplete"], 1)
        self.assertEqual(stats["no_setup"], 1)
        self.assertEqual(score(auto_display)[:3], (3, 3, 1))
        self.assertEqual(score(auto_predictor)[:3], (2, 1, 1))

    def test_history_pairing_and_stationary_suffix(self):
        lines=["HSS accuracy: ENABLED","HSS history: BEGIN id=1 frame=10"]
        for frame, yaw, label, confidence in [
            (10, 10, "no", "strong"),
            (11, 359.999, "hookable", "7/7"),
            (12, 0.001, "hookable", "uncertain"),
            (13, 0.000, "clank", "mixed"),
        ]:
            lines.extend([
                f"HSS history: POSE id=1 frame={frame} angles=1 pitch=15 yaw={yaw} feet=1,2,3 estimate=1,2.0{frame},3",
                f"HSS history: RESULT id=1 frame={frame} contact={label} confidence={confidence} reason=accepted",
            ])
        lines.extend(["HSS history: RELEASE id=1 frame=14 sample=13",
                      "HSS accuracy: START id=1 history=1 frame=14",
                      "HSS accuracy: END id=1 frame=15",
                      "HSS accuracy: START id=2 history=1 frame=16"])
        with tempfile.TemporaryDirectory() as d:
            path=Path(d)/"log.txt"
            path.write_text("\n".join(lines))
            shots=parse(path)[0]
        rows=stationary_suffix(shots[1]["HISTORY"])
        self.assertEqual(len(rows),3)
        self.assertNotIn("HISTORY",shots[2])
        contacts,confidence,most,highest,stable=history_choices(rows)
        self.assertEqual(contacts,{"hookable":2,"clank":1})
        self.assertEqual(len(confidence),3)
        self.assertEqual(most,"hookable")
        self.assertEqual(highest,"hookable")
        self.assertIsNone(stable)


    def test_settled_confidence_history(self):
        rows = {}
        for i in range(20):
            # A different angle just before the stationary suffix must stop it.
            rows[i] = {
                "POSE": {"angles": "1", "pitch": "1" if i == 0 else "2",
                         "yaw": "10", "feet": "1,2,3", "estimate": "1,2,3"},
                "RESULT": {"contact": "hookable", "confidence":
                           "strong" if i < 16 else
                           ["7/7", "uncertain", "unavailable", "7/7"][i-16]},
            }
        history = {"frames": rows, "release": {"sample": "19"}}
        self.assertEqual(len(stationary_suffix(history)), 19)
        settled = settled_stationary_suffix(history)
        self.assertEqual(len(settled), 4)
        self.assertEqual(confidence_history_key(settled), "7/7+uncertain")
        self.assertEqual(settled_stationary_suffix(history, 17), [])
        self.assertEqual(confidence_history_key(rows[i] for i in (18,)), "unavailable")


if __name__ == "__main__":
    unittest.main()
