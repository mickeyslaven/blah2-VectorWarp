# ATSC reference conditioning and pilot diagnostic

Dedicated ATSC 1.0 lanes support live `pilot_aided` conditioning (default under
`automatic`) and full 8-VSB `atsc_remodulation` (`atsc_remod`,
`output_sample_rate_hz >= 6 MHz`) on both CPU and Vulkan GPU. In the
`pilot_aided` path, the processor keeps the original physical reference for
direct-signal/clutter cancellation and projects only the coherently measured
carrier pilot from the matched-filter reference after a disjoint held-out
suppression test. Any unavailable metric, incoherent pilot, excessive
frequency offset, unstable held-out amplitude, non-finite sample, or excessive
removed-power fraction selects raw IQ for that CPI. For full 8-VSB reference
remodulation on dedicated ATSC 1.0 lanes (`>= 6 MHz`), select
`atsc_remodulation` (`atsc_remod`). A requested
`decision_directed` mode, an unknown mode, a pilot/remodulation mode on a
non-ATSC lane,
an array reference, or a lane whose sample rate excludes the nominal pilot is
rejected. The estimator consumes the existing channelized output from either
CPU or Vulkan. Pilot measurement examines at most 16 consecutive approximately
0.25 ms blocks per CPI.

The frame `atsc_reference` JSON object (`src/blah2.cpp`) always reports:

- `requested_mode`: configured lane selector (`automatic`, `raw`, `pilot_aided`,
  or `atsc_remodulation`).
- `effective_mode`: actual per-CPI mode (`"raw"`, `"pilot_aided"`, or
  `"atsc_remodulation"`).
- `reason`: explicit status or fallback reason (for example
  `atsc3_reconstruction_not_qualified` on ATSC 3.0 lanes).

When pilot diagnostics run, `atsc_reference` adds `pilot_candidate`,
`coherence`, and `cfo_hz`. When pilot projection runs, it adds
`projection_applied`, `heldout_suppression_db`, and `removed_power_fraction`.
When `atsc_remodulation` or its clutter-reference guard is active, it adds
`clutter_guard_used_raw` and (when finite) `clutter_guard_delta_ccr_db`.
Capture-sample provenance (`capture_sample_position_available`, `capture_epoch`,
`capture_first_input_sample`, `capture_end_input_sample`) and channelizer
details (`input_processing`) sit alongside `atsc_reference` on the enclosing
frame. Pilot measurement needs all 16 blocks; short CPIs, silence, or
non-finite input result in unavailable metrics. A discontinuity resets the
radar and measurement.

Projection reports its independent held-out suppression and removed-power
fraction. The physical reference remains untouched. The projected buffer is
used only by ambiguity/matched filtering, including the zero-copy borrowed
clutter path; surveillance IQ and raw cancellation coefficients are unchanged.
On failure the candidate is not partially applied.

The metric assumes an ATSC 1.0 8-VSB channel centered at the configured
frequency, with the pilot nominally one quarter of the 10.7622378 MHz symbol
rate below center. This frequency estimate is relative to that nominal pilot,
includes tuner/transmitter offset, is ambiguous outside roughly +/-2 kHz, and
has not been calibrated against recordings. The ratio is estimated from block
correlation and residual energy, not RF SNR. A narrowband interferer can create
a candidate, which is why held-out stability and removed-power gates are
mandatory. A pilot alone does not measure symbol timing, so timing is
explicitly unavailable. Projection subtracts the qualified deterministic pilot
component; it does not rotate either input or change surveillance timing.

Live configuration enables `pilot_aided` (default under `automatic`) or full
8-VSB `atsc_remodulation` (`atsc_remod`, `output_sample_rate_hz >= 6 MHz`) on
dedicated ATSC 1.0 lanes across CPU and Vulkan GPU. Reproduction requires the
same lane mode, rate, frequency, channelizer and
sample stream. Conditioning does not alter recorded IQ. Validate pilot frequency
and false-candidate behavior on labeled captures, sample provenance across gaps
and replay, and CPU/Vulkan agreement when qualifying a site.

## Implementation and test coverage

The earlier standalone offline ATSC exploration scripts and microbenchmarks
have been retired now that the full ATSC 1.0 reference pipeline is built into
the core processor on both CPU and Vulkan GPU:

- **Pilot projection:** `src/process/conditioning/AtscPilotProjector.h` and GPU
  resident pilot kernels under `core/`.
- **Full 8-VSB demodulation, FEC, and remodulation:**
  `src/process/conditioning/Atsc8VsbCodec.h`,
  `src/process/conditioning/AtscFullRemodulator.h`,
  `src/process/conditioning/AtscClutterReferenceGuard.h`, and the Vulkan GPU
  resident remodulation stages under `core/` (including carrier/timing/field-sync
  recovery, adaptive equalization, 12-way Viterbi + `RS(207,187)` FEC, pulse-shaped
  remodulation, causal clutter-reference guarding, optional sync blanking, and
  whitening).
- **Automated unit and replay tests:** `test/unit/process/conditioning/TestAtscFullRemodulation.cpp`,
  `test/unit/process/conditioning/TestAtscRemodReplay.cpp`, and `test/gpu/TestGpuAtscRemodVulkan.cpp`.

ATSC 1.0 pilot and waveform characteristics: [ATSC A/53 Part 2](https://www.atsc.org/wp-content/uploads/2015/03/a_53-Part-2-2011.pdf).
