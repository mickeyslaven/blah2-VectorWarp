# VectorWarp benchmark follow-up · December 7, 2026

![VectorWarp benchmark results](vectorwarp-benchmark.png)

- **Same-recording CPU speed.** Current VectorWarp (`c406ea84`) was **2.40× faster at ±800 Hz and 2.12× faster at ±2,400 Hz** than the pinned upstream `30hours/blah2` (`c821bee`) components with IQ reading and decoding included. After reading, the ratios were **2.79× and 2.28×**.
- **Version history.** Current (`c406ea84`) was **1.95× and 1.54× faster than `v0.1.0`** (`e9cd61e8`) with IQ reading included on the same KrakenSDR recording (**2.22× and 1.62×** after reading). This is an as-versioned comparison because the older decoder omits per-channel gain equalization. Recent-version medians (`v0.1.14`, `v0.1.38`, `c406ea84`) were essentially flat, and the wider ±2,400 Hz profile's p95 regressed on `c406ea84` (`75.24 ms` after read / `83.00 ms` with read) versus `v0.1.38` (`55.80 ms` / `63.81 ms`).
- **Five-lane live workload.** Live HomePortal `v0.1.42` processed **five processing lanes from two USRP B210 inputs at 30.72 MS/s per input**. In the first sampled 70-second IQ window, published CPI timing (starting after capture preparation) was **339.64 ms median, 406.90 ms p95, 462.09 ms maximum**, with **0 of 140 published CPI times above 500 ms**. Capture-era telemetry from the same configuration recorded **11.93 million evaluated phases** (`11,926,840`) across coherent accumulation depths of 2, 4, and 8 CPIs.
- **Five-lane replay.** Both Strix `c406ea84` resident replay runs published all 230 lane frames (46 complete 500 ms windows × 5 lanes) and reached recorded EOF. The inclusive cycle timer (including `223–248 ms` host capture preparation on replay) exceeded 500 ms in **24/37 paced (`506.26 ms` median, `547.23 ms` p95) and 35/37 unpaced (`540.70 ms` median, `557.82 ms` p95)** retained cycles. Both runs then failed EOF shutdown due to a shared-source consumer-thread lifecycle bug fixed in the subsequent `v0.1.43` release candidate commit. CPU and portable-GPU attempts expired before finishing, so there is no qualified five-lane backend speedup.

## Candidate provenance vs. benchmarked commit

Every Strix timing measurement in this report was produced by exact commit `c406ea84b46271f7db5cbdf1c513e3144cf8c898` (and live HomePortal cadence was observed on deployed `vectorwarp-0.1.42-1.fc43.x86_64`). The `v0.1.43` release candidate adds a targeted follow-up commit on top of `c406ea84` containing:

1. The isolated shared-source EOF shutdown fix in `src/blah2.cpp` (shutting down `multiRadar`, `multiGpuChannelizer`, and `multiSharedSource` on the consumer thread before that thread exits so Linux `PR_SET_PDEATHSIG` does not prematurely kill role-rebound workers while preserving strict shutdown checks) plus a focused regression test in `test/gpu/TestGpuResidentProcess.cpp`.
2. Enabling full-GPU canonical execution and bounded GPU presentation heatmaps (`publishPresentationMap = !config.fixedPublicationSourceEpoch`) for normal interactive UI file replays (`src/process/pipeline/CanonicalRadar.h`, `src/process/pipeline/CanonicalRadar.cpp`, `src/blah2.cpp`), which also resolves the capture-era HomePortal ATSC `pilot_aided` / `causalContinuationV2` replay startup refusal while keeping strict offline `fixedPublicationSourceEpoch` research runs on `final_products_only` and strict qualification runs unchanged.
3. Auxiliary build/test fixes (`cmake/GpuAcceleration.cmake` standalone `bench/` include path and `test/macos/processor_lifecycle_test.py` local HTTP timeout).
4. This benchmark documentation package (`docs/benchmarks/20261207-v0143-followup/`) and documentation index updates.

Because no DSP kernels, channelizer math, or resident pipeline hot paths were altered after `c406ea84`, all measurements remain strictly attributed to the exact builds that produced them (`c406ea84` and `v0.1.42`).

## KrakenSDR recorded-IQ comparison

