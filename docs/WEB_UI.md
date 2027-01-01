# Web interface guide

VectorWarp serves its browser interface from the local API (default port `3000`). The top navigation bar links to **Live radar**, **Map**, **System**, **Recordings**, and **Settings** while showing live `RADAR` and `ADS-B` service indicators.

When multiple illuminator lanes or federated nodes are configured, a channel/node selector appears in the page header or toolbar so you can inspect an individual RF lane or a combined view. For configuration details behind these views, see [Set up VectorWarp](SETUP.md).

## Route overview

| Route | Redirects / aliases | Page title | Purpose |
|---|---|---|---|
| `/` | `/display/map` | Live radar | Live bistatic delay–Doppler map, VectorWarp Fusion View, and target overlays |
| `/display/detection` | `/display/detection/delay`, `/display/detection/doppler`, `/display/detection/delay-doppler` | Radar plots | Scatter and time-history plots (`?view=range-doppler`, `?view=range`, `?view=doppler`) |
| `/display/locations` | `/map`, `/display/site` | Map | 3D airspace map defaulting to **`Fusion / All`** across all enabled lanes and federated nodes |
| `/display/detections` | — | Current detections | Live per-frame CFAR detections table and summary |
| `/display/tracks` | — | Tracks | Active, tentative, and coasting radar tracks with delay/Doppler history |
| `/display/signal` | `/display/spectrum`, `/display/maxhold` | Signal analysis | Reference spectrum (`?view=spectrum`) and decaying max-hold (`?view=maxhold`) |
| `/display/statistics` | `/display/evaluation` (→ `?tab=adsb`) | Statistics | Pass yields, measured track coverage, and Live ADS-B comparison (`?tab=results`, `?tab=adsb`) |
| `/display/diagnostics` | `/diagnostics`, `/display/activity`, `/display/timing`, `/display/health` | Diagnostics | Consolidated Activity, Timing, and Health views (`?view=activity`, `?view=timing`, `?view=health`) |
| `/display/calibration` | — | Array calibration | Installed-array manifold recorder status, eigenbeam stability, and azimuth coverage |
| `/display/recordings` | — | Recordings | Manual and automatic IQ clips, `.vwr` sharing/import, and browser replay |
| `/controller` | `/display`, `/display/overview` | System | Local and federated system status hub, view index, and Developer API links |
| `/display/configuration` | `/settings` | Settings | Setup assistant (`?setup=1`), configuration tabs, Distance viewing toggle, and issue reporting |

> [!NOTE]
> On a fresh unconfigured installation (`capture.device.type: Unconfigured`), visiting `/` redirects to `/display/configuration?setup=1` so the setup assistant can discover connected receivers first.

## Everyday views

### Live radar (`/`, `/display/map`)

The primary operational display shows the current bistatic delay–Doppler surface for the selected lane along with real-time target overlays:

- **View selector:** switch between **Automatic**, **VectorWarp Fusion View** (multi-site/multi-lane fusion scope with collapsible diagnostics drawer), and **Selected channel** (single-lane delay–Doppler map).
- **Radar markers:** filter overlays to **Detections + tracks**, **Tracks only**, or **Detections only**.
- **Overlay legend:** raw CFAR **Detection**, active **Radar track**, **Coasting** track, altitude-colored **ADS-B position**, and cyan diamond **Remote ID** markers (shown automatically when `truth.remote_id.enabled: true`).
- **Overlay preservation:** even if a delay–Doppler heatmap is unavailable, detections, active tracks, coasting tracks, ADS-B, and Remote ID overlays remain visible.
- **Radar view menu & controls:** the view grid icon switches directly between **Live delay–Doppler** (`/`), **Decaying max-hold** (`/display/signal?view=maxhold`), **Range over time** (`/display/detection?view=range`), **Doppler over time** (`/display/detection?view=doppler`), and **Range–Doppler** (`/display/detection?view=range-doppler`). Press **Space** (or select **Start recording**) to capture raw IQ, and use **Fullscreen** (including in-page fullscreen on iOS Safari) for dedicated displays.

### Map and Fusion (`/display/locations`, `/display/site`, `/map`)

The interactive 3D MapLibre airspace view plots sites, aircraft, radar evidence, and coverage:

