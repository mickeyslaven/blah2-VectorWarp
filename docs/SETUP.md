# Set up VectorWarp

Install VectorWarp from the [package page](https://mickeyslaven.github.io/blah2-VectorWarp/#install)
or follow the [installation guide](INSTALL.md). Run `vectorwarp` to open the
browser interface, then select **Settings**. For a tour of every browser view
and URL route, see the [Web interface guide](WEB_UI.md).

## Setup assistant

Select **Start setup**. VectorWarp looks for connected SDRs before opening the
first step. A single detected receiver is selected automatically. If several
receivers are detected, choose the one to use.

Each **Save step & Continue** button saves that step without starting or
restarting the radar. Completed steps can be opened again from the step list.

### 1. Receiver

Choose the receiver connected to the radar computer:

- **KrakenSDR Suite V2** (5 channels)
- **Dragon Labs CR-8 (8 channels) — experimental support. Please contact the VectorWarp developers if you encounter any issues.**
- **SDRplay RSPduo**
- **Ettus USRP B210** (the currently qualified single-motherboard two-input UHD adapter)
- **Dual HackRF**
- **Network IQ** (`gnuradio://`, `pairs://`, or `vwiq://` paired streams, including experimental PlutoSDR support via GNU Radio; see [Network IQ](NETWORK_IQ.md))

VectorWarp uses the detected connection automatically. Receiver-specific host,
port, serial, antenna, clock, gain, and channel controls remain available in
**Settings → Receiver**.

If the selected receiver needs software, select **Open receiver software
setup** and use the action shown there. Return to the assistant when the
receiver reports ready.

### 2. Tuning

Enter:

- **Center frequency:** the broadcast frequency used as the illuminator.
- **Sample rate:** a rate supported by the selected receiver.

The B210 adapter requires both inputs (`A:A A:B`, or `A:B A:A` to reverse
reference/surveillance) and limits live dual-input capture to 30.72 MS/s.
Sample-rate suggestions are editable requests, not measured throughput
guarantees: UHD must report the exact requested rate before capture starts.
Recorded sample rates are independent of the selected live adapter.

**Settings → Experimental → RF channel extraction → Channelized input** (`process.multi_illuminator.enabled`)
is off for direct full-band processing. Enable it to extract one or more
explicitly configured bands before the same radar stages. Enter the
waveform/version, occupied waveform bandwidth (not merely the allocated channel
width), output sample rate, and FIR taps per phase (`4`–`128`). Output rates
must divide the input rate exactly, occupied bands must not overlap or cross
capture Nyquist, and occupied bandwidth must be below the output rate. The
preview shows passband edges, transition width, decimation, and actual tap
count. Review the CPI budget after choosing long filters or wide inputs.

An independently pinned radar configuration also binds its RF extraction plan:
capture rate and center, output rate and frequency, occupied bandwidth,
waveform/version, filter, and physical channel mapping. Changing these requires
reviewing a new pin. Existing pins without this frontend identity remain
review-required; upgrades do not rewrite them. `api/config-store.js pin-preview`
prints the proposed downstream and frontend identities for review, and `accept`
checks a separately supplied requirement. Runtime acceptance additionally checks
the frontend identity published on each fresh native product.

Changing a standard never changes existing widths, rates, or filters. The
optional 6 MHz ATSC presets are explicit actions for the stated waveform
profile, not regional defaults; other channel widths remain editable.
Dedicated ATSC 1.0 lanes support live `pilot_aided` pilot suppression (default
under `automatic`) and full 8-VSB `atsc_remodulation` (`atsc_remod`,
`output_sample_rate_hz >= 6000000`) on both CPU and Vulkan GPU. ATSC 3.0,
DVB-T/T2, and other waveforms support raw-IQ extraction; they do not perform
payload demodulation or synthesize a broadcast reference. See
[Multi-illuminator wideband setup](#multi-illuminator-wideband-setup-usrp-b210-walkthrough),
[Modulation-aware reference reconstruction](reference-reconstruction.md), and
[offline station import](transmitter-catalog.md) for source-aware previews and
explicit confirmation without automatic retuning.

### 3. Sites

Enter the name, latitude, longitude, and altitude for:

- **Receiver site:** the antenna array location.
- **Illuminator site:** the transmitter location.

These positions are used for bistatic range, aircraft comparison, coverage,
and the map.

### 4. Radar

Set:

- **CPI:** the processing interval in seconds (`process.data.cpi`, default `0.5`).
- **Maximum one-way range:** the farthest aircraft range to search.
- **Maximum speed:** the fastest target to include.

VectorWarp calculates the delay and Doppler search limits from the range,
speed, frequency, and sample rate.

### 5. Data

Review the read-only storage estimates for an hour of manual recording and for
each automatic aircraft clip, based on your configured sample rate and active
channels.

### 6. Review

Choose which **Automatic features** to enable:

- **Detect radar returns** (`process.detection.enable`)
- **Build persistent tracks** (`process.tracker.enable`)
- **Compare ADS-B aircraft** (`truth.adsb.enabled`)
- **Record eligible aircraft clips** (`capture.aircraft_clips.enabled`)

Confirm that Receiver, Tuning, Sites, Radar, and Data show **Ready**, then
select **Finish & Start radar**. VectorWarp validates the complete setup,
applies it to the receiver, and starts processing.

## Receiver-specific setup

### KrakenSDR Suite V2

KrakenSDR Suite owns the radio, synchronization, and calibration. VectorWarp
connects to its IQ and control ports (`8091` and `8092` by default).

For a remote Suite, open **Settings → Receiver** and enter the Suite host,
stream port, and control port. Match VectorWarp's sample rate and active channel
count to the Suite configuration.

Use the visual array editor under **Settings → Array** to select the layout,
assign reference and surveillance roles, map channels to physical antennas, and
enter the measured antenna positions. KrakenSDR supports coherent arrays with
two through five active channels.

### Dragon Labs CR-8 (`libdlcr`)

Dragon Labs CR-8 (8 channels) — experimental support. Please contact the
VectorWarp developers if you encounter any issues.

Dragon Labs CR-8 is a separate 8-input phase-coherent receiver powered by
`libdlcr` (not KrakenSDR Suite / HeIMDALL). Live capture requires building with
`-DBLAH2_ENABLE_CR8=ON` against `cr8-host-preview` (`12.5 MS/s` complex IQ);
the adapter fails closed on incompatible driver rate contracts (such as
`libdlcr v0.3.0`'s `25e6` header macro) and unimplemented `dlcr_enable_channel`
calls. CR-8 support is host-tested only and is not yet hardware-qualified.

### SDRplay RSPduo

Select **SDRplay RSPduo**. If the SDRplay API is missing, the assistant shows
**Receiver software required**:

1. Select **Open receiver software setup**.
2. Select **Install SDRplay support** to open SDRplay's Hardware API download
   page.
3. Install the API, then return to VectorWarp, open **Receiver software**, and
   select **Scan for receivers**.
4. Select **Install SDRplay support** to build and configure the VectorWarp
   RSPduo adapter.
5. When SDRplay support reports ready, select **Save & Restart**.

Choose automatic gain, automatic gain per channel, or manual gain under
**Settings → Receiver**. The live header and Receiver settings show overload
events for the reference and surveillance tuners. For additional SDRplay build
and runtime notes, see [SDRplay setup](SDRPLAY_SETUP.md).

### Ettus USRP / B210

Install UHD 4.1 or newer, then select **Ettus USRP B210**. Live capture requires
a single-motherboard Ettus USRP B210 (non-B210 USRP motherboards fail closed at
startup). VectorWarp detects local UHD devices and fills the connection when one
receiver is found. Device address, subdevice (`A:A A:B` or `A:B A:A`), antenna,
clock/timing source (`internal` or `gpsdo`), gain (`0`–`76` dB per channel), and
channel settings are under **Settings → Receiver**.

### Dual HackRF

Connect two HackRF units with a shared clock and hardware trigger. Select
**Dual HackRF**, then assign the reference radio first and surveillance radio
second. Serial numbers, amplifier controls, and LNA (`0`–`40` dB in 8 dB steps)
and VGA (`0`–`62` dB in 2 dB steps) gains are under **Settings → Receiver**.

## Array setup, surveillance fusion, and adaptive bearing

Open **Settings → Array** (or **Settings → Receiver** on two-input receivers)
to configure coherent multi-channel arrays such as five-channel KrakenSDR
(`2`–`5` channels) or Dragon Labs CR-8 (8 channels) — experimental support.
Please contact the VectorWarp developers if you encounter any issues. Start by
choosing the number of active antennas (`2`–`5` on KrakenSDR, `2`–`8` on Dragon
Labs CR-8), then select a visual layout:

- Uniform linear array
- Circular array
- Cross or plus array
- Bearing array with a dedicated reference antenna
- Custom measured layout

Select an antenna in the diagram to change its channel, role, position, gain,
or orientation. The diagram compares the installed measurements with the
frequency-based reference spacing without stretching the array shape.

### Surveillance fusion (`process.surveillance_fusion`)

Under **Settings → Array → Array combining**, choose how surveillance channels
combine before detection:

- **`noncoherent`** (default): RMS power fusion across surveillance channels.
  Works with any multi-channel topology and does not require confirmed array
  geometry.
- **`coherent_beam_bank`**: scans a calibrated 360-degree azimuth beam bank
  (`beams`, `4`–`360`, default `12`; `effective_beam_trials`, `1`–`360`;
  `direct_path_null_db`, `0`–`40` dB; optional static `manifold_file`). Requires
  `array_eigenbeam` reference synthesis over matching coherent surveillance
  channels plus confirmed cable mapping, geometry, and true-north orientation.
- **`noise_whitened_beam_bank`**: whitens inter-channel interference across
  the calibrated beam bank. Requires the same confirmed coherent array geometry
  and GPU-resident execution (selecting it in Settings requests `gpu-resident`
  and fails closed if unavailable).
- **`lcmv_beam_bank`**: adaptive linearly constrained minimum-variance beam bank
  using the confirmed coherent array geometry. Currently CPU/host-only (not
  available under `gpu-resident` and not eligible for `manifold_recorder` auto
  mode).

### Adaptive bearing (`process.bearing`)

Under **Settings → Array → Bearing**, you can enable opt-in radar-only azimuth
and bistatic geolocation output (`process.bearing.enable: true`, port `3004` by
default) when GPU-resident coherent tracking and confirmed array mapping,
geometry, and orientation are active:

- **`coherent_beam_bank`** (default): conventional calibrated fine-beam
  scoring (`scan_beams`, `4`–`127`, a multiple of surveillance beams).
- **`covariance_mvdr`**: builds a local complex spatial covariance ring around
  each accepted candidate (`guard_radius`, `training_radius`, `diagonal_loading`)
  and applies an adaptive matched filter on the GPU, falling back safely to
  conventional scoring if a candidate covariance is singular.
- **`reference_anchor`**: `live_eigenbeam` (default), `fixed_site`, or
  `fixed_site_projected`, plus `max_rate_deg_s` (`0`–`360`, `0` keeps the legacy
  histogram) to bound inter-frame lobe jumps.

For full configuration, installed-array manifold recording, offline calibration
fitters, and `/display/calibration`, see
[Bearing and bistatic geolocation](BEARING_GEOLOCATION.md).

## GPU acceleration

Configure processing hardware under **Settings → Radar → Processing → Processing
hardware** (YAML key `process.performance.acceleration`):

| Mode | Behavior |
|---|---|
| `auto` (default) | Probes and numerically qualifies an available Vulkan GPU at startup, preferring the GPU-resident route for eligible canonical/multi-lane pipelines and falling back cleanly to portable GPU or CPU if a module, driver, or check fails. |
| `gpu-resident` | Runs the full-GPU resident pipeline (reference/ATSC remodulation, clutter cancellation, CAF, fusion, TBD, CFAR, tracker, and live presentation maps). **Fails closed** on single-lane strict runs if the device, accuracy check, or capacity fails; multi-lane CPU-equivalent frontends publish an explicit per-lane fallback reason before CPU continuation. Requires clutter removal and a valid array or dedicated-reference topology. |
| `gpu` | Uses the portable Vulkan GPU worker (delay–Doppler and residual clutter correction) after startup accuracy checks; initialization, capacity, or device errors fall back to CPU. |
| `cpu` | Disables GPU workers completely and runs all stages on the CPU. |

Key platform and architecture properties:

- **Wide GPU support (zero `shaderFloat64` requirement):** the unified
  GPU-resident backend uses FP32 plus 48-bit float-float emulated precision
  (`ff_*`), so consumer AMD, Intel, and NVIDIA Vulkan GPUs — both FP32-only and
  FP64 — execute and pass `gpu-resident` qualification parity without requiring
  native double-precision shaders, CUDA, or ROCm.
- **Linux and macOS (Apple Silicon):** both Linux (x86-64 / ARM64) and Apple
  Silicon macOS (ARM64) build and package all three Vulkan/MoltenVK modules:
  portable (`blah2-gpu-vulkan.so`), wideband (`blah2-gpu-wideband-vulkan.so`),
  and full-GPU resident (`blah2-gpu-resident-vulkan.so`). Intel Macs are
  unsupported.
- **Presentation delay–Doppler maps (ABI24):** in both live operation and
  normal interactive UI file replay, full-GPU coherent and noncoherent runs
  publish bounded GPU-downsampled presentation heatmaps (`<= 100,000` cells,
  `<= 400 KB`) while keeping strict offline `fixedPublicationSourceEpoch`
  research replay `final_products_only`.
- **Why multi-lane 30.72 MS/s capture needs `gpu-resident`:** five 6.144 MS/s
  ATSC 1.0 lanes running 8-CPI integration and tracking exceed typical host CPU
  real-time CPI budgets; keeping wideband channelization, reference
  conditioning, clutter cancellation, CAF, TBD, CFAR, and tracking resident on
  the GPU keeps 500 ms CPIs within real-time cadence.

For driver setup, `/dev/dri` service permissions, `process.tracker.gpu_capacity`,
and qualification details, see [GPU acceleration](GPU_ACCELERATION.md) and
[macOS installation and GPU setup](MACOS.md).

## Multi-illuminator wideband setup (USRP B210 walkthrough)

A single USRP B210 capturing two coherent inputs at **30.72 MS/s** can feed up
to five independent **6.144 MS/s** ATSC 1.0 broadcast lanes simultaneously via
the GPU wideband channelizer (`decimation = 30,720,000 / 6,144,000 = 5`).

1. **Configure the wideband capture:** in **Settings → Receiver**, select
   **Ettus USRP B210**, set **Sample rate** (`capture.fs`) to `30.72` MS/s
   (`30720000`), choose a **Center frequency** (`capture.fc`) that spans your
   target UHF TV channels within ±15.36 MHz, verify `subdev` (`A:A A:B`), and
   set per-channel gains (`0`–`76` dB).
2. **Select GPU acceleration:** in **Settings → Radar → Processing**, leave
   **Processing hardware** on **Automatic** (`auto`) or set
   `process.performance.acceleration: gpu-resident` so the wideband channelizer
   and all five lanes execute on the GPU.
3. **Enable channelized input:** open **Settings → Experimental → RF channel
   extraction**, enable **Channelized input** (`process.multi_illuminator.enabled: true`),
   and add one lane per broadcast station (`illuminators[]`, up to 16 entries):
   - Set **Waveform standard / version** to `ATSC-1.0`.
   - Enter the station's exact center **Frequency (MHz)** (`frequency_hz`) and
     site coordinates (`transmitter.name`, `latitude`, `longitude`, `altitude`,
     and optional `site_id`), or import a verified record from a catalog snapshot
     (see [Portable transmitter catalog import](transmitter-catalog.md)).
   - Click **Apply 6 MHz ATSC 1.0 width + 64 taps/phase** (sets
     `occupied_bandwidth_hz: 5380000` and `filter_taps_per_phase: 64`) and set
     **Output rate (kS/s)** (`output_sample_rate_hz`) to `6144` (`6144000`).
4. **Choose ATSC reference conditioning per lane (`atsc_reference_mode`):**
   - `automatic` (default for ATSC): selects `pilot_aided` on dedicated-reference
     ATSC 1.0 lanes (`raw` on ATSC 3.0).
   - `pilot_aided`: suppresses the ATSC 1.0 8-VSB pilot tone on CPU or Vulkan
     GPU; lower compute overhead and works at any valid ATSC 1.0 lane rate.
   - `atsc_remodulation` (alias `atsc_remod`): equalizes direct-path multipath
     and ghosts, decodes 8-VSB + RS(207,187), and reconstructs a clean reference
     on CPU or Vulkan GPU (fails closed to pilot/raw if lock drops). Requires a
     dedicated physical reference and `output_sample_rate_hz >= 6000000` (such
     as `6.144 MS/s`). Includes causal auto clutter-reference guarding
     (`atsc_remod_clutter_reference: auto` / `remodulated` / `raw`) plus
     optional sync blanking (`atsc_remod_blank_syncs`) and whitening
     (`atsc_remod_whiten`). Use this on lanes with strong direct-path multipath;
     use `pilot_aided` on clean line-of-sight lanes or to conserve CPI margin.
   - `raw`: leaves the channelized physical reference unmodified.
5. **Check the preview and CPI budget:** each lane card displays its live
   channelizer preview (`Extract <low>–<high> MHz from <capture> · decimation N · M FIR taps · X kHz transition on each side`)
   and rejects overlapping occupied passbands, non-integer decimations, or
   out-of-band channels before saving. After **Save & Restart**, open
   **Diagnostics → Timing** (`/display/diagnostics?view=timing`) to verify
   inclusive CPI processing time stays safely below `process.data.cpi`.

### Automatic input role detection (`input_role_mode`)

Each illuminator lane has an **Input roles** (`process.multi_illuminator.illuminators[].input_role_mode`)
selector under **Reference input for this RF channel**:

- **`manual`** (default): either inherits the receiver's default reference and
  surveillance channels, or locks an explicit per-lane `reference_channel` and
  `surveillance_channels` pair.
- **`automatic`** (`AutomaticInputRoles`): measures averaged Hann-windowed
  in-band RF power across inputs for that lane (normalizing out per-channel LNA
  gain when known) and selects the strongest direct-path input as the reference
  whenever it exceeds the default reference channel by at least the built-in
  **0.5 dB** switch margin; all remaining inputs become surveillance channels.
  Requires a dedicated reference/surveillance topology with at least two
  coherent inputs (not `array_eigenbeam` or coherent fusion) and cannot be
  combined with manual per-lane channel overrides.

**When to lock `manual`:** use `manual` when a directional antenna is dedicated
to one known transmitter, when two antennas receive a station at nearly equal
power (where fading could swap roles across restarts), or when preserving a
fixed surveyed/calibrated cable mapping. Use `automatic` on wideband multi-station
setups with oppositely aimed antennas where different stations arrive stronger
on different receiver ports.

## Reference input, synthesis, and FM quality filtering

### Reference input (`process.reference_synthesis`)

Available under **Settings → Radar → Reference input** (and on KrakenSDR under
**Settings → Array → Reference estimation tuning**):

- **`mode`**: `dedicated` (uses a single physical reference antenna) or
  `array_eigenbeam` (synthesizes a cleaner direct-path reference by combining
  selected coherent array `channels`; requires at least two coherent inputs).
- **Estimation tuning** (for `array_eigenbeam`, KrakenSDR defaults shown):
  - `analysis_samples` (default `32768`, min `64`): samples per covariance estimate.
  - `analysis_interval` (default `10`, min `1`): CPIs between weight updates.
  - `power_iterations` (default `12`, min `1`): principal-eigenvector solver iterations.
  - `covariance_smoothing` (default `0.8`, `0` to `< 1`): exponential smoothing weight.
  - `diagonal_loading` (default `0.001`, `>= 0`): solver stability loading.
- **Experimental target-protected reference** (**Settings → Experimental →
  Experimental target-protected reference**): `target_protection_enabled`
  (default `false`), `target_protection_beams` (`4`–`360`, default `12`),
  `target_protection_beam_index` (`0`–`359`, default `0`, must be `< beams`).
  Applies a fixed-bank spatial null before clutter cancellation during
  single-lane `coherent_beam_bank` processing with confirmed array geometry and
  explicit `cpu` or `gpu` acceleration; never uses truth at runtime.

### FM and NRSC-5 HD Radio reference conditioning (`process.clutter.fm_hd_reference`)

Dedicated-reference FM lanes (`standard: FM`) support live CPU and Vulkan
GPU-resident reference conditioning with one-click lane presets matching the
ATSC workflow:

1. **Add or import FM lanes** under **Settings → Radar → Multi-illuminator**
   (or use the FCC station catalog / `fm-us` and `fm-hd-us` survey band plans).
2. **Apply a one-click FM width preset on each lane card:**
   - **Apply 200 kHz Analog FM width + 48 taps** — sets `occupied_bandwidth_hz: 200000`,
     `filter_taps_per_phase: 48`, and an integer-divisor lane rate above 200 kHz
     (preferring `250 kHz` when it divides `capture.fs`, e.g., `250 kHz` at
     `2.0 MS/s` or `240 kHz` at `2.4 MS/s`). Ideal for fitting 3+ FM stations
     inside a 2 MS/s capture for 3-tower 3D/TMA cueing.
   - **Apply 396 kHz US FM + NRSC-5 HD Radio width + 48 taps** — sets
     `occupied_bandwidth_hz: 396000`, `filter_taps_per_phase: 48`, and an
     integer-divisor lane rate `>= 400 kHz` (preferring `500 kHz` at `2.0 MS/s`
     or `480 kHz` at `2.4 MS/s`; disabled if `capture.fs` has no valid divisor
     `>= 400 kHz`). This doubles bistatic range resolution to `0.6 km` at
     `500 kHz` and keeps all 6 NRSC-5 MP1/MP2/MP3 OFDM sidebands at
     `±101.7–198.4 kHz` inside the lane. On a 2 MS/s RSPduo, center `fc`
     between two stations spaced 800 kHz apart (for example `94.1 MHz` for
     `93.7` + `94.5 MHz`) so both sit at `±400 kHz` well inside the 1.536 MHz
     (`±768 kHz`) analog IF passband.
3. **Select FM / HD Radio reference conditioning (all FM lanes)** on the lane card (or under
   **Settings → Radar → Clutter → Advanced → `fm_hd_reference`**):
   - **`Raw physical reference`** (`enable: false`): untouched reference IQ.
   - **`Analog FM constant-envelope (±100 kHz)`** (`enable: true`,
     `hd_enable: false`): zero-phase crossover + scale-normalized soft-limiter
     strips AM noise, AGC pumping, and AM multipath ripple while leaving ECA
     clutter cancellation on the raw reference (`remodulate_reference_for_eca: false`).
   - **`FM + NRSC-5 HD Radio (analog + 6-subband OFDM)`** (`enable: true`,
     `hd_enable: true`): adds 6-subband (`L_PX2`, `L_PX1`, `L_PM`, `U_PX2`,
     `U_PX1`, `U_PM`) Hann-Welch SNR + spectral-flatness gated equalization
     (capped at `max_hd_boost_db: 6.0` by default) so talk/speech pauses stay
     continuously illuminated by the HD Radio OFDM sidebands. Active when
     `output_sample_rate_hz >= 400000`.
   - Mutually exclusive with `process.clutter.ofdm_reference.enable: true` and
     requires a dedicated reference channel (not `array_eigenbeam`).
   - Live multi-illuminator telemetry (`fm_hd_reference` in `/api/illuminators/live`,
     `/api/system/status`, and recorded timelines) reports exact per-frame
     `applied`, active HD subband count/mask, peak HD SNR, and AM-variance
     reduction on CPU; on Vulkan `gpu-resident`, the stage executes fully
     on-device without per-frame scalar readback (`backend: "gpu-resident"`,
     `applied: null`, `metrics_available: false`).
4. **Turnkey example configs:** see
   [examples/fm-hd-radio-rspduo-2x500k.yml](../examples/fm-hd-radio-rspduo-2x500k.yml)
   and
   [examples/fm-multi-illuminator-3x250k.yml](../examples/fm-multi-illuminator-3x250k.yml).

### Experimental FM reference quality filter

FM broadcast modulation periodically narrows during speech pauses or silence,
degrading the ambiguity function. Setting the YAML/API flag
`process.multi_illuminator.experimental_fm_reference_quality_filter: true`
(default `false`; native option `experimentalFmReferenceQualityFilter`) scores
5 ms reference blocks by demodulated phase variance and masks only the
lowest-quality 25% of reference blocks while leaving surveillance IQ untouched.

- **Constraints:** disabled by default; requires
  `process.multi_illuminator.enabled: true` and at least one enabled illuminator
  lane with `standard: FM`. Does not alter non-FM lanes and is currently an
  experimental YAML/API setting. See
  [Modulation-aware reference reconstruction](reference-reconstruction.md).

## Multi-CPI integration and track-before-detect

Open **Settings → Radar → Multi-CPI integration and track-before-detect**
(`process.detection.integration_cpis`, `integration_motion_bins`, and
`process.detection.track_before_detect`) to improve weak-target sensitivity
before conventional tracking.

### Integration / accumulation mode presets

| Dropdown choice | Underlying settings | Behavior |
|---|---|---|
| **Off (single frame)** | `integration_cpis: 1`, `integration_motion_bins: 0`, `track_before_detect.enable: false` | Standard single-CPI CFAR detection |
| **Two-frame integration** | `integration_cpis: 2`, `integration_motion_bins: 0`, `track_before_detect.enable: false` | Averages two consecutive power maps at the same cell |
| **Two-frame integration + motion search** | `integration_cpis: 2`, `integration_motion_bins: 1`, `track_before_detect.enable: false` | Averages two CPIs searching ±1 delay/Doppler bin |
| **Four-frame track-before-detect** | `track_before_detect.enable: true`, `max_cpis: 4` | Runs 2- and 4-CPI constant-velocity motion banks |
| **Eight-frame track-before-detect** | `track_before_detect.enable: true`, `max_cpis: 8` | Runs 2-, 4-, and 8-CPI constant-velocity motion banks |
| **Custom** | Manual combination under **Recovery tuning** | Preserves explicit YAML/tuning values |

### Track-before-detect tuning parameters

Under **Recovery tuning** (`process.detection.track_before_detect`):

- **`enable`** (default `false`): enables 2/4/8-CPI trajectory banks.
- **`max_cpis`** (`4` or `8`, default `8`): deepest temporal bank (`4` = 2/4
  banks; `8` = 2/4/8 banks). Longer banks add weak-target sensitivity and
  history latency (up to 4 s at 0.5 s CPI).
- **`motion_bins`** (`0`–`1`, default `1`): shared delay/Doppler motion radius
  per CPI when axis-specific values are omitted.
- **`delay_motion_bins`** (`0`–`2`, optional): per-CPI delay motion radius;
  overrides `motion_bins` when set.
- **`doppler_motion_bins`** (`0`–`16`, optional): per-CPI Doppler motion radius
  to follow fast Doppler slew without widening delay trials; overrides
  `motion_bins` when set.
- **`fractional_delay`** (default `false`): enables Doppler-derived nearest-cell
  fractional-delay power alignment before integration (requires `enable: true`).

> [!IMPORTANT]
> **Disjoint confirmation requirement:** overlapping multi-CPI windows cannot
> count as independent track confirmation votes. When tracking is enabled with
> deepest bank `D` (`1`, `2`, `4`, or `8`), validation enforces
> `process.tracker.initiate.N >= 1 + D * (M - 1)` and
> `process.tracker.delete >= D - 1`.

### Experimental phase-coherent integration (`phase_coherent`)

Open **Settings → Experimental → Experimental coherent integration** to replace
noncoherent power TBD with complex phase-coherent accumulation across 2/4/8
CPIs while ordinary single-CPI detections continue alongside it:

- **`phase_coherent`** (default `false`): enables phase-coherent accumulation
  (requires `track_before_detect.enable: true` and an explicit supported
  `phase_coherent_policy`). When active, the **Radar → Multi-CPI integration
  and track-before-detect** panel displays an active phase-coherent status note.
- **`phase_coherent_policy`**: selects the coherent integration contract:

| Policy value | UI label | Live capture | Replay | Notes |
|---|---|---|---|---|
| `coherent_causal_measured_prior_hybrid_research_v2` | Causal measured-prior hybrid v2 (experimental) | **Permitted** | **Permitted** | Only policy permitted for live capture; confirms measured priors with disjoint evidence. Live use also requires `process.detection.enable: true` and `process.tracker.enable: true`. |
| `coherent_observation_only_cut_matched_reinforcement_v4` *(default)* | Integer observation v4 (replay only) | Forbidden | **Permitted** | Replay-only research policy; observes integer-bin coherent reinforcement while preserving primary power decisions. |
| `coherent_fractional_observation_only_cut_matched_reinforcement_research_v1` | Fractional observation v1 (replay only) | Forbidden | **Permitted** | Replay-only research policy; fractional-bin observation while preserving primary power decisions. |
| `coherent_fixed_hypothesis_publication_research_v1` | Fixed-hypothesis publication v1 (replay only) | Forbidden | **Permitted** | Replay-only research policy; publishes fixed-hypothesis coherent detections with split PFA budget. |

- **`dyadic_expiry_observation`** (default `false`): records 2/4/8-CPI dyadic
  coherence-expiry diagnostics without modifying track publication. **All six
  prerequisites** are enforced by validation:
  1. `process.detection.track_before_detect.enable: true`
  2. `process.detection.track_before_detect.phase_coherent: true`
  3. `process.detection.track_before_detect.phase_coherent_policy: coherent_causal_measured_prior_hybrid_research_v2`
  4. `process.detection.track_before_detect.max_cpis: 8`
  5. `process.detection.enable: true`
  6. `process.tracker.enable: true`

## Active clutter, interference, and tracking filters

### Nearby and stationary rejection

Under **Settings → Radar → Nearby and stationary rejection**:

- **Delay scale** (`process.delay_reference_sample_rate_hz`, default `2000000`
  Hz): keeps configured delay bins anchored to a fixed physical distance so
  multi-illuminator lanes scale automatically when sample rates differ. Switch
  to **Legacy lane-local sample bins** only for compatibility with older
  unscaled configurations.
- **Minimum excess path** (`process.detection.minDelay`, default `5` bins):
  ignores detections closer than this transmitter→target→receiver excess path.
- **Near-zero Doppler exclusion** (`process.detection.minDoppler`, default `15`
  Hz): ignores detections inside ± this Doppler frequency.

### Active persistent clutter filter (`stationary_clutter`)

Under **Settings → Receiver → Persistent tracker recovery → Persistent clutter
filter** (`process.tracker.initiate.stationary_clutter`), VectorWarp learns a
radar-only occupancy map of recurring clutter cells without adding a global
zero-Doppler detector notch:

- **`enable`** (default `false` across all profiles, including `gpu-resident` —
  see [GPU acceleration](GPU_ACCELERATION.md)): requires
  `process.tracker.enable: true`.
- **`persistence_cpis`** (`2`–`65535`, template default `12`; e.g., `60` = 30 s
  at 0.5 s CPI): repeated observations required before a cell blocks new track
  births and conservatively quarantines/retires stationary tracks. Established
  moving tracks associate before this gate and continue through learned cells
  normally; raw CFAR detections are unaffected.
- **`max_doppler_hz`** (`0`–`10000`, default `0`): maximum absolute Doppler
  band learned as stationary clutter. `0` covers the full configured Doppler
  span.

### Advanced clutter, waveform conditioning, and coherent combining

Additional opt-in DSP options are available under **Settings → Radar** and
**Settings → Experimental** (all disabled by default unless noted):

- **Sliding ECA (`process.clutter.sliding_eca`):** updates clutter weights in
  overlapping temporal sub-windows within each CPI (`enable`, `min_lag`,
  `max_lag`, `window_ms`, `step_ms`, `diagonal_loading`) on CPU and Vulkan
  GPU-resident lanes to track time-varying clutter. Requires a dedicated
  reference channel (not `array_eigenbeam`).
- **Sparse ECA-CD (`process.clutter.sparse_eca_cd`):** sparse coordinate-descent
  delay/Doppler clutter cancellation on CPU and Vulkan GPU-resident lanes.
- **OFDM reference conditioning (`process.clutter.ofdm_reference`):**
  modulation-agnostic OFDM reference conditioning (`enable`,
  `occupied_bandwidth_hz`, `block_fft_size`, `reciprocal_regularization`,
  `max_spectral_boost_db`, `local_median_bandwidth_hz`,
  `equalize_reference_for_eca`, `min_multipath_delay_bins`,
  `max_multipath_delay_bins`, `eca_deconv_regularization`) for wideband OFDM
  illuminators on CPU and Vulkan GPU-resident lanes.
- **Multi-channel coherent combining (`process.multi_illuminator.multi_channel_coherent`):**
  experimental coherent phase combining across co-located illuminator lanes / RF
  carriers sharing one capture clock (distinct from receiver array-element
  combining under `process.surveillance_fusion`).

### Advanced / Experimental: Doppler-ridge birth filter (`doppler_ridge_clutter`)

Under **Settings → Experimental → Experimental Doppler-ridge birth filter**,
`process.tracker.initiate.doppler_ridge_clutter` (`enable: false` by default,
`persistence_cpis: 12`, `doppler_tolerance_hz: 3`,
`minimum_delay_separation_km: 0.25`) learns narrow-Doppler interference
spanning a broad delay range without assuming fixed 60/120/180 Hz harmonics,
blocking only new track births on persistent rows while letting existing tracks
cross normally. It requires enabled detection and tracking, is unavailable with
non-canonical resident coherent or snapshot processing, and remains
experimental pending whole-pass false-track and missed-target qualification.

## Display and time-based max-hold decay

Configure browser presentation under **Settings**:

- **Max-hold decay (`display.max_hold_decay_db_per_second`):** under
  **Settings → Radar → Display**, sets the fade rate in dB/s for the
  **Decaying max-hold** view (`/display/signal?view=maxhold`). Default is `1`
  dB/s; valid range is `0` to `20` dB/s. Setting `0` holds maxima indefinitely
  until the view, selected lane, or map axes reset; setting `0.001` fades 3.6 dB
  per hour. Decay uses the browser's monotonic wall clock rather than frame
  counts, so fade speed is independent of CPI interval. Editing only `display`
  settings changes the save button to **Save display** and applies immediately
  without restarting the radar processor.
- **Distance viewing:** browser-local switch at the top of **Settings** (or
  append `?distance_view=1` to any URL) that enlarges labels, plots, and status
  indicators for wall monitors and kiosks.

## ADS-B, MLAT, and Drone Remote ID

### ADS-B and MLAT

Open **Settings → Aircraft** (`truth.adsb`) to enable aircraft comparison and
choose sources. VectorWarp can use local `readsb` or `dump1090` data, remote
`tar1090` servers, and configured online exchange sources (`adsb.fi`,
`adsb.lol`). Multiple sources are read in parallel and the newest fresh
aircraft position wins without blending.

For a remote `tar1090` server, enter its base address, for example:

```text
http://receiver/tar1090
```

VectorWarp reads the server's aircraft data and keeps the winning source on
each aircraft record. The **Diagnostics → Health** view and ADS-B status report
update age, request time, failures, contribution counts, and which source
supplied each position. Opt-in FAA NACp truth-uncertainty evaluation
(`truth.adsb.uncertainty_association.enable: true`, disabled by default) accounts
for navigation accuracy categories on `ADSB_DIRECT`/`ADSR` records (not MLAT or
TIS-B), and **Settings → Aircraft** can optionally enable **Planespotters.net**
aircraft thumbnails in the Map Aircraft drawer
(`truth.adsb.aircraft_photo_provider: planespotters`). On macOS, local discovery
also checks Homebrew and
`~/Library/Application Support/VectorWarp/adsb/<decoder>/aircraft.json` paths
(see [macOS local ADS-B feeds](MACOS.md#local-ads-b-feeds)).

### Drone Remote ID (experimental)

Open **Settings → Experimental → Drone Remote ID** (`truth.remote_id`) to
overlay nearby cooperative drone broadcasts alongside ADS-B and radar tracks:

- **How ingestion works:** VectorWarp polls a local or remote HTTP(S) Remote ID
  feed (default `source: '127.0.0.1:8754'`; automatically appends
  `/data/remoteid.json` if omitted and expects `schema_version: 1` JSON with
  `now` and `drones[]`). Run a compatible receiver daemon — such as an
  externally deployed `vectorwarp-remote-id.service` or local OpenDroneID
  Bluetooth/Wi-Fi HTTP bridge — on that endpoint. VectorWarp's core package
  polls the HTTP feed and does not bundle the Bluetooth/Wi-Fi receiver daemon.
- **Hardware inputs:** built-in or USB Bluetooth (for BLE Remote ID) and/or a
  dedicated Wi-Fi adapter in monitor mode (`wifi_enabled` is a read-only status
  field set when a dedicated monitor-mode adapter is configured).
- **Settings and defaults (`truth.remote_id`):**
  - `enabled`: `false` (off by default; edits save live without restarting the
    radar processor).
  - `source`: `'127.0.0.1:8754'` (HTTP/HTTPS address without credentials or query).
  - `poll_interval`: `0.5` s (`0.1`–`10` s).
  - `source_timeout`: `1.2` s (`0.1`–`10` s).
  - `smoothing_window`: `4` updates (`2`–`64`, used to estimate bistatic Doppler).
  - `max_position_age`: `10` s (`0.1`–`300` s).
- **Display appearance:** cooperative drones appear as cyan diamond markers on
  the **Live radar** delay–Doppler plot (`/`) and as drone markers with a
  **Remote ID drones** count card on **Map** (`/display/locations`). Remote ID
  is live-only and disabled during recording replay; like ADS-B, it is an
  overlay/evaluation input and never enters radar detection or tracking.

## Causal-funnel evidence collection

Open **Settings → Radar → Evidence collection → Causal-funnel evidence**
(`process.evidence.causal_funnel`) to record bounded, strictly truth-blind
candidate and tracker lifecycle diagnostics for offline analysis:

- **What it records:** per-CPI candidate generation, association residuals,
  gate rejections, track seeding/confirmation/expiry events, and exact capture
  sample lineage (`schema: vectorwarp-causal-funnel-frame-v2`). The recorder
  actively rejects any truth-shaped fields (`adsb`, `icao`, `flight`, `lat`/`lon`,
  etc.) so the corpus remains strictly radar-only.
- **Settings and defaults:**
  - `enabled`: `false` (off by default). Requires single-lane resident tracker
    processing (`auto` or `gpu-resident`, `process.multi_illuminator.enabled: false`,
    `process.tracker.enable: true`) and a valid `network.ports.causal_funnel`
    (default `3008`).
  - `api_ingest_enabled` (optional boolean): allows local API-side ingest
    separately from native socket tracing.
  - `epoch_id`: `"causal-funnel-v1"` (8–64 safe characters identifying one
    collection run; creates `<epoch_id>.manifest.json`).
  - `path`: `"/var/lib/vectorwarp-api/causal-funnel"` on Linux
    (`<VECTORWARP_MACOS_STATE>/causal-funnel` on macOS); must be an absolute
    directory path (created with mode `0700`, files `0600`).
  - Retention and queue bounds: `max_candidates: 32` (`1`–`64`),
    `max_queue: 32` (`1`–`1024`), `max_queue_mb: 16` (`1`–`1024`),
    `max_file_mb: 16` (`1`–`1024`), `max_files: 8` (`1`–`128`). Active files
    rotate at `max_file_mb` as `<epoch_id>-000000.jsonl`, retaining at most
    `max_files`.
- **When to enable vs. leave off:** leave **off** for ordinary live operation
  (enabling it disables canonical full-GPU resident live mode and adds
  diagnostic serialization). Enable it temporarily when diagnosing tracker
  birth rejections, association gates, or offline replay evidence, and inspect
  status via `/api/evidence/causal-funnel/status`.

## Multi-node federation

Multiple VectorWarp computers (with any mix of receivers, sample rates, and
illuminators) can be paired into one unified read-only portal:

1. Open **Settings → Connectivity → Local radar nodes** on the portal/coordinator
   host.
2. Enter another VectorWarp node's private IPv4, loopback, tailnet, or unscoped
   local IPv6 address and API port (e.g., `192.168.1.20:3000`), then select
   **Add node**. VectorWarp probes the peer's identity and capabilities before
   saving the registry (`nodes.json`, mode `0600`).
3. Open **Map** (`/display/locations`), which defaults to **`Fusion / All`**
   across all federated nodes and enabled channels — combining sites, bistatic
   track ellipses, detections, independent fused radar positions (coherent
   multi-site fusion, cooperative track/detection fusion, 2-site altitude
   envelopes, 4+ site S-D branch resolution, horizontal clutter quarantine, and
   suspicious-track ledger), live aircraft associations, and merged 24-hour
   coverage. **System** (`/controller`) shows combined fleet health with
   per-node provenance, and the channel selector lets you inspect any remote
   node's individual lanes.

### Track forwarding and OPRS evaluation events

- **TCP track forwarding (`network.tracker_forward`):** under **Settings →
  Connectivity**, optionally forwards radar tracks over TCP (`enabled`, `host`,
  `port`, `annotate_adsb`, `unassisted`) to external consumers.
- **OPRS evaluation events (`BLAH2_OPRS_EVENTS_PATH`):** when set, emits
  structured radar evaluation events compatible with the `oprs/` scorecard
  tooling.

Federation is strictly read-only: remote settings, capture control, replay, and
deletion stay local to each node. For coordinator-only portals
(`VECTORWARP_NODE_ROLE=coordinator`), explicit node IDs (`VECTORWARP_NODE_ID`),
and security bounds, see [Hardware-agnostic read-only node federation](node-federation.md).

## Recording

### Manual recording

Select **Start recording** on the Live radar page (or press **Space**) to
capture raw IQ. Select it again to stop. The recording appears on the
**Recordings** page (`/display/recordings`) with its time, length, size,
receiver, channels, and associated aircraft.

### Automatic aircraft clips

Open **Settings → Recording → Automatic aircraft IQ clips** (`capture.aircraft_clips`).
Enable automatic recording and set the pre-roll, post-roll (combined ≤ 10 s),
aircraft slant range, elevation, and minimum time between clips. Eligible
aircraft passes create labeled clips without changing manual recording.

The nested **Unmatched aircraft-like motion** option
(`capture.aircraft_clips.unmatched_motion`) records an operational track only
after normal ADS-B association has run and the track remains unassociated. Its
empirical score is learned from this installation's retained ADS-B-associated
tracks. Before that cohort exists, the optional kinematic fallback additionally
requires measured-fraction and bistatic-delay-motion gates and labels that
scoring basis in the recording metadata. Both paths require nontrivial net delay
motion, a bounded delay-line residual, and agreement between measured delay rate
and channel-scaled Doppler. Minimum score, measured CPIs, duration, absolute
Doppler, and an independent clip interval bound false or repetitive captures.
The trigger uses the same disk floor, full-passband recorder, pre/post-roll,
queue coalescing, and retention policy (`save.retention`) as ordinary aircraft
clips. It is off by default and does not classify the recorded object as an
aircraft.

### Share a recording

On the **Recordings** page, expand a finished recording and select **Share
recording**. On the radar computer, VectorWarp opens the recording folder with
that recording selected. From another device, it downloads a portable `.vwr`
package containing the IQ, receiver and processing configuration, array
geometry, ADS-B timeline, and recording metadata.

## Replay

On the **Recordings** page, expand a recording and select **Replay recording**.
VectorWarp loads the configuration packaged with that recording and starts the
replay without opening a physical SDR.

Use the floating playback bar to pause, resume, scrub, rewind, or skip forward.
Live radar, maps, displays, and aircraft information follow the selected replay
time.

## Web interface overview

VectorWarp's browser interface is organized around five primary navigation views
(**Live radar** `/`, **Map** `/display/locations`, **System** `/controller`,
**Recordings** `/display/recordings`, and **Settings** `/display/configuration`)
plus analysis and diagnostics pages (**Radar plots** `/display/detection`,
**Current detections** `/display/detections`, **Tracks** `/display/tracks`,
**Signal analysis** `/display/signal`, **Statistics** `/display/statistics`,
**Diagnostics** `/display/diagnostics`, and **Array calibration**
`/display/calibration`). See the [Web interface guide](WEB_UI.md) for every
route, overlay control, and redirect alias.

## Confirm the radar is running

After setup or replay starts, check:

1. The header shows **RADAR ONLINE**.
2. The Live radar frame (`/`) continues to update.
3. **Settings → Receiver** status matches the saved receiver settings.
4. **Diagnostics → Timing** (`/display/diagnostics?view=timing`) shows CPI
   processing time within your configured `process.data.cpi` interval.
5. ADS-B shows **ONLINE** when aircraft comparison is enabled.
6. The **Recordings** page (`/display/recordings`) shows existing recordings
   and active captures.

## Commands

```text
vectorwarp          Open the browser interface
vectorwarp start    Start VectorWarp
vectorwarp stop     Stop VectorWarp
vectorwarp restart  Restart VectorWarp
vectorwarp status   Show service status
vectorwarp logs     Show service logs
vectorwarp help     List commands
```

For a Homebrew-managed macOS service, use `brew services start vectorwarp`,
`brew services stop vectorwarp`, or `brew services restart vectorwarp`.

For source installation, see [Install VectorWarp](INSTALL.md).

## Report a problem

Open **Settings**, select **Report an issue**, describe what happened in the
comments box, and choose **Send report**. VectorWarp builds a structured,
sanitized diagnostic JSON payload (software/OS/receiver/GPU/error metadata —
explicitly excluding full configuration, raw logs, coordinates, serial numbers,
IP addresses, callsigns, and IQ data), lets you inspect it with **View report**
or **Copy report**, and submits it directly to the VectorWarp report relay
(returning an opaque Report ID). You can also open a manual
[GitHub issue](https://github.com/mickeyslaven/blah2-VectorWarp/issues).
