# Hardware-agnostic ATSC reference reconstruction

## Purpose and safety contract

VectorWarp needs a cleaner passive-radar reference, not television pictures.
The reconstructor accepts a channelized ATSC 1.0 reference plus any number of
sample-synchronous surveillance streams. It must preserve RF sample identity,
relative phase, carrier history and channelizer group delay. It may never
silently substitute an unlocked or low-confidence waveform: every CPI selects
an explicitly qualified reconstructed reference or the unchanged raw reference.

The design is independent of receiver brand, CPU architecture and capture
sample rate. Receiver adapters provide complex samples and provenance; the
reconstructor derives rational rate conversion from the actual lane rate and
the ATSC symbol rate. Multiple surveillance channels reuse one reconstruction
for their illuminator rather than repeating demodulation.

## Production pipeline

1. **Carrier acquisition:** extend the existing pilot estimator into a bounded
   FLL/PLL. Apply the same carrier rotation to the reference and every
   synchronous surveillance stream so bistatic phase and Doppler are preserved.
2. **Matched filtering and timing:** use the ATSC root-raised-cosine response
   (`alpha = 0.1152`) and a rational polyphase synchronizer to recover the
   10.7622378 Msymbol/s grid from any sufficient complex lane rate.
3. **Field synchronization:** correlate the standards-defined segment sync,
   PN511 and PN63 field sequences. Field sync supplies independently known
   training symbols and prevents an arbitrary narrow tone from claiming lock.
4. **Equalization:** acquire a feed-forward/decision-feedback equalizer from
   field-sync training, then adapt decision-directed between field syncs.
5. **Qualified symbol decisions and FEC:** slice the eight terrestrial VSB
   levels (with 12-way trellis Viterbi decoding and `RS(207,187)` Reed-Solomon
   FEC enabled by default in `AtscFullRemodulator` / `Atsc8VsbCodec`, plus
   per-CPI `AtscClutterReferenceGuard`, optional sync blanking, and whitening)
   and publish lock/quality evidence.
6. **Coherent remodulation:** reinsert pilot and sync, apply the standards-
   correct pulse shape, return to the original lane sample grid, restore the
   received carrier phase and preserve exact input-sample/group-delay mapping.
7. **Per-CPI selection:** use reconstruction only after sustained field and
   timing lock, bounded quality gates, and continuous provenance. Any gap,
   discontinuity, ambiguity, or confidence failure falls back cleanly for that
   CPI.

## Implementation and external references

- **Bespoke C++ and Vulkan GPU implementation:** VectorWarp implements ATSC 1.0
  pilot projection and full 8-VSB demodulation/remodulation directly in MIT-
  licensed C++ and Vulkan compute shaders (`AtscPilotProjector`,
  `Atsc8VsbCodec`, `AtscFullRemodulator`, `AtscClutterReferenceGuard`, and the
  GPU resident stages under `core/`). It does **not** link `liquid-dsp`
  (an earlier design draft considered `liquid-dsp`, but the shipped
  implementation is self-contained with zero extra DSP library dependency).
- **GNU Radio gr-dtv** is GPL-3.0-or-later and is never linked into or bundled
  with VectorWarp binaries; it may only be used externally by an operator as an
  independent offline interoperability oracle on exported recordings.
- Existing VectorWarp channelizers, fixed executors, recording provenance and
  raw-reference fallback remain the production transport. No demodulator may
  own SDR acquisition or create a receiver-specific processing fork.