- **`Fusion / All` default:** when multiple illuminators or federated nodes are present, `/display/locations` defaults to **`Fusion / All`**, combining sites, bistatic track ellipses, detections, independent fused radar positions, federated live aircraft associations, and merged 24-hour coverage across all enabled illuminators and federated nodes. Use the channel selector to narrow to an individual lane or node.
- **Options drawer (`Map layers`):**
  - **Background:** **Aerial imagery + roads** (uses installed offline packs when available) or **Street map + terrain**.
  - **Radar ellipses:** **Show confirmed tracks** or **Hidden** (display-only; radar association continues).
  - **ADS-B aircraft:** **All aircraft**, **Radar tracked** (radar-associated only), or **None** (clean radar-only view).
  - **24 h observed radar reach** & **Coverage altitude:** toggle measured track-coverage sectors and filter by altitude band (**All altitudes**, **0–10,000 ft**, **10–20,000 ft**, **20–30,000 ft**, **30–40,000 ft**, **40,000+ ft**).
  - **Auto-select radar matches:** automatically focus the latest radar-associated aircraft.
  - **Diagnostic position envelopes:** display non-operational diagnostic fusion uncertainty envelopes (such as 2-site altitude envelopes from multi-illuminator and federated geographic fusion; operational fixes render as tracks rather than diagnostic envelopes).
- **Overlays & inspection:** shows bistatic track ellipses, detections, gold bearing estimates and uncertainty corridors (when bearing output is enabled; see [Bearing and bistatic geolocation](BEARING_GEOLOCATION.md)), 3D aircraft models with altitude-colored flight trails, and Remote ID drone markers with count summary. Stationary-clutter tracks and unpublishable bearing records are hidden by default (append `?showStationary=1` to inspect them); horizontal clutter-quarantined fusion tracks are unconditionally excluded from operational fusion output. Select any aircraft to open the **Aircraft** drawer with flight telemetry, association details, and optional Planespotters.net aircraft photos.
- **Kiosk and mobile support:** supports touch pinch-zoom, rotation, fullscreen, collapsible mobile drawers (below 760 px width), and enlarged **Distance viewing** typography.

### Recordings (`/display/recordings`)

Manage raw IQ captures and portable replay packages:

- Filter by **All recordings**, **Aircraft clips**, or **Manual**, and sort by **Newest first**, **Oldest first**, **Largest first**, or **Smallest first**.
- Expand any recording to inspect its receiver metadata, associated aircraft, and storage size, then **Replay recording** (with a floating pause/scrub/rewind/skip playback bar across all displays), **Share recording** (opens the folder locally or downloads a portable `.vwr` bundle remotely), or **Delete recording**.
- Use **Import recording** to upload a complete `.vwr` replay package or a legacy `.blah2iq` / `.mchq` recording.

### Statistics and Radar validation (`/display/statistics`, `/display/evaluation`)

Evaluates radar performance and aircraft pass coverage across two tabs:

- **Results (`?tab=results`, default):** deduplicated union and per-channel detection/tracking pass yields, measured track coverage, internal track gaps, and per-channel comparison bars. In **Distance viewing** kiosk mode, the page schedules a periodic 4-hour clean reload for long-lived wall displays.
- **Live ADS-B comparison (`?tab=adsb`, also reached via `/display/evaluation`):** live comparison between radar detections/tracks and ADS-B truth (evaluation only; ADS-B never enters radar inference).

## Analysis and signal views

### Radar plots (`/display/detection`)

Consolidated detection scatter and history plots selected via `?view=` (or legacy redirect paths):

- **Range–Doppler** (`?view=range-doppler`, default; legacy `/display/detection/delay-doppler`): current bistatic range (km) vs. Doppler (Hz) scatter view.
- **Range over time** (`?view=range`; legacy `/display/detection/delay`): bistatic range history over timestamps.
- **Doppler over time** (`?view=doppler`; legacy `/display/detection/doppler`): bistatic Doppler history over timestamps.

### Current detections (`/display/detections`)

Lists live per-frame CFAR detections (delay, Doppler, SNR, and association status) for the selected lane alongside active detector parameters.

### Tracks (`/display/tracks`)

Displays tentative, confirmed, and coasting tracks with range/Doppler histories, measurement counts, and interactive track plots.

### Signal analysis — Spectrum and Decaying Max-Hold (`/display/signal`)

Consolidated RF and ambiguity signal views selected via `?view=`:

- **Reference spectrum** (`?view=spectrum`, default; alias `/display/spectrum`): live frequency spectrum history for monitoring illuminator signal presence and tuning.
- **Decaying max-hold** (`?view=maxhold`; alias `/display/maxhold`): client-side decaying maximum-hold delay–Doppler surface built from the selected lane's live `/api/map` frames. Each cell retains `max(current_dB, previous_dB - rate * elapsed_seconds)` using a monotonic browser clock so fade rate stays independent of CPI cadence. Configure the decay rate via `display.max_hold_decay_db_per_second` in **Settings → Radar → Display** (default `1` dB/s, `0`–`20` dB/s; `0` holds until the view, lane, or map axes reset).