Strix replayed the same 563 MHz, 2.4 MS/s physical KrakenSDR recording (`kraken-clip-r12-1792686966262063528-2.mchq`, SHA-256 `1fb6fd9f39f0a39c9dcaedf1059edafa4bf15da8208e132e6559a248a71079ae`), using input 0 for reference and input 1 for surveillance. The source file has five channels and the test processes one pair. Both Doppler profiles used 200 ms CPIs, 256 delay bins (−10 to 245), clutter bins −10 to 200, one worker, four FFT threads, and one thread each for OpenBLAS and OpenMP. The runner alternated variant order across three repetitions and excluded each repetition's first eight windows. Each successful row pools 60 timings from the same 20 steady IQ windows replayed three times. The p95 values are empirical percentiles of these timing observations.

| CPU build (KrakenSDR `2.4 MS/s`, `200 ms`, 1 pair) | ±800 Hz after read p50 / p95 (ms) | ±800 Hz with read p50 / p95 (ms) | ±2,400 Hz after read p50 / p95 (ms) | ±2,400 Hz with read p50 / p95 (ms) |
|---|---:|---:|---:|---:|
| Upstream blah2 components `c821bee` | 77.56 / 83.26 | 85.37 / 90.95 | 120.59 / 127.86 | 128.48 / 135.71 |
| VectorWarp v0.1.0 `e9cd61e8` | 61.66 / 75.34 | 69.30 / 82.87 | 85.75 / 94.96 | 93.58 / 102.84 |
| VectorWarp v0.1.14 `4f6734e7` | 28.31 / 37.91 | 36.08 / 45.65 | 53.89 / 57.47 | 61.84 / 65.24 |
| VectorWarp v0.1.38 `7e872c0d` | 27.87 / 37.71 | 35.54 / 45.37 | 53.85 / 55.80 | 61.71 / 63.81 |
| Current VectorWarp `c406ea84` | **27.78 / 37.52** | **35.52 / 45.16** | **52.83 / 75.24** | **60.68 / 83.00** |

**Timing boundaries.** After-read time starts when decoded IQ is available and includes sample extraction, spectrum, clutter cancellation, ambiguity processing, detection, tracking, and the corresponding JSON serialization. With-read time adds reader I/O and decoding per frame before taking the percentile. Both exclude pacing, numerical-oracle validation, and output-file writes. Median read and decode time across the CPU rows was 7.62–7.91 ms. Cross-version ratios compare the reported medians.

**Configuration and outputs.** Upstream `bench-upstream` links pinned upstream DSP components into the common harness and uses the current input adapter. Current (`c406ea84`) and `v0.1.38` apply per-channel gain equalization. `v0.1.0` and `v0.1.14` omit it and use a separate golden-map reference. On the first packet the reference and surveillance gains differed by 5.7 dB, which produces a surveillance amplitude scale of about 0.519 with equalization. The after-read ratios against `v0.1.0` are 2.22× and 1.62×. They describe the measured as-versioned pipelines on the same recorded bytes. Current's wider-profile p95 increase versus `v0.1.38` appeared in all three repeats.

The upstream and current runs requested the same geometry and processing stages, with different detector and tracker outputs. The upstream comparison showed detection-count or coordinate differences on 81 of 84 frame observations per profile, including warmup, and emitted no track rows on these runs. The tested VectorWarp CPU versions agreed on detection positions and reported SNR, while track outputs and the serialized schemas differed. The `v0.1.0` harness timed IQ serialization and omitted that field from its output comparison file. These checks describe output differences and do not measure aircraft detection or tracking accuracy.

**GPU controls.** Current portable GPU (`c406ea84`) passed the current CPU output comparison on both profiles. It took 93.99 and 113.27 ms median after read, or 101.54 and 120.94 ms with read. Current CPU was faster on both. The `v0.1.0` explicit GPU test fell back, and the current one-CPI resident route failed its startup map oracle. Those attempts supply no valid GPU speed comparison. The separate eight-CPI resident heatmap diagnostic used a different tracker profile (`M=4, N=25, delete=10`). Its with-heatmap medians were **16.52 and 16.58 ms**, versus **14.59 and 14.75 ms** without heatmap, with matching serialized detection and track fields between the two settings.

## B210 live workload and coherent processing