Primary reference: [ATSC A/53 Part 2](https://www.atsc.org/wp-content/uploads/2015/03/a_53-Part-2-2011.pdf).

## Efficiency limits

- Persist carrier, timing and equalizer state across CPIs; never demodulate the
  wideband input separately per lane.
- Run each reconstructor once at its channelized lane rate, then share its
  immutable result with all surveillance channels and downstream CAF workers.
- Keep field-sync search bounded around predicted positions after acquisition.
  Reacquire globally only after a declared discontinuity or sustained lock loss.
- Both CPU and transfer-free Vulkan GPU-resident implementations are shipped
  and exercised in tests (`TestAtscFullRemodulation.cpp`,
  `TestAtscRemodReplay.cpp`, `TestGpuAtscRemodVulkan.cpp`), sharing identical
  guard/fallback semantics.
- Expose stage timings, fallback reason (`atsc_reference`), and clutter-guard
  decisions in live telemetry. Processing admission must reject a configuration
  whose measured worst-case cost cannot meet the CPI cadence.

## Configuration and capability model

`atsc_reference_mode` remains per illuminator:

- `automatic`: default for ATSC 1.0 (selects live `pilot_aided` on dedicated
  ATSC 1.0 lanes when its held-out and target-preservation gates pass,
  otherwise publishes raw plus the rejection reason) and ATSC 3.0.
- `raw`: unchanged reference.
- `pilot_aided`: live-supported ATSC 1.0 pilot projection on dedicated ATSC 1.0
  lanes across both CPU and Vulkan GPU (default under `automatic`).
- `atsc_remodulation` (`atsc_remod`): live-supported full 8-VSB ATSC 1.0
  remodulation on dedicated ATSC 1.0 lanes (`output_sample_rate_hz >= 6 MHz`)
  on both CPU and Vulkan GPU, falling back cleanly to raw when lock/quality
  gates fail.
- `decision_directed`: reserved/unpromoted selector; configuration validation
  rejects it rather than silently behaving like `raw`.

Node federation advertises supported reference modes independently of receiver
type. Recordings retain full-passband IQ, all lane definitions, stage metrics,
exact fallback decisions and truth timelines so another installation can
reproduce the decision.

## Acceptance before enabling `decision_directed`

1. Standards-vector acquisition, timing, field-sync, equalizer, remodulation and
   discontinuity tests pass on every supported architecture.
2. GNU Radio is used only as an external oracle to cross-check lock/symbol
   timing on redistributable synthetic vectors.
3. Labeled real recordings cover strong, weak, multipath, adjacent-channel and
   false-pilot cases. Raw and reconstructed references use identical held-out
   CAF/clutter/detector scoring with predeclared cells and denominators.
4. Reconstruction improves held-out target sensitivity or clutter residuals
   without moving known delay/Doppler, increasing false tracks, missing cadence,
   retiring samples or adding capture drops.
5. CPU and GPU routes produce equivalent provenance and remain within the CPI
   budget at the maximum admitted number of illuminators. Failure at any stage
   is a visible raw fallback, never a degraded radar mode.

## Implemented stages

Dedicated ATSC 1.0 lanes support live `pilot_aided` conditioning (default under
`automatic`) and full 8-VSB `atsc_remodulation` (`atsc_remod`,
`output_sample_rate_hz >= 6 MHz`) on both CPU (`src/process/conditioning/AtscPilotProjector.h`,
`src/process/conditioning/Atsc8VsbCodec.h`, `src/process/conditioning/AtscFullRemodulator.h`,
`src/process/conditioning/AtscClutterReferenceGuard.h`) and Vulkan GPU-resident
pipelines (`core/`). Live `atsc_remodulation` performs 8-VSB carrier/timing/field-sync
recovery, adaptive equalization, 12-way Viterbi + `RS(207,187)` FEC decoding,
pulse-shaped remodulation, causal clutter-reference guarding
(`atsc_remod_clutter_reference: auto` / `remodulated` / `raw`), and optional
sync blanking (`atsc_remod_blank_syncs`) and whitening (`atsc_remod_whiten`).

Configuration continues to reject the reserved `decision_directed` name; select
`automatic`, `pilot_aided`, `atsc_remodulation` (`atsc_remod`), or `raw` for
live ATSC 1.0 lanes.

### Retired research: ATSC 3.0 soft reconstruction

An earlier offline ATSC 3.0 LDPC/BCH posterior-mean reconstruction prototype
was evaluated and rejected because no candidate consistently beat the raw
physical control after target normalization on independent recordings; its
offline decoder and scripts have been removed from the repository (see the
historical record in [atsc3-exact-grid-reference.md](atsc3-exact-grid-reference.md)).
Live ATSC 3.0 lanes report `effective_mode: raw` with reason
`atsc3_reconstruction_not_qualified`; operators seeking wideband OFDM reference
conditioning can opt into the modulation-agnostic `process.clutter.ofdm_reference`
stage on CPU or Vulkan GPU.
