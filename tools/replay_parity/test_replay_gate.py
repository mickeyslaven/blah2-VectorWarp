import copy
import json
from pathlib import Path
import tempfile
import unittest

from replay_gate import decision_compare, detection_match, load, main, strict_compare, validate_coverage


LIMITS = {
    "detection": (0.75, 1.25),
    "association": (0.5, 0.5),
    "track": (0.5, 0.5, 0.5),
}
ZERO = {group: (0,) * len(values) for group, values in LIMITS.items()}


def report(pub=1, lane="lane-A"):
    return {
        "epoch": 1, "pub": pub, "first": 10 * (pub - 1), "lane": lane,
        "dets_count": 2, "fresh": 1, "coast": 0, "coh_resets": 0, "coh_cancels": 0,
        "ccr_db": 1.0, "seca_db": 0.0, "atsc": "atsc_remodulation",
        "dets": [
            {"d": 1, "f": doppler, "s": 3, "ev": {"e": 1, "n": pub, "dp": 1, "b": 0, "sq": [pub]}}
            for doppler in (10, 20)
        ],
        "tracks": [
            {"id": f"{i:04X}", "st": "ACTIVE", "src": "detector", "n_assoc": 3, "acc_est": 1,
             "d": 1, "f": doppler, "acc": 0} for i, doppler in enumerate((10, 20))
        ],
    }


def replay(*reports):
    return {(row["epoch"], row["first"], row["pub"], row["lane"]): row for row in reports}


class CompareTest(unittest.TestCase):
    def test_equal_count_association_swap(self):
        reference = report()
        candidate = copy.deepcopy(reference)
        candidate["tracks"][0]["f"], candidate["tracks"][1]["f"] = 20, 10
        result = decision_compare(replay(reference), replay(candidate), LIMITS)
        self.assertEqual(result["violations"], {"association_doppler": 2, "track_doppler": 2})
        self.assertEqual(result["max_abs_delta"]["association_doppler"], 10)
        self.assertEqual(strict_compare(replay(reference), replay(candidate))["changed_track_signature"], 0)

    def test_reordered_decisions_and_telemetry(self):
        reference = report()
        candidate = copy.deepcopy(reference)
        candidate["dets"].reverse()
        candidate["tracks"].reverse()
        candidate["ccr_db"] = 2
        self.assertTrue(decision_compare(replay(reference), replay(candidate), ZERO)["passed"])
        self.assertEqual(strict_compare(replay(reference), replay(candidate))["changed_payload"], 1)

    def test_preserves_evidence(self):
        reference = report()
        candidate = copy.deepcopy(reference)
        candidate["dets"][0]["ev"]["b"] = 1
        result = decision_compare(replay(reference), replay(candidate), LIMITS)
        self.assertEqual(result["violations"], {"unmatched_detection": 2})

    def test_one_to_one_matching_can_reassign_earlier_choice(self):
        left = report()["dets"]
        right = copy.deepcopy(left)
        left[0]["f"], left[1]["f"] = 10, 9
        right[0]["f"], right[1]["f"] = 9.5, 11
        self.assertEqual(detection_match(left, right, (0, 1))[0], {0: 1, 1: 0})
        right[1]["f"] = 20
        self.assertEqual(len(detection_match(left, right, (0, 1))[0]), 1)

    def test_status_ids_and_coast_prediction(self):
        reference = report()
        candidate = copy.deepcopy(reference)
        reference["tracks"][0]["src"] = candidate["tracks"][0]["src"] = "coast"
        candidate["tracks"][0].update({"st": "COASTING", "acc": 2, "n_assoc": 4})
        candidate["tracks"][1]["id"] = "0002"
        result = decision_compare(replay(reference), replay(candidate), LIMITS)
        self.assertEqual(result["violations"], {
            "unmatched_track_id": 2, "track_st": 1, "track_n_assoc": 1, "track_acceleration": 1,
        })

    def test_alignment_is_exact(self):
        with self.assertRaisesRegex(ValueError, "different epoch/sample/publication/lane keys"):
            decision_compare(replay(report()), replay(report(lane="lane-B")), LIMITS)

    def test_shared_gaps_and_lane_holes(self):
        with self.assertRaisesRegex(ValueError, "gap"):
            validate_coverage(replay(report(), report(3)), None, 10)
        with self.assertRaisesRegex(ValueError, "gap"):
            shifted_sample = report(2)
            shifted_sample["first"] = 20
            validate_coverage(replay(report(), shifted_sample), None, 10)
        with self.assertRaisesRegex(ValueError, "incomplete"):
            validate_coverage(replay(report(), report(lane="lane-B"), report(2)), None, 10)


class LoadTest(unittest.TestCase):
    def expect_error(self, contents, pattern, reports=1):
        with tempfile.TemporaryDirectory(dir=Path(__file__).resolve().parent) as temp:
            path = Path(temp, "replay.jsonl")
            path.write_text(contents, encoding="utf-8")
            with self.assertRaisesRegex(ValueError, pattern):
                load(path, reports)

    def test_empty_malformed_duplicate_and_nonfinite(self):
        valid = json.dumps(report()) + "\n"
        self.expect_error("", "got 0")
        self.expect_error("not json\n", "Expecting value")
        self.expect_error(valid * 2, "duplicate report", reports=2)
        self.expect_error(valid.replace('"pub": 1', '"pub": 1, "pub": 1'), "duplicate JSON field")
        self.expect_error(valid.replace('"ccr_db": 1.0', '"ccr_db": 1e1000'), "nonfinite")
        self.expect_error(valid.replace('"dets_count": 2', '"dets_count": true'), "invalid report counter")

    def test_duplicate_detections_and_tracks(self):
        value = report()
        value["dets"][1] = copy.deepcopy(value["dets"][0])
        self.expect_error(json.dumps(value), "duplicate detection")
        value = report()
        value["tracks"][1]["id"] = value["tracks"][0]["id"]
        self.expect_error(json.dumps(value), "duplicate track")

    def test_requires_explicit_decision_limits(self):
        from contextlib import redirect_stderr
        from io import StringIO

        output = StringIO()
        with redirect_stderr(output), self.assertRaises(SystemExit) as failure:
            main(["a", "b", "--reports", "1", "--mode", "decision"])
        self.assertEqual(failure.exception.code, 2)
        self.assertIn("--detection-delay", output.getvalue())


if __name__ == "__main__":
    unittest.main()