The hardware USRP B210 recording (`20261206-235654-1796619414740413746.usrp.blah2iq`, SHA-256 `acd03ab13b5c8948dad139a3c953458b588eed7934db30b70977203bae465a5c`) contains 721,350,612 samples per input at 30.72 MS/s, or 46 complete 500 ms windows and 14,790,612 trailing samples across two B210 inputs feeding five ATSC 1.0 lanes. Capture-era telemetry covers the same 46 windows on all five lanes, using the resident fixed-publication path. The live configuration hash remained identical during both cadence observations. The live and replay phase counts describe computed work. Differences in opportunities and coherent histories prevent a matched phase-quality comparison.

| Coherent depth | Live phases tested (`v0.1.42`) | Live families published | Strix five-lane replay phases tested (`c406ea84`) | Strix replay families published |
|---|---:|---:|---:|---:|
| 2 CPIs | 2,611,976 | 199 | 2,657,452 | 219 |
| 4 CPIs | 4,109,840 | 420 | 3,479,896 | 340 |
| 8 CPIs | 5,205,024 | 623 | 3,486,384 | 398 |
| Total | **11,926,840** | **1,242** | **9,623,732** | **957** |

Four live lanes evaluated depth-eight phases. The fifth evaluated depths two and four during this capture. Both five-lane replay modes had the same aggregate phase/family counts and each emitted 3,593 detection rows and 1,187 track rows. Families and track rows can recur across CPIs. These are execution counts and cannot establish the number of aircraft or a detection-quality improvement.

| HomePortal live observation (`v0.1.42`, 5 lanes @ 30.72 MS/s) | Contiguous intervals | Published CPI p50 (ms) | p95 (ms) | Max (ms) | Above 500 ms |
|---|---:|---:|---:|---:|---:|
| First cadence sample | 140 | 339.64 | 406.90 | 462.09 | 0 |
| Second sample with stage timing | 140 | 343.51 | 397.14 | 449.80 | 0 |

Each window covers 70 seconds of native IQ on deployed `v0.1.42`, observed over about 60 seconds of polling because the API includes cached history. Intervals were deduplicated by capture epoch and sample positions and had no gaps. The published `cpi` field starts after capture preparation. The API did not expose the inclusive completed-consumer-cycle timer used below, so the live evidence is limited to the observed publication windows and fields.

## B210 replay and input-preparation cost

The conventional offline resident route refused the recorded pilot-aided reference configuration at startup. The measured resident route explicitly selected fixed publication and source epoch 0. It used the archived capture-era config with those changes, selected pacing and lane count, private endpoints, and recorded input. It retained pilot conditioning, clutter, per-lane rates, coherent search settings, and tracking. Offline output used compact maps without the live presentation heatmap. The live route resolved to fixed publication from its live policy configuration. Replay isolation, data delivery, phase opportunities, host, and startup history still differ.

All four measured resident cases published 46 complete source windows per lane. Processing-cycle statistics use the 45 inclusive cycle timings emitted in each case and exclude the first eight, leaving 37; published-stage statistics use the 38 output timings after the first eight publications. Replay has no terminal inclusive-cycle snapshot. The last publication and the last serialized cycle record therefore have different denominators.

| Strix fixed resident replay (`c406ea84`, B210 `30.72 MS/s`) | Lanes | Mean cycle (ms) | Median cycle (ms) | p95 cycle (ms) | Above 500 ms | EOF qualification |
|---|---:|---:|---:|---:|---:|---|
| Unpaced | 1 | 295.89 | 295.35 | 322.05 | 0/37 | Passed |
| Unpaced | 3 | 433.56 | 439.13 | 448.45 | 0/37 | Shutdown failed (fixed post-`c406ea84`) |
| Unpaced | 5 | 536.51 | 540.70 | 557.82 | 35/37 | Shutdown failed (fixed post-`c406ea84`) |
| Paced | 5 | 511.02 | 506.26 | 547.23 | 24/37 | Shutdown failed (fixed post-`c406ea84`) |

The three- and five-lane runs on `c406ea84` failed after publication and recorded EOF. Both five-lane runs used Vulkan resident clutter and ambiguity for all 230 lane publications, with no gaps in source positions or reported terminal dropped samples. The one-, three- and five-lane rows use subsets of the same five-lane configuration and the same 30.72 MS/s raw input. They describe observed lane-count costs on one recording. General scaling and a full matched backend comparison remain unmeasured.

