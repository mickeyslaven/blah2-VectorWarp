# Bearing and bistatic geolocation

VectorWarp can publish an opt-in bearing product when the GPU-resident coherent
beam bank and tracker are active. The ordinary map, detection, tracker, and
Retina payloads are unchanged. Bearing has its own TCP stream and API endpoints.

## Data path

For every accepted delay/Doppler cell, the coherent bank retains the winning
coarse beam used by tracker association. The bearing-only candidate scan then
retains three aperture-separated lobes and their quantized relative powers in
each tracker observation. Temporal publication accumulates all three rather
than pretending that different single-frame winners are the only ambiguity.
The additional work is candidate-only; it does not add another whole-map DSP
pass or alter CFAR scores, legacy track JSON, or Retina output. As with the
legacy refined winner, it participates in association only when the optional
tracker `beam_tolerance` is configured. Association compares every retained
lobe on both observations, so a temporarily wrong primary lobe does not discard
an otherwise valid range/Doppler track.

`coherent_beam_bank` preserves the calibrated conventional scorer.
`covariance_mvdr` builds a complex spatial covariance from a configurable
delay/Doppler training ring around each candidate, diagonally loads and inverts
that covariance on the GPU, and applies a normalized adaptive matched filter to
the same calibrated manifold. The guard excludes the target neighborhood. If a
candidate covariance is singular, that candidate safely falls back to the
conventional score instead of failing the radar frame.

When `max_rate_deg_s` is positive, the publisher runs a multi-hypothesis path
search through the retained lobes and rejects inter-frame jumps faster than the
configured aircraft angular-rate limit. It reports the selected path's bearing
rate and keeps unresolved alternatives visible. A zero value preserves the
legacy temporal histogram exactly.

The publisher reports the circular temporal mean in true-north coordinates,
the current fine-beam bearing, peak separation, circular concentration, sample
count, angular uncertainty, and up to three persistent candidate lobes. It sets
`resolved: true` only after the configured sample minimum and conservative
consistency, uncertainty, and peak-separation gates pass.

When the tracker persistent-clutter option is enabled, the bearing record also
contains `stationary_clutter` and `publishable`. A history must stay within 1.5
delay and Doppler bins for the configured persistence interval before it is
classified as stationary. The raw `/api/bearing` and `/api/locations` records
remain available for diagnosis, but stationary records are never marked
resolved and `/display/locations` (which defaults to **`Fusion / All`** across
all federated nodes and channels) hides them by default. Add
`?showStationary=1` to inspect them.

The nominal fine scan spacing is not physical accuracy. Aperture size,
multipath, sidelobes, calibration error, and target geometry can make the real
uncertainty much wider. Consumers must honor `resolved` and `uncertainty_deg`.

## Geolocation

`/api/locations` intersects each radar-only bearing candidate with its bistatic
delay surface. For receiver-to-transmitter baseline `d`, excess path `rho`, and
angle `theta` between the transmitter bearing and candidate target bearing:

```text
r = rho (2 d + rho) / (2 (d + rho - d cos(theta)))
```

Resolved results include a point and an uncertainty corridor obtained from the
bearing limits. Uncertainty is never allowed below an aperture-derived
half-power half-width: the 4x fine scan locates a beam maximum but is not treated
as the array's physical angular resolution. Unresolved results include candidate
points only. The map keeps the full delay ellipse visible to distinguish
delay-only evidence from a bearing-constrained estimate.

The API also retains a short, radar-only hypothesis history for each track.
As the aircraft moves, every candidate bearing intersects a different delay
ellipse; a dynamic-programming pass favors paths with physically plausible
ground speed and acceleration. The diagnostic `estimate` therefore improves
across scans in the same way that changing geometry improves a mobile direction
finder, except here the target supplies the motion while both radar sites stay
fixed. This smoother never upgrades an unresolved radar bearing to a strict
`location`; it reports `geometry_consistent_samples` and leaves alternatives
available for diagnosis.

ADS-B is not an inference input. It may be displayed after the radar result for
validation, but cannot select a lobe, improve consistency, resolve a point, or
change geometry acceptance.

`min_peak_separation_db` is the minimum temporal power margin between
the winning lobe and the strongest aperture-separated alternative. The default
3 dB requires the winning lobe to carry at least twice the alternative's power;
weaker margins remain useful candidate bearings but are not labelled resolved.

## Configuration

Bearing is disabled by default. Enabling it requires GPU-resident coherent
tracking, a separate port, and operator-confirmed cable mapping, element
geometry, and true-north orientation (`/display/locations` itself remains usable
without bearing and defaults to **`Fusion / All`** across all federated nodes
and channels):