### Array calibration (`/display/calibration`)

Inspects installed-array manifold calibration state for coherent multi-channel receivers:

- Bounded manifold-recorder sample counters, rotation status, and azimuth coverage.
- Reference eigenbeam coherence and inter-channel phase/amplitude stability.
- Active static detection and bearing manifold file status.

For offline manifold fitting and heading/channel-order surveys, see [Bearing and bistatic geolocation](BEARING_GEOLOCATION.md).

## Diagnostics, System, and Settings

### Diagnostics (`/display/diagnostics`, `/diagnostics`)

Consolidated operational diagnostics across three tabs (with direct redirect aliases):

- **Activity** (`?view=activity`, default; alias `/display/activity`): live event and detection/track activity stream.
- **Timing** (`?view=timing`; alias `/display/timing`): per-stage CPI timing plots (clutter, ambiguity, detection, tracking, and presentation latency) to verify real-time margin against your CPI interval.
- **Health** (`?view=health`; alias `/display/health`): processor, receiver, GPU backend/qualification, ADS-B, Remote ID, storage, and capability health checks.

### System / Controller (`/controller`, `/display`, `/display/overview`)

Central status dashboard showing the active receiver summary, local and federated node fleet health (see [Multi-node federation](node-federation.md)), quick links to every Everyday, Analysis, and Advanced signal diagnostics page, and a collapsible **Developer API** list (`/api/map`, `/api/detection`, `/api/tracker`, `/api/bearing`, `/api/statistics`, `/api/array-calibration/status`, `/api/locations`, `/api/timing`, `/api/iqdata`, `/api/timestamp`). Additional operational JSON endpoints serve multi-site/cooperative fusion, federated views, Remote ID status, suspicious-track ledger diagnostics, and causal-funnel evidence status.

### Settings (`/display/configuration`, `/settings`)

Browser-based configuration editor with live validation, search, and **Edited only** filtering:

- **Display → Distance viewing** (top of Settings, or `?distance_view=1` on any view): browser-local switch that enlarges metrics, labels, plots, and status indicators for wall monitors and kiosks.
- **Configuration tabs:** **Receiver** (hardware, tuning, sites, replay provenance, persistent tracker recovery, receiver software setup/status), **Array** (visual layout, reference tuning, array combining including `noncoherent` / `coherent_beam_bank` / `noise_whitened_beam_bank` / CPU `lcmv_beam_bank`, and bearing for coherent multi-channel receivers), **Radar** (Display max-hold decay, clutter removal including Sliding ECA — plus Sparse ECA-CD, FM/HD Radio conditioning, OFDM reference conditioning, and ATSC remodulation controls when those keys are present in config — detection, nearby and stationary rejection, multi-CPI integration and track-before-detect, tracking, processing hardware, and evidence collection), **Aircraft** (ADS-B sources, optional Planespotters.net aircraft photos, and opt-in FAA NACp truth-uncertainty comparison when configured), **Recording** (automatic aircraft clips, unmatched motion clips, folder, and storage retention), **Experimental** (Drone Remote ID, RF channel extraction including one-click `200 kHz` FM / `396 kHz` US FM + NRSC-5 HD Radio / `6 MHz` ATSC 1.0 lane presets, per-lane FM/HD and ATSC reference selectors with live toolbar status badges, and multi-channel coherent combining, Doppler-ridge birth filter, experimental phase-coherent integration, complex CAF export, target-protected reference, array calibration corpus, and diagnostic exports), and **Connectivity** (API IPv4 address, service ports, TCP track forwarding, and Local radar nodes). Each tab keeps routine controls visible and tucks lower-level parameters under collapsible **Technical controls** disclosures.
- **Save behavior:** display-only edits (such as `display.max_hold_decay_db_per_second`) show **Save display** and apply immediately without restarting the radar processor; Remote ID edits also apply without restarting capture. **Save for later** stores configuration changes without restarting radar; **Save & Restart** (or **Apply & Restart** when receiver changes are pending) applies changes and restarts processing.
- **Report an issue:** previews and submits a structured, sanitized diagnostic JSON payload (software/OS/receiver/GPU/error metadata plus your comments — explicitly excluding full configuration, raw logs, coordinates, serial numbers, IP addresses, callsigns, and IQ data) to the VectorWarp report relay, with **Copy report** and an optional manual GitHub issue link.
