#!/usr/bin/env python3
"""Compare two saved VectorWarp replay exports using strict or decision parity."""

import argparse
from collections import Counter, defaultdict, deque
import json
import math
from pathlib import Path


COUNTERS = ("dets_count", "fresh", "coast", "coh_resets", "coh_cancels")
TRACK_FLAGS = ("st", "src", "n_assoc", "acc_est")
DECISION_LIMITS = {
    "detection": ("delay", "doppler"),
    "association": ("delay", "doppler"),
    "track": ("delay", "doppler", "acceleration"),
}
DET_FIELDS = {"d", "f", "s", "ev"}
TRACK_FIELDS = {"id", "d", "f", "acc", *TRACK_FLAGS}
REPORT_FIELDS = {"epoch", "pub", "first", "lane", "dets", "tracks",
                 "atsc", "ccr_db", "seca_db", *COUNTERS}


def parse_object(pairs):
    result = {}
    for name, value in pairs:
        if name in result:
            raise ValueError(f"duplicate JSON field {name}")
        result[name] = value
    return result


def number(value):
    return type(value) in (int, float) and math.isfinite(value)


def integer(value, minimum=0):
    return type(value) is int and value >= minimum


def label(value):
    return isinstance(value, str) and bool(value.strip())


def validate_finite(value):
    if isinstance(value, dict):
        for item in value.values():
            validate_finite(item)
    elif isinstance(value, list):
        for item in value:
            validate_finite(item)
    elif type(value) in (int, float) and not number(value):
        raise ValueError("nonfinite number")


def validate_report(row):
    if not isinstance(row, dict):
        raise ValueError("expected a report object")
    epoch, first, pub, lane = (row[key] for key in ("epoch", "first", "pub", "lane"))
    if not (integer(epoch) and integer(first) and integer(pub) and label(lane)):
        raise ValueError("invalid epoch/sample/publication/lane key")
    if not all(integer(row[key]) for key in COUNTERS):
        raise ValueError("invalid report counter")
    if not all(number(row[key]) for key in ("ccr_db", "seca_db")) or not label(row["atsc"]):
        raise ValueError("invalid report telemetry")
    if not isinstance(row["dets"], list) or row["dets_count"] != len(row["dets"]):
        raise ValueError("detection count does not match detection list")
    if not isinstance(row["tracks"], list):
        raise ValueError("invalid track list")
    seen_detections = set()
    for detection in row["dets"]:
        if not isinstance(detection, dict) or not all(number(detection[key]) for key in ("d", "f", "s")):
            raise ValueError("invalid detection coordinates or score")
        evidence = detection["ev"]
        if (not isinstance(evidence, dict) or not all(integer(evidence[key]) for key in ("e", "n", "b"))
                or not integer(evidence["dp"], 1) or not isinstance(evidence["sq"], list)
                or len(evidence["sq"]) != evidence["dp"]
                or not all(integer(sequence) for sequence in evidence["sq"])
                or len(set(evidence["sq"])) != len(evidence["sq"])):
            raise ValueError("invalid detection evidence")
        key = (detection["d"], detection["f"], json.dumps(evidence, sort_keys=True))
        if key in seen_detections:
            raise ValueError("duplicate detection coordinates and evidence")
        seen_detections.add(key)
    seen_ids = set()
    for track in row["tracks"]:
        if (not isinstance(track, dict) or not label(track["id"]) or not label(track["st"])
                or track["src"] not in ("detector", "coast") or not integer(track["n_assoc"])
                or not integer(track["acc_est"]) or track["acc_est"] not in (0, 1)
                or not all(number(track[key]) for key in ("d", "f", "acc"))):
            raise ValueError("invalid track")
        if track["id"] in seen_ids:
            raise ValueError(f"duplicate track ID {track['id']}")
        seen_ids.add(track["id"])
    return epoch, first, pub, lane