```yaml
process:
  bearing:
    enable: true
    method: covariance_mvdr       # coherent_beam_bank remains the default
    reference_anchor: live_eigenbeam # fixed_site or fixed_site_projected
    scan_beams: 60                # surveillance-beam multiple, at most 127
    guard_radius: 1
    training_radius: 3
    diagonal_loading: 0.01
    max_rate_deg_s: 20            # 0 keeps legacy histogram selection
    manifold_file: /etc/vectorwarp/bearing-manifold.json # optional
    channel_mapping: [0, 1, 2, 3, 4] # optional bearing-only permutation
    min_consistent: 3
    min_peak_separation_db: 3
network:
  ports:
    bearing: 3004
```

The array record must set `mapping_confirmed`, `geometry_confirmed`, and
`orientation_confirmed` to `true`, define `x_axis_bearing_deg_true`, and retain
the measured DAQ-to-element positions. Changing frequency, receiver mapping,
array geometry, or reference synthesis invalidates those confirmations.

`channel_mapping` maps each logical surveillance-map slot to a physical regular-
polygon element index. It must be a complete permutation. It affects only the
bearing refinement manifold, making suspected cable/order mappings safe to
compare while the established detection and Retina paths remain fixed.

`reference_anchor` controls only the fine bearing refinement bank. The default,
`live_eigenbeam`, preserves the adaptive reference response. `fixed_site` uses
the measured manifold response at the configured direct-path angle, or the
ideal array response when no measured manifold is loaded. `fixed_site_projected`
is an opt-in experimental five-channel GPU-resident variant using an ideal
covariance bearing bank with zero direct null and no measured bearing manifold.
None of these alter reference synthesis, clutter cancellation, detection maps,
tracking, or Retina publication. At 2.4 MSPS a delay sample spans about 125 m
one-way, so ordinary roof multipath cannot be isolated by selecting an earlier
delay sample; an absolute site/manifold response is the appropriate constraint.

The recorder rejects stale ADS-B truth, ambiguous delay/Doppler assignments,
and elevations above `max_elevation_deg`. A planar azimuth manifold cannot fold
near-overhead arrivals into the same steering row without biasing every bearing;
those samples remain available to the radar and tracker but are excluded from
site calibration.

`manifold_file` replaces only the bearing refinement steering vectors; the
established detection beam bank remains unchanged. It is a strict JSON file:

```json
{
  "schema": "vectorwarp-bearing-manifold-v1",
  "frequency_hz": 539000000,
  "responses": [
    [[1.0, 0.0], [0.8, 0.2], [0.7, -0.1], [0.9, 0.1], [0.8, -0.2]]
  ]
}
```

`responses` must contain exactly `scan_beams` rows in local counter-clockwise
order and one nonzero `[real, imaginary]` complex response per logical bearing
channel. The file frequency must match the capture frequency. VectorWarp ratios
each direction against the measured direct-path direction, then applies the
live Heimdall/direct-path channel calibration. This preserves drift correction
while compensating direction-dependent antenna, coupling, mounting, and roof
effects. Invalid files stop startup rather than falling back silently.

## Built-in installed-array recorder

The recorder is shared evidence infrastructure, not a combined bearing and
detection model. Each accepted v2 row contains the installed array's complex
aircraft response, local covariance/detection context, RF identity and truth
label. The bearing fitter uses direction-labelled responses to estimate DOA;
the detection fitter uses pass-balanced same-IQ responses and nuisance context
to construct and test a surveillance beam bank. They retain separate candidate
files, validation gates and activation settings. The fixed-transmitter direct
anchor is stored in a separate reference stream and is never treated as an
aircraft response.

VectorWarp can learn the response in its actual installation without a
site-specific external recorder. Collection starts automatically (`enabled: auto`)
when a live coherent array receiver (`Kraken` or experimental `Cr8`) runs
`coherent_beam_bank` or `noise_whitened_beam_bank` (not `lcmv_beam_bank`) with
`gain_control: fixed` and valid applied gain metadata, detection, confirmed
mapping/geometry/orientation, a configured `network.ports.manifold`, and ADS-B
truth; `enabled: false` remains an explicit opt-out. It publishes only the complex surveillance-channel values at accepted radar cells,
matches them to fresh aircraft from VectorWarp's configured ADS-B source, and
appends bounded, rotating JSONL. ADS-B supplies offline labels only; it never
enters detection, tracking, bearing inference, or Retina output.

The recorder requires a live (`!replay`) coherent array receiver (`Kraken` or
experimental `Cr8`), `coherent_beam_bank` or `noise_whitened_beam_bank` fusion
(not `lcmv_beam_bank`), `gain_control: fixed` with valid requested and applied
gain metadata, detection, confirmed mapping/geometry/orientation,
`network.ports.manifold`, and enabled ADS-B. Collection works on both CPU
and GPU-resident coherent processing paths:

```yaml
process:
  bearing:
    manifold_recorder:
      enabled: auto
      path: /var/lib/vectorwarp-api/calibration/manifold-samples.jsonl
      min_snr_db: 6
      min_elevation_deg: 0
      max_elevation_deg: 15
      max_delay_error_km: 0.25
      max_doppler_error_hz: 5
      max_truth_age_s: 3
      max_file_mb: 64
      max_files: 4
network:
  ports:
    manifold: 3005
```

Recorder, reference stability, and configured static model status are available
at `/api/array-calibration/status` and `/display/calibration`. The narrower
`/api/bearing/manifold-recorder` route reports recorder counters. Status
requests do not launch fitting or evaluation. A slow truth source cannot
back-pressure radar: the API retains at most the newest evidence frame while
matching or writing. Full ambiguity maps are never copied or stored.

### Offline measured-manifold workflow

The bounded recorder collects installed-array evidence. Explicit offline
commands fit separate bearing and detection models; operators select reviewed
static files through `process.bearing.manifold_file` and
`process.surveillance_fusion.manifold_file`. Frequency, sample rate, channel
mapping, geometry, and applied-gain identity remain mandatory. Legacy live
fitting and automatic-promotion settings are removed during configuration
migration.

The bearing fitter's optional `--config config.yml` evaluates complete held-out
passes against ideal steering and records coverage, median error, sector
regressions, and candidate gates. Those gates do not establish production
qualification. Production selection requires whole-pass positive and negative
replay outcomes, independent prospective evidence, and no false-track or
cadence regression. No fitting command changes configuration or restarts radar.

ADS-B labels recorded evidence and scores evaluation; live bearing, detection,
and tracking do not consume aircraft truth. Historical rows without the
current precision, applied-gain identity, or same-IQ nuisance provenance remain
diagnostic evidence and cannot qualify a measured model.

The recorder also writes `<path>.reference.jsonl` whenever the array-eigenbeam
reference analysis advances. This bounded reference log stores the coherent
fraction/gain and each channel's complex principal-eigenvector response relative
to channel 0 (or the strongest channel if channel 0 is unusable), together with
the maximum phase and amplitude step since the preceding update. It does not
alter calibration, bearing, detection, tracking, or Retina output. Use it to
distinguish time-varying interchannel drift from a stable installed-site
manifold: stable reference phase with repeatable wrong lobes points to mounting
or multipath, while phase motion correlated with bearing errors supports a
future, separately qualified correction. Site fingerprint changes archive this
log and begin a clean collection alongside the manifold samples.

When covariance MVDR is active, each accepted sample also stores the small
per-target loaded spatial covariance used by the live scorer. This is bounded by
eight channels and the already accepted sparse detections; it does not retain a
full ambiguity map. The covariance makes the installed-array wiring check a
replay of the actual complex channels and MVDR equation instead of a rotation of
the finished bearing.

The recorder fingerprints receiver/transmitter sites, frequency, sample rate,
channel mapping, and complete array geometry. A changed fingerprint archives the
previous active JSONL as `.site-previous` (within the configured file bound),
writes a new site ledger, and begins a clean collection. Samples from different
installations are therefore never silently fitted as one manifold.

Fit a bearing manifold from a single compatible evidence cohort:

```sh
node script/fit-bearing-manifold.js \
  --input /var/lib/vectorwarp-api/calibration/manifold-samples.jsonl.3 \
  --input /var/lib/vectorwarp-api/calibration/manifold-samples.jsonl.2 \
  --input /var/lib/vectorwarp-api/calibration/manifold-samples.jsonl.1 \
  --input /var/lib/vectorwarp-api/calibration/manifold-samples.jsonl \
  --output /etc/vectorwarp/bearing-manifold.json \
  --beams 60 --min-samples 20
```

The fitter removes each echo's arbitrary common complex scalar, robustly rejects
inconsistent samples, reserves holdout observations, refuses mixed site/config
fingerprints, requires useful circular coverage, and labels interpolated bins.
The live eigenbeam reference weights anchor the measured direct-path manifold
bin used by VectorWarp's drift correction. The file records coverage, elevation
range, and holdout correlation metadata. Review
those diagnostics before setting `manifold_file`; an azimuth-only model does not
erase elevation dependence or roof multipath outside the observations.

Fit a detection manifold using the configured production beam count:

```sh
node script/fit-detection-manifold.js --enable-offline-experiment \
  --input /var/lib/vectorwarp-api/calibration/manifold-samples.jsonl \
  --config /etc/vectorwarp/config.yml \
  --output /tmp/detection-candidate.json \
  --runtime-output /tmp/detection-dense-bank.json
```