| Five-lane stage p50 | HomePortal native live (`v0.1.42`, ms) | Strix paced replay (`c406ea84`, ms) | Strix unpaced replay (`c406ea84`, ms) |
|---|---:|---:|---:|
| Capture preparation | 0.04 | 223.15 | 248.31 |
| Channelizer wall time | 45.39 | 21.82 | 21.37 |
| Radar | 296.14 | 263.95 | 269.47 |
| Published CPI (after prep) | 343.51 | 286.54 | 290.75 |
| Inclusive completed cycle (incl. prep) | — | 506.26 | 540.70 |

On Strix the replay preparation stage includes host input assembly and sample-format conversion for two 15.36-million-sample input blocks per CPI before GPU submission. Native float capture uses a different ingress path. Preparation is a measured stage, and the available data cannot isolate storage-read latency from its other costs. The Strix stage times after prep are shorter in these observations. The complete-cycle row includes a wider boundary, and independently calculated medians do not add. These are different host and pipeline conditions, which preclude a matched cross-host speed ratio. Paced replay peaked at 171.83 million queued samples per input, including startup backlog.

| Other five-lane B210 attempts (`c406ea84`) | Observed CPI publications | Completed cycle records | Outcome |
|---|---:|---:|---|
| Conventional resident replay | 0 | 0 | Refused configured host reference conditioning |
| CPU, original retention | 9 | 8 | Evidence retention cap |
| Portable GPU, original retention | 9 | 7 | Evidence retention cap |
| CPU, timing-only retention | 44 | 43 | Deadline expired after 152.97 s; processor exited after stop |
| Portable GPU, timing-only retention | 33 | 32 | Deadline expired after 155.95 s; forced stop |

The timing-only trials still performed serialization and drained the output streams while retaining timing evidence only. These incomplete runs are excluded from speedups, p95 comparisons, and completed throughput estimates. Older VectorWarp `v0.1.38` does not support `multi_illuminator` configurations and its single-channel resident route rejects dedicated-reference two-channel B210 input; its version-to-version comparison rests on the matched KrakenSDR runs above.

**EOF shutdown root cause and remediation.** In `c406ea84`, the EOF error was a shared-source control write during final cleanup (`Shared source control write incomplete`). `AutomaticInputRoles` role rebinding occurred in all three failing resident runs (3-lane and 5-lane) and was absent in the clean 1-lane run. Role rebinding recreated `multiSharedSource` on the consumer thread (`t2`), where Linux `PR_SET_PDEATHSIG` delivers `SIGKILL` as soon as the spawning thread exits — before `main()` invoked `multiSharedSource->shutdown()`. The post-`c406ea84` candidate commit moves clean worker shutdown onto `t2` before `t2` exits (preserving strict `Command::quit` handshake, exception propagation, and `PR_SET_PDEATHSIG` orphan protection) with a dedicated worker-thread regression test in `test/gpu/TestGpuResidentProcess.cpp`.

## Published context and reproducibility

VectorWarp already publishes same-IQ equal-range and efficiency campaigns with pinned commits, geometry, and timing rules. This follow-up uses the same comparison approach on a different physical KrakenSDR recording and does not treat those September 2026 figures as a same-recording baseline. B210 live execution and replay are tracked independently of the KrakenSDR speed results. See [Benchmark evidence index](../README.md).

Zhao et al. (2023) report **379 ms for a 50-frame batch** on an NVIDIA RTX 3090 — **7.58 ms/frame amortized batch throughput**. Their timer starts after file reading and ends at CFAR, using different FM IQ, geometry, stage implementations, and batch scheduling. The paper provides useful GPU throughput context; these tests establish **neither a research speed ranking nor an aircraft detection or tracking accuracy improvement**. [Zhao et al., 2023, §4.3 and Tables 3–4](https://doi.org/10.3390/rs15225421)

The pinned build and input identities, public aggregate CSVs, and external Strix archive integrity hashes are indexed in [REPRODUCIBILITY.md](REPRODUCIBILITY.md). GPT-6 Astra Ultra independently reviewed the timing scopes, exclusions, version and input comparability, and publication limits. Sustained operating margin, coherent gain, and aircraft detection or tracking improvements require separate validation against held-out evaluation truth.