def validate_coverage(rows, lanes, sample_step):
    publications = defaultdict(lambda: defaultdict(dict))
    for epoch, first, pub, lane in rows:
        snapshot = publications[epoch][pub]
        if lane in snapshot:
            raise ValueError(f"duplicate lane {lane} at epoch {epoch}, publication {pub}")
        snapshot[lane] = first

    expected_lanes = set(lanes) if lanes else next(iter(next(iter(publications.values())).values())).keys()
    previous_epoch = None
    for epoch, snapshots in sorted(publications.items()):
        if previous_epoch is not None and epoch != previous_epoch + 1:
            raise ValueError(f"epoch gap before {epoch}")
        previous_epoch = epoch
        previous_pub = previous_sample = None
        stride = sample_step
        for pub, snapshot in sorted(snapshots.items()):
            if expected_lanes != snapshot.keys() or len(set(snapshot.values())) != 1:
                raise ValueError(f"incomplete or misaligned lanes at epoch {epoch}, publication {pub}")
            first = next(iter(snapshot.values()))
            if previous_pub is not None:
                step = first - previous_sample
                if stride is None:
                    stride = step
                if pub != previous_pub + 1 or step <= 0 or step != stride:
                    raise ValueError(f"publication or sample gap before epoch {epoch}, publication {pub}")
            previous_pub, previous_sample = pub, first


def load(path, expected, lanes=None, sample_step=None):
    rows = {}
    with Path(path).open(encoding="utf-8") as stream:
        for line_number, line in enumerate(stream, 1):
            try:
                row = json.loads(line, object_pairs_hook=parse_object)
                validate_finite(row)
                key = validate_report(row)
                if key in rows:
                    raise ValueError(f"duplicate report {key}")
                rows[key] = row
            except (ValueError, KeyError, OverflowError, RecursionError) as exc:
                raise ValueError(f"{path}:{line_number}: {exc}") from exc
    if not rows or len(rows) != expected:
        raise ValueError(f"{path}: expected {expected} reports, got {len(rows)}")
    try:
        validate_coverage(rows, lanes, sample_step)
    except ValueError as exc:
        raise ValueError(f"{path}: {exc}") from exc
    return rows


def aligned(left, right):
    if left.keys() != right.keys():
        raise ValueError("different epoch/sample/publication/lane keys")
    return sorted(left, key=lambda key: (key[0], key[2], key[3], key[1]))


def signature(report):
    return sorted(tuple(t[key] for key in ("id", *TRACK_FLAGS)) for t in report["tracks"])


def strict_compare(left, right):
    result = Counter()
    for key in aligned(left, right):
        a, b = left[key], right[key]
        result["reports"] += 1
        result["changed_payload"] += a != b
        result["detection_count"] += a["dets_count"] != b["dets_count"]
        result["changed_detection_list"] += a["dets"] != b["dets"]
        result["changed_evidence"] += [d["ev"] for d in a["dets"]] != [d["ev"] for d in b["dets"]]
        result["changed_tracks"] += a["tracks"] != b["tracks"]
        result["changed_track_signature"] += signature(a) != signature(b)
        result["changed_fresh_or_coast"] += (a["fresh"], a["coast"]) != (b["fresh"], b["coast"])
        result["changed_resets_or_cancels"] += (
            (a["coh_resets"], a["coh_cancels"]) != (b["coh_resets"], b["coh_cancels"])
        )
    return dict(result)


def extra_fields(obj, known):
    return {key: value for key, value in obj.items() if key not in known}


def maximum_matching(edges):
    """Find a maximum bipartite matching via iterative augmenting paths."""
    left_match, right_match = {}, {}
    for start in range(len(edges)):
        queue = deque([start])
        seen_left = {start}
        parent = {}
        while queue:
            left = queue.popleft()
            for right in edges[left]:
                if right in parent:
                    continue
                parent[right] = left
                if right not in right_match:
                    while right is not None:
                        left = parent[right]
                        previous = left_match.get(left)
                        left_match[left] = right
                        right_match[right] = left
                        right = previous
                    queue.clear()
                    break
                matched_left = right_match[right]
                if matched_left not in seen_left:
                    seen_left.add(matched_left)
                    queue.append(matched_left)
    return left_match, right_match


def detection_match(left, right, limits):
    edges = [
        [j for j, b in enumerate(right)
         if abs(a["d"] - b["d"]) <= limits[0] and abs(a["f"] - b["f"]) <= limits[1]
         and a["ev"] == b["ev"] and extra_fields(a, DET_FIELDS) == extra_fields(b, DET_FIELDS)]
        for a in left
    ]
    return maximum_matching(edges)


