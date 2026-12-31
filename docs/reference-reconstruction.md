# Modulation-aware reference reconstruction

VectorWarp's universal reference path is raw coherent IQ. It is stable for any
receiver and any configured illuminator whose occupied bandwidth fits its lane.
Optional modulation-aware backends may replace that reference only after an
independent standards lock, continuous sample provenance, a held-out quality
test, and sustained qualification. Failure always selects the unchanged raw
reference for that CPI.

`automatic` is the default ATSC policy. It is a selector, not a promise that a
reconstructed candidate will be used: each RF channel is compared only with
its own raw control. Dedicated ATSC 1.0 lanes support live `pilot_aided`
(default under `automatic`) and full 8-VSB `atsc_remodulation` (`atsc_remod`,
`output_sample_rate_hz >= 6 MHz`) on both CPU and Vulkan GPU. ATSC
3.0 currently selects raw because every completed target-normalized candidate
test lost to raw. The live frame publishes the requested mode, effective mode,
and rejection reason so fallback is visible rather than silent.

The framework is receiver-neutral. A backend consumes channelized complex IQ,
the actual sample rate and input-sample/group-delay provenance. It cannot own
the SDR, assume a particular processor, or alter surveillance samples. One
qualified reconstruction is shared by every surveillance channel observing the
same illuminator.

## Backend maturity

| Illuminator | Current backend | Maturity | Live selectable |
|---|---|---:|---:|
| Any / custom | Raw coherent IQ | Stable | Yes |
| FM / HD Radio (NRSC-5) | Live WBFM constant-envelope conditioning (`±100 kHz`) and 6-subband NRSC-5 MP1/MP2/MP3 OFDM sideband equalization (`process.clutter.fm_hd_reference`) on CPU and Vulkan `gpu-resident` with one-click UI presets (`FM` / `FM-HD`), `fm-hd-us` survey band plan, and multi-illuminator `fm_hd_reference` telemetry (full per-frame subband/AM metrics on CPU; stage-active status without scalar readback on Vulkan `gpu-resident`); legacy `experimental_fm_reference_quality_filter` retained | Live supported (CPU + GPU) | Yes |
| ATSC 1.0 8-VSB | Live `pilot_aided` (default under `automatic`) and full 8-VSB `atsc_remodulation` (`atsc_remod`, `output_sample_rate_hz >= 6 MHz`, with `AtscClutterReferenceGuard`, optional sync blanking, and whitening) on CPU and Vulkan GPU | Live supported | Yes |
| ATSC 3.0 / wideband OFDM | Standards-specific ATSC 3.0 bootstrap/L1/PLP decoding was removed after losing to raw control (`effective_mode: raw`, `reason: atsc3_reconstruction_not_qualified`); opt-in modulation-agnostic OFDM reference conditioning (`process.clutter.ofdm_reference`) is live-available on CPU and Vulkan GPU | ATSC 3.0 synthesis rejected; OFDM conditioning opt-in | Raw (ATSC 3.0 mode) / Yes (opt-in OFDM conditioning) |
| DAB | OFDM null-symbol/PRS timing and decision-directed regeneration | Experimental, not implemented | No |
| DRM | OFDM reference-cell reconstruction | Experimental, not implemented | No |
| DVB-T/T2 | OFDM pilot/TPS-assisted reconstruction | Experimental, not implemented | No |
| ISDB-T / DTMB | Standards-specific pilot/training reconstruction | Experimental, not implemented | No |
| AM | Envelope/carrier-assisted regeneration | Experimental, not implemented | No |

“Experimental” is a capability label, not permission to use a backend in the
live radar. A backend becomes selectable only after synthetic standards vectors,
redistributable oracle comparison, real recorded IQ, identical held-out CAF and
clutter scoring, discontinuity/fallback tests, cadence benchmarks, and CPU/GPU
equivalence where applicable. `GET /api/federation/capabilities` publishes a
receiver-neutral `processing.reference_reconstruction` summary (note that its
static schema currently still advertises conservative `atsc_reference_modes:
["automatic", "raw"]` and `atsc_8vsb.live_selectable: false`, whereas runtime
lane admission in `api/config-manager.js` and the native processor accepts live
`pilot_aided` and `atsc_remodulation` on dedicated ATSC 1.0 lanes).

Any future ATSC 3.0 startup acquisition may cache a stable FFT/guard/L1 profile and avoid
repeating a blind search in the CPI hot path. It cannot cache the transmitted
payload: exact-grid OFDM symbol decisions and remodulation would remain live work,
monitoring bootstrap/profile continuity and falling back to raw immediately if
the broadcaster changes parameters or lock is lost.

ATSC's detailed implementation and acceptance contract is documented in
[atsc-reference-reconstruction-design.md](atsc-reference-reconstruction-design.md). Other digital standards should use
the same carrier/timing/equalizer/remodulator interface and confidence policy;
only their standards-specific synchronization and symbol regeneration differ.

## Historical study: ATSC 1.0 equal-coefficient bank gate (retired)

> **Historical record:** The offline two-reference bank prototype described
> below (`Atsc1ReferenceBankQualifier`, `Atsc1ReferenceBankProducer`, and
> `Atsc1StartupAcquirer::acquireWideband`) was retired and removed from the
> repository after being superseded by live CPU and Vulkan GPU
> `AtscPilotProjector`, `AtscFullRemodulator`, and `AtscClutterReferenceGuard`.

The earlier experimental ATSC 1.0 study did not replace the raw reference. Its tested
candidate topology was a two-input canceller with 1,261 raw-reference
coefficients and 32 exact-grid reconstructed-reference coefficients, compared
against a 1,293-coefficient raw-only control. The retired qualifier enforced
that equality, required reconstruction confidence and continuous sample
provenance, and scored the two residuals only on samples excluded from
coefficient fitting. A win had to persist across consecutive blocks; every
geometry, provenance, finite-value, confidence, or held-out-score failure
returned the raw-control residual byte-for-byte.

The retired two-reference Wiener producer used the same zero-loading solver
policy for the raw control and candidate, explicit signed delay origins for
both branches, circular CPI correlation matching the production Wiener
convention, and the production zero-padded linear FIR output convention. It was
never qualified for live cadence (an earlier 3.072-million-sample prototype
measured 0.89–0.92 seconds per lane), and no configuration option enables it.
For live dedicated ATSC 1.0 lanes today, use `pilot_aided` or full 8-VSB
`atsc_remodulation` (`atsc_remod`, `output_sample_rate_hz >= 6 MHz`) on CPU or
Vulkan GPU.
