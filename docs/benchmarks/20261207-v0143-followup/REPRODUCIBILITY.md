# Benchmark evidence and reproduction (December 7, 2026 follow-up)

This report uses a physical KrakenSDR single-pair recording for controlled cross-version speed comparisons and a physical USRP B210 recording plus live API observations for five-lane execution. Private raw IQ recordings, deployment configurations, raw per-frame JSON outputs, and host service receipts remain in the external Strix archives and are not committed to GitHub.

## Pinned inputs and builds

| Input or config | SHA-256 |
|---|---|
| KrakenSDR physical IQ `kraken-clip-r12-1792686966262063528-2.mchq` | `1fb6fd9f39f0a39c9dcaedf1059edafa4bf15da8208e132e6559a248a71079ae` |
| USRP B210 physical IQ `20261206-235654-1796619414740413746.usrp.blah2iq` | `acd03ab13b5c8948dad139a3c953458b588eed7934db30b70977203bae465a5c` |
| B210 capture-era config and HomePortal live samples | `485123be8686ef2255acd63d39718c8a35b55ac390ffc6a3683955fb51745545` |
| KrakenSDR ±800 Hz harness profile | `fbd480bd809453e2f851266eec5e5dc3c379a0f7575a3f80714cffb796ec8517` |
| KrakenSDR ±2,400 Hz harness profile | `de9ea8527ea203b29bf6233a058965743d2cdc57dd065b7345cace4e373ca693` |

| Variant | Source commit | Executable SHA-256 |
|---|---|---|
| Upstream `30hours/blah2` components in current harness | `c821bee3f0d27cf20c8447f3d908ef722905a4de` | `27a078f796284549a0765385a8fe62921e534b090018328aad0e6082458300e9` |
| VectorWarp `v0.1.0` | `e9cd61e8d7dc3fdd65238600c8ef0ee17df919db` | `0bab4a3d7ad68cbb3fd387c63b6eee0558008ee4c3f182c3538fb6d544401e03` |
| VectorWarp `v0.1.14` | `4f6734e70be965679c0f25a018ebcbbfdf8aebca` | `9db86b35684f7c26eca2be505ff6578490948b2659d4141aba3c40eeb43fc845` |
| VectorWarp `v0.1.38` | `7e872c0d26ff2d69501732c139f385e1c0a397e5` | `a51843443d35141158121a684231cbd0b5885e8d5c96264d4ca74041cffc52c1` |
| Benchmarked candidate Kraken harness | `c406ea84b46271f7db5cbdf1c513e3144cf8c898` | `589301f649166cd18d2a21c17ecc7515fe2195bebfb125d5d24fe58fd99c6e55` |
| Benchmarked candidate B210 processor | `c406ea84b46271f7db5cbdf1c513e3144cf8c898` | `b7d3484868052ce1fa6ddea4ff07ac25f2b48bb3d810b82918ff2f7257b15a28` |

The Kraken runner branches on decoder generation and verifies each version against its selected golden maps. The current input adapter applies to both the candidate harness (`c406ea84`) and the pinned upstream component build (`c821bee`). `v0.1.38` uses its own gain-equalizing adapter. `v0.1.0` and `v0.1.14` use their corresponding earlier adapters without per-channel gain equalization. The external archives retain the released source bundles and exact harness overlays used in the runs.

## Hardware and toolchain

- **Benchmark host (Strix):** Linux `6.19.10-300.fc44.x86_64`, AMD Ryzen AI Max+ 395 with Radeon 8060S integrated GPU (`4098:5510:0`), CMake Release, GCC `16.2.1`, FFTW `3.3.10`, Vulkan loader `1.4.341.0`, Mesa `26.2.7`. Host background inference services were suspended via the host resource hold before timed runs and verified restored afterward.
- **Live five-lane host (HomePortal):** Deployed package `vectorwarp-0.1.42-1.fc43.x86_64` on NVIDIA RTX 4050 Laptop GPU with USRP B210 (`30.72 MS/s` × 2 inputs → 5 ATSC 1.0 lanes).

## Public aggregate evidence files (committed in this directory)

| File | Content |
|---|---|
| [REPORT.md](REPORT.md) | Full December 7, 2026 benchmark analysis, timing boundaries, exclusions, and context. |
| [vectorwarp-benchmark.png](vectorwarp-benchmark.png) | Summary chart of KrakenSDR CPU speedups and five-lane B210 timing against the 500 ms CPI budget. |
| [kraken-timing-boundaries.csv](kraken-timing-boundaries.csv) | IQ decode, DSP, and serialization timings. Read-plus-pipeline p50 and p95 are calculated from per-frame sums. |
| [kraken-comparison.csv](kraken-comparison.csv) | Receiver, recording hash, version, observed backend, requested profile, pooled after-read p50 and p95, and numerical-check results. |
| [b210-live-coherent-counts.csv](b210-live-coherent-counts.csv) | Capture-time coherent execution counts by lane and processing depth (2, 4, and 8 CPIs). |

## External private Strix archives (not committed to GitHub)

Raw IQ recordings, private configurations, raw per-frame JSON outputs, live/replay timing snapshots, CMake caches, dynamically linked library listings, worker binaries, and host restore receipts are preserved offline in two checksum-verified archives on the benchmark host:

- **Pinned Kraken & build evidence archive** (`411`-file `SHA256SUMS` manifest digest: `63a8c026e4502545209b6d54cd6665e4c52fffcf37608404ccc79a708c3bf9c1`): KrakenSDR `.mchq` fixture, frame CSVs, output JSONL, golden maps, runner scripts, trial summaries, source pins, and binary bundles.
- **B210 recording & replay evidence archive** (`6`-file source `SHA256SUMS` manifest digest: `939f87f7f23542f46db694462b79f889aa2da52b225e26e1535a4ad358603d96`, plus `TAKEOVER-SHA256SUMS`): `20261206-235654-1796619414740413746.usrp.blah2iq`, acquisition/provenance/replay/timeline sidecars, capture-era config, private replay configs, raw timing and illuminator streams, logs, terminal status, and trial receipts.

Per-frame output comparisons check recorded numerical behavior and schemas, with no use of ADS-B in detector or tracker input.