def decision_compare(left, right, limits, example_limit=3):
    keys = aligned(left, right)
    counts = Counter()
    examples = defaultdict(list)
    maxima = {}

    def record(kind, key, detail):
        counts[kind] += 1
        if len(examples[kind]) < example_limit:
            epoch, first, pub, lane = key
            examples[kind].append(dict(epoch=epoch, first=first, pub=pub, lane=lane, **detail))

    def compare_position(kind, key, a, b, fields):
        for field, name, limit in zip(fields, DECISION_LIMITS[kind], limits[kind]):
            delta = abs(a[field] - b[field])
            metric = f"{kind}_{name}"
            maxima[metric] = max(maxima.get(metric, 0), delta)
            if delta > limit:
                record(metric, key, dict(track_id=a["id"], reference=a[field], candidate=b[field]))

    for key in keys:
        a, b = left[key], right[key]
        for field in (*COUNTERS, "atsc"):
            if a[field] != b[field]:
                record(field, key, dict(reference=a[field], candidate=b[field]))
        if extra_fields(a, REPORT_FIELDS) != extra_fields(b, REPORT_FIELDS):
            record("report_extra_fields", key, {})
        left_match, right_match = detection_match(a["dets"], b["dets"], limits["detection"])
        for side, detections, matches in (
            ("reference", a["dets"], left_match), ("candidate", b["dets"], right_match)
        ):
            for index, detection in enumerate(detections):
                if index not in matches:
                    record("unmatched_detection", key, dict(side=side, detection=detection))

        tracks_a, tracks_b = ({t["id"]: t for t in report["tracks"]} for report in (a, b))
        if len(tracks_a) != len(tracks_b):
            record("track_count", key, dict(reference=len(tracks_a), candidate=len(tracks_b)))
        for side, missing in (("reference", tracks_a.keys() - tracks_b.keys()),
                              ("candidate", tracks_b.keys() - tracks_a.keys())):
            for track_id in sorted(missing):
                record("unmatched_track_id", key, dict(side=side, track_id=track_id))
        for track_id in sorted(tracks_a.keys() & tracks_b.keys()):
            x, y = tracks_a[track_id], tracks_b[track_id]
            for field in TRACK_FLAGS:
                if x[field] != y[field]:
                    record(f"track_{field}", key, dict(track_id=track_id, reference=x[field], candidate=y[field]))
            if extra_fields(x, TRACK_FIELDS) != extra_fields(y, TRACK_FIELDS):
                record("track_extra_fields", key, dict(track_id=track_id))
            if x["src"] == y["src"] == "detector":
                compare_position("association", key, x, y, ("d", "f"))
            compare_position("track", key, x, y, ("d", "f", "acc"))

    return {
        "reports": len(keys),
        "passed": not counts,
        "violations": dict(counts),
        "examples": dict(examples),
        "max_abs_delta": {field: value if math.isfinite(value) else None for field, value in maxima.items()},
        "tolerances": {f"{group}_{name}": limit
                       for group, names in DECISION_LIMITS.items()
                       for name, limit in zip(names, limits[group])},
    }


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("reference")
    parser.add_argument("candidate")
    parser.add_argument("--reports", type=int, required=True)
    parser.add_argument("--mode", choices=("strict", "decision"), default="strict")
    parser.add_argument("--lanes", nargs="+", metavar="LANE")
    parser.add_argument("--sample-step", type=int)
    parser.add_argument("--examples", type=int, default=3)
    for group, names in DECISION_LIMITS.items():
        for name in names:
            parser.add_argument(f"--{group}-{name}", type=float)
    args = parser.parse_args(argv)
    if args.reports <= 0 or args.examples < 0 or (args.sample_step is not None and args.sample_step <= 0):
        parser.error("--reports and --sample-step must be positive and --examples nonnegative")
    if args.lanes and len(set(args.lanes)) != len(args.lanes):
        parser.error("--lanes must contain distinct names")
    limits = {group: tuple(getattr(args, f"{group}_{name}") for name in names)
              for group, names in DECISION_LIMITS.items()}
    for group, values in limits.items():
        for name, value in zip(DECISION_LIMITS[group], values):
            flag = f"--{group}-{name}"
            if args.mode == "decision":
                if value is None or not math.isfinite(value) or value < 0:
                    parser.error(f"decision mode requires a finite nonnegative {flag}")
            elif value is not None:
                parser.error(f"{flag} applies only to decision mode")
    try:
        a, b = (load(path, args.reports, args.lanes, args.sample_step) for path in (args.reference, args.candidate))
        if args.mode == "strict":
            result = strict_compare(a, b)
            passed = result["changed_payload"] == 0
        else:
            result = decision_compare(a, b, limits, args.examples)
            passed = result["passed"]
    except (OSError, ValueError) as exc:
        print(json.dumps({"error": str(exc)}, sort_keys=True))
        return 2
    print(json.dumps(result, sort_keys=True, allow_nan=False))
    return 0 if passed else 1


if __name__ == "__main__":
    raise SystemExit(main())
