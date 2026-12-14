# VectorWarp paired replay gate

Compare two local JSONL exports from a controlled civilian replay. Pair the recording, start, clocks, settings, worker count, publication count and input drain before running the gate. The reports alone cannot verify those properties. Python 3.9+ and the standard library are sufficient. The tool reads the two exports and uses no ADS-B data.

```sh
python3 replay_gate.py reference.jsonl candidate.jsonl --reports 120
```

Strict mode is the default. It retains the previous parsed-payload equality rule and diagnostic counters. Report order, JSON object-key order and formatting are immaterial. Detection and track list order matters. Both modes reject duplicate keys, duplicate report lanes, duplicate track IDs, repeated detection coordinates with identical evidence, nonfinite numbers and incomplete or malformed exports. They require contiguous epochs and publications, the same lane set on every publication, and a common, regularly advancing first sample per epoch. Pass `--lanes` and `--sample-step` to check these against the replay configuration. The expected report count is required. A jointly shifted or otherwise incorrect input slice can still have a valid layout.

```sh
python3 replay_gate.py reference.jsonl candidate.jsonl --reports 120 \
  --mode decision --sample-step 15360000 \
  --lanes KDKA-RF25 WOSC-RF26 WTAE-RF27 WPCB-RF28 WWAT-RF29 \
  --detection-delay .75 --detection-doppler 1.25 \
  --association-delay .75 --association-doppler 1.25 \
  --track-delay .75 --track-doppler 1.25 --track-acceleration 0
```

Decision mode requires all seven inclusive absolute tolerances. Delay is in exported bins, Doppler is in Hz and acceleration uses the units of the exported `acc` field. The gate pairs detections using maximum one-to-one matching over positions and exact evidence, including the ordered sequence list. It compares track identity, status, source, association count and acceleration-estimation flag exactly. It checks detector-sourced track positions against the association limits and every shared track position and acceleration against the trajectory limits, including coasts. The export gives detector-sourced track positions without explicit detection IDs, so the gate compares the position directly. It also checks report counters and the ATSC path label. Detection score, CCR and sparse-ECA metrics serve as strict-mode telemetry. Additional fields must agree in decision mode.

The JSON output gives violation counts, bounded examples for each violation, maximum observed track and association deltas, and the tolerances applied. `--examples` sets the per-category example limit. Exit 0 means agreement under the chosen mode, 1 means disagreement, and 2 means invalid or unaligned inputs. The example uses the published investigation's detection window and applies those same position limits to track fields as an illustrative policy, with exact acceleration. These limits have no release qualification.

Run the standalone tests with `python3 -B -m unittest -v`. The saved-run receipt records both modes on the five replay pairs. Both same-device pairs pass both modes. CPU versus RTX misses two GPU detections, CPU versus Strix misses three, and RTX versus Strix misses one. Both CPU comparisons also flag detector-sourced association shifts and subsequent trajectory changes. A standalone test swaps the detection positions assigned to two track IDs while preserving their counts and signatures.