An optional `--validation replay.jsonl` adds independent replay receipts.
The command limits combined inputs to 64 MiB / 20,000 rows, each output to
2 MiB, and the fit worker to 256 MiB old-generation memory and 30 seconds.
Configuration input is capped at 256 KiB. Existing outputs are refused.
Dense export requires complete beam/elevation support; a dense artifact is
replay-ready, not production-qualified. The bank hash and acquisition identity
are retained for `script/generate-detection-manifold-production-receipt.py`
and `script/evaluate-detection-manifold-replay.py`; the latter requires
`--enable-offline-experiment`. Native full-bank export and receipt validation
remain the production replay boundary.

## Offline channel-order and heading diagnostic

Run the channel-order and heading check against retained evidence:

```sh
node script/evaluate-bearing-calibration.js \
  --config /etc/vectorwarp/config.yml \
  --input /var/lib/vectorwarp-api/calibration/manifold-samples.jsonl
```

The diagnostic replays the recorded complex target vector and its local loaded
covariance through every cyclic and reflected regular-polygon channel mapping.
It reports pass-balanced median error, aircraft and azimuth-sector coverage,
the currently configured mapping, the best replay mapping, and a separate
heading-only correction. It never edits configuration or feeds ADS-B into live
bearing, detection, tracking, or Retina output.

The same offline command also scores the recorded direct-path eigenbeam against the
configured transmitter as a known-angle RF source. It reports phase residuals
for the configured mapping and heading, every regular-polygon mapping at the
configured heading, and every whole-degree heading with the configured mapping.
This closes an important observability gap in `fixed_site`: that setting builds
the bearing anchor from configured geometry, while the known-angle diagnostic
uses the independently observed eigenbeam phases. Reference amplitude imbalance,
coherence, multipath, and mapping/heading aliases remain visible, and the result
is offline evidence; it never edits configuration.

For a stronger check, the transmitter-agnostic survey CLI combines two or more
known RF sources. Each manifest source supplies its name, latitude, longitude,
frequency, and reference JSONL path; no station list or site-specific bearing is
built into VectorWarp. Sources must provide at least 10 updates, median coherence
of at least 0.8, and median inter-channel amplitude span no greater than 6 dB.

```sh
node script/evaluate-reference-survey.js \
  --config /etc/vectorwarp/config.yml \
  --manifest reference-survey.json
```

```json
{"sources":[
  {"name":"North reference","latitude":40.1,"longitude":-80.0,
   "frequency_hz":527000000,"reference":"north.reference.jsonl"},
  {"name":"East reference","latitude":40.0,"longitude":-79.9,
   "frequency_hz":485000000,"reference":"east.reference.jsonl"}
]}
```

The output ranks the configured mapping and the best forward and reverse
handedness families over every whole-degree fitted phase-axis heading. The
physical CH0/+X heading remains configuration truth: a fitted phase-axis offset
is calibration evidence, not an assertion that the array physically moved.
The tool is read-only and never applies its result.

A symmetric regular polygon has an unavoidable identifiability limit: rotating
the channel labels by one element is mathematically equivalent to changing the
array heading by one element angle. Therefore even strong replay evidence is a
review result, not proof of mislabeled cables. A known-angle RF source or a
physical one-channel-at-a-time verification is required to distinguish those
two explanations. Historical rows without the current precision and identity contract remain
diagnostic evidence; exact MVDR replay also requires recorded covariance.

When track-before-detect and `tracker.beam_tolerance` are both enabled, the
multi-CPI integrator also requires coarse-angle consistency along each
delay/Doppler motion trajectory. This is joint delay-Doppler-angle TBD; omitting
`beam_tolerance` retains the prior delay/Doppler-only integrator.

## Interfaces and compatibility

- `/api/tracker` remains the legacy tracker schema.
- `/api/bearing` exposes radar-only temporal bearing evidence.
- `/api/array-calibration/status` reports bounded recorder/reference status and static model paths.
- `/api/locations` adds bistatic candidate points and uncertainty corridors.
- `/display/locations` defaults to **`Fusion / All`** across all federated
  nodes and channels (sites, bistatic track ellipses, detections, federated
  live aircraft associations, merged coverage, and independent fused positions)
  and overlays gold bearing evidence on orange delay ellipses.
- Disabled or unsupported configurations continue running ordinary passive
  radar without a bearing stream.

The conventional and covariance methods use the already calibrated coherent
array manifold. Experimental neural, MUSIC, and SBL selectors are not included;
they require independent timing and real-aircraft validation before becoming
selectable production methods.
