<p><img src="html/favicon/vectorwarp-vw.svg" width="64" height="64" alt="VectorWarp"></p>

# VectorWarp

> **THIS IS A DEVELOPMENT BUILD. EXPECT BUGS AND REPORT VIA GITHUB ISSUES PLEASE AND THANK YOU!**

VectorWarp is an open-source passive-radar application for Linux and macOS (Apple Silicon). It
supports KrakenSDR (2–5 channels), Ettus USRP B210 (via UHD 4.1+), dual HackRF, SDRplay RSPduo, and
Dragon Labs CR-8 (8 channels) — experimental support. Please contact the
VectorWarp developers if you encounter any issues. Experimental PlutoSDR
support is also available via GNU Radio and [Network IQ](docs/NETWORK_IQ.md).
Its browser interface provides live range–Doppler maps, radar tracking, bearing
estimates, recording, replay, receiver setup, and a 3D airspace map.

[Install VectorWarp](https://mickeyslaven.github.io/blah2-VectorWarp/#install) ·
[Setup](docs/SETUP.md) ·
[GPU acceleration](docs/GPU_ACCELERATION.md) ·
[Report a bug](https://github.com/mickeyslaven/blah2-VectorWarp/issues)

## See VectorWarp in action

![VectorWarp live bistatic range-Doppler display](docs/media/vectorwarp-bistatic-range-doppler.gif)

![VectorWarp 3D live airspace map](docs/media/vectorwarp-3d-live-airspace.gif)

## Features

### Radar processing

- Live bistatic range–Doppler processing with configurable search bounds.
- Wide GPU support across both FP32-only and FP64 Vulkan GPUs (zero
  `shaderFloat64` requirement): the unified GPU-resident backend uses FP32 +
  48-bit float-float emulated precision (`ff_*`) for full-GPU coherent and
  noncoherent 8-CPI pipelines (reference/ATSC remodulation, clutter
  cancellation, CAF, fusion, TBD, CFAR, tracker, and bounded GPU-downsampled
  presentation delay–Doppler maps under ABI24), with automatic CPU fallback.
- Dedicated ATSC 1.0 station lanes supporting live `pilot_aided` (default under
  `automatic`) and full 8-VSB `atsc_remodulation` (`atsc_remod`,
  `output_sample_rate_hz >= 6 MHz`, with automatic clutter-reference guarding,
  optional sync blanking, and whitening) on both CPU and Vulkan GPU, dedicated
  FM & NRSC-5 HD Radio reference conditioning (`fm_hd_reference`: constant-envelope
  WBFM + 6-subband MP1/MP2/MP3 OFDM sideband equalization on CPU and Vulkan
  GPU-resident, with one-click FM/HD presets and live multi-illuminator status
  badges), plus opt-in modulation-agnostic OFDM reference conditioning.
- Clutter suppression via Wiener-Hopf ECA with opt-in Sliding ECA, Sparse
  ECA-CD, and a learned stationary-clutter occupancy map (disabled by default).
- Persistent multi-CPI tracking with candidate, active, and coasting states,
  plus opt-in 2-CPI temporal integration, 4/8-CPI track-before-detect, and
  multi-illuminator multi-channel coherent combining.
- Coherent bearing estimation, calibrated and adaptive beam banks
  (`coherent_beam_bank`, `noise_whitened_beam_bank`, CPU `lcmv_beam_bank`),
  measured array manifolds, and bistatic geolocation tools.
- Multi-site and multi-illuminator fusion (coherent multi-site fusion,
  cooperative track/detection fusion, 2-site altitude envelopes, 4+ site S-D
  branch resolution, horizontal clutter quarantine, and suspicious-track
  ledger).
- Automatic processing defaults with manual controls for tuning.

### Arrays and receivers

- [Network IQ](docs/NETWORK_IQ.md) accepts paired GNU Radio streams (including experimental PlutoSDR support via GNU Radio) or a separate USRP acquisition sender in full builds. Raw input uses an automatic startup check.
- Coherent multi-channel array support: five-channel KrakenSDR Suite V2 (2–5 channels) and Dragon Labs CR-8 (8 channels) — experimental support. Please contact the VectorWarp developers if you encounter any issues.
- Visual array designer for circular, linear, cross, dedicated-reference, and
  custom layouts.
- Clickable antenna roles, channel mapping, measured positions, and ideal
  frequency-based spacing in one view.
- Automatic gain or automatic gain per channel, with the selected values shown
  in Settings.
- KrakenSDR Suite V2 (2–5 live channels; up to 8 replay channels), Ettus USRP
  B210 (single-motherboard B210 via UHD 4.1+), dual HackRF, SDRplay RSPduo
  (local adapter source kit), [Network IQ](docs/NETWORK_IQ.md) (compiled into
  `--backend all` packages), and Dragon Labs CR-8 (8 channels) — experimental
  support (`-DBLAH2_ENABLE_CR8=OFF` in public packages). Please contact the
  VectorWarp developers if you encounter any issues. Native RTL-SDR and SoapySDR
  backends are not included.
- Receiver discovery and guided setup that saves each step as it is completed.

### Live aircraft and maps

- Fused local and online ADS-B and MLAT feeds with source provenance, opt-in
  FAA NACp truth-uncertainty evaluation (`ADSB_DIRECT`/`ADSR`, disabled by
  default), and optional Planespotters.net aircraft photos.
- Remote ID integration for nearby drones.
- Interactive 3D aircraft, transmitter, and receiver models with true heading,
  climb, descent, altitude, and terrain.
- The `/display/locations` map defaults to **`Fusion / All`** across all
  federated nodes and channels (sites, bistatic track ellipses, detections,
  federated live aircraft associations, merged coverage, and independent fused
  positions), and the delay–Doppler view preserves detections, tracks, coasting
  tracks, ADS-B, and Remote ID even if a heatmap is unavailable.
- Altitude-colored flight trails, aircraft imagery, compass, coverage history,
  and selectable radar-track overlays.
- Map controls for all aircraft, radar-associated aircraft, or a clean radar-only
  view.
- Mobile touch controls for pinch zoom, rotation, and fullscreen.

### Record, review, and replay

- Manual IQ recording and automatic aircraft-triggered (and opt-in
  unmatched-motion) clips with pre-roll and post-roll.
- Portable recording bundles (`.vwr` packages) containing IQ, aircraft data,
  receiver settings, array geometry, timing, and processing configuration.
- Hardware-independent replay: a recording can be reviewed on a different SDR
  host by loading its packaged configuration.
- Browser playback with a floating timeline for pause, scrub, rewind, and skip.
- Download a complete recording bundle or reveal it in the local file browser.
- Recording labels, retention controls, storage status, and the metadata needed
  for replay.

### Browser control and diagnostics

- A responsive setup assistant and seven organized settings tabs (**Receiver**,
  **Array**, **Radar**, **Aircraft**, **Recording**, **Experimental**, and
  **Connectivity**) with collapsible **Technical controls** disclosures.
- Live health, timing, source, calibration, GPU, recording, and receiver status,
  plus opt-in TCP track forwarding and OPRS evaluation event export (`oprs/`).
- Settings validation, automatic selections with their resolved values, and
  controlled **Save display**, **Save for later**, and **Save & Restart** /
  **Apply & Restart** actions.
- Sanitized issue reports with free-form comments and structured diagnostic
  metadata (excluding full config, raw logs, location, serials, IPs, callsigns,
  and IQ) submitted via the report relay with preview/copy and optional GitHub
  issue link.

## Current development highlights

Current development builds (`v0.1.67` series) include:

- **Wide GPU support (FP32 + FP64 Vulkan, zero `shaderFloat64` requirement):**
  the unified GPU-resident backend uses FP32 + 48-bit float-float emulated
  precision (`ff_*`), so both FP64 and FP32-only Vulkan GPUs execute and pass
  `gpu-resident` physical qualification parity. Both Linux and macOS (Apple
  Silicon via MoltenVK) build and package all three Vulkan GPU
  modules: portable (`blah2-gpu-vulkan.so`), wideband
  (`blah2-gpu-wideband-vulkan.so`), and full-GPU resident
  (`blah2-gpu-resident-vulkan.so`).
- **Full-GPU canonical coherent and noncoherent pipelines with bounded
  presentation delay–Doppler maps (ABI24):** both coherent
  (`phase_coherent: true`) and noncoherent (`phase_coherent: false`) canonical
  8-CPI pipelines (`gpu-resident` or `auto`) run fully GPU-resident in both live
  operation and normal interactive UI file replay through reference/ATSC
  remodulation, clutter cancellation, CAF, fusion, TBD, CFAR, tracker, and
  bounded GPU-downsampled presentation delay–Doppler maps (`<= 100,000` cells,
  `<= 400 KB`). Strict offline `fixedPublicationSourceEpoch` research replay
  remains strictly `final_products_only`.
- **ATSC 1.0 live conditioning and full 8-VSB remodulation:** dedicated
  ATSC 1.0 station lanes support live `pilot_aided` (default under `automatic`)
  and full 8-VSB `atsc_remodulation` (`atsc_remod`,
  `output_sample_rate_hz >= 6 MHz`) on both CPU and Vulkan GPU.
- **US FM & NRSC-5 HD Radio (IBOC) live conditioning (CPU + Vulkan
  GPU-resident):** dedicated FM lanes support constant-envelope WBFM
  conditioning (`±100 kHz`) and 6-subband NRSC-5 MP1/MP2/MP3 OFDM sideband
  whitening (`±101.7–198.4 kHz` at `>= 400 kHz` lane rate, keeping raw ECA
  clutter cancellation intact), with one-click `200 kHz` FM and `396 kHz`
  FM+HD lane presets, `fm-hd-us` survey band plan, multi-illuminator live and
  recorded `fm_hd_reference` telemetry (full per-frame subband/AM metrics on
  CPU; stage-active status without per-frame scalar readback on Vulkan
  GPU-resident), and turnkey example configs in `examples/`.
- **Unified Map `Fusion / All` default and overlay-preserving delay–Doppler
  fallback:** `/display/locations` defaults to **`Fusion / All`** across all
  federated nodes and channels, and the delay–Doppler plot preserves
  detections, tracks, coasting tracks, ADS-B, and Remote ID even if a heatmap
  is unavailable.
- **One unified all-receiver build** for KrakenSDR, Ettus USRP B210 (UHD), dual
  HackRF, Network IQ, and the local SDRplay adapter kit (CR-8 remains opt-in at
  compile time via `-DBLAH2_ENABLE_CR8=ON`); every receiver normalizes its
  samples at ingress and runs the same clutter, ambiguity, fusion, temporal,
  detection, and tracking pipeline, with optional wideband FM/ATSC
  channelization into independent phase-preserving station lanes.
- **Per-node capability reporting, resilient telemetry, and config-preserving
  upgrades** across Linux (Ubuntu, Debian, Fedora, DragonOS) and macOS (Apple
  Silicon). Intel Macs and Raspberry Pi are unsupported.
- **Recorded-IQ and five-lane B210 benchmark evidence:** see the
  [December 2026 benchmark follow-up report](docs/benchmarks/20261207-v0143-followup/REPORT.md)
  ([reproducibility & CSVs](docs/benchmarks/20261207-v0143-followup/REPRODUCIBILITY.md),
  [benchmark index](docs/benchmarks/README.md)) comparing `c406ea84` against
  pinned upstream `30hours/blah2` (`c821bee`) and older VectorWarp releases on
  recorded KrakenSDR IQ (`2.40×` / `2.12×` faster with read, `2.79×` / `2.28×`
  after read) alongside live (`v0.1.42`, `340 ms` median / `407 ms` p95, `0/140`
  over 500 ms, `11.93M` phase evaluations) and Strix offline replay five-lane
  30.72 MS/s USRP B210 measurements.

This is a development summary, not a release announcement. Physical hardware
qualification, final artifact acceptance and soak evidence, and explicit
publication authorization are still required before release.

## Install

### Linux

Install the signed DEB or RPM for Ubuntu, Debian, Fedora, DragonOS, x86-64, or
ARM64 from the [VectorWarp package page](https://mickeyslaven.github.io/blah2-VectorWarp/#install).

```bash
# Ubuntu or Debian
sudo apt update && sudo apt install -y curl gnupg && \
curl --fail --location --proto '=https' --tlsv1.2 \
  https://mickeyslaven.github.io/blah2-VectorWarp/install.sh \
  --output vectorwarp-install.sh && \
sudo bash vectorwarp-install.sh --repo-only && \
sudo apt update && sudo apt install -y vectorwarp && \
vectorwarp
```

```bash
# Fedora
sudo dnf install -y curl gnupg2 && \
curl --fail --location --proto '=https' --tlsv1.2 \
  https://mickeyslaven.github.io/blah2-VectorWarp/install.sh \
  --output vectorwarp-install.sh && \
sudo bash vectorwarp-install.sh --repo-only && \
sudo dnf install -y vectorwarp && \
vectorwarp
```

### macOS

```sh
brew tap mickeyslaven/vectorwarp
brew trust mickeyslaven/vectorwarp
brew install vectorwarp
vectorwarp
```

The browser opens directly into setup, discovers connected receivers, and
guides the first working configuration. SDRplay support uses its vendor API and
the setup action provided in Settings.

For source builds and additional installation options, see the
[installation guide](docs/INSTALL.md).

## Learn more

- [Receiver, recording, and replay setup](docs/SETUP.md)
- [Web interface guide](docs/WEB_UI.md)
- [GPU acceleration](docs/GPU_ACCELERATION.md)
- [macOS installation and GPU setup](docs/MACOS.md)
- [Bearing and bistatic geolocation](docs/BEARING_GEOLOCATION.md)
- [Multi-node federation](docs/node-federation.md)
- [Modulation-aware reference reconstruction](docs/reference-reconstruction.md)
- [Portable transmitter catalog import](docs/transmitter-catalog.md)
- [Benchmark evidence](docs/benchmarks/README.md)
- [3lips multi-node setup](docs/3LIPS_SETUP.md)

## Citing VectorWarp

If you use VectorWarp in research or publications, use GitHub's **Cite this repository** button (backed by [`CITATION.cff`](CITATION.cff)) or the BibTeX entry below:

```bibtex
@software{slaven_vectorwarp,
  author  = {Slaven, Michael},
  title   = {{VectorWarp}: GPU-Accelerated Multi-Illuminator Passive Radar Platform},
  url     = {https://github.com/mickeyslaven/blah2-VectorWarp},
  version = {0.1.67},
  year    = {2026},
  license = {MIT}
}
```

## Credits and license

VectorWarp builds on the original [blah2](https://github.com/30hours/blah2)
radar engine. Licensed under the [MIT License](LICENSE).
