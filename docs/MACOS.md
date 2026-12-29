# macOS installation and local development

Install the signed package or Homebrew formula using the
[installation guide](INSTALL.md#macos). The package includes CPU processing,
the web application, receiver adapters, recording and replay. Apple Silicon
macOS (ARM64) builds, packages, and runs all three Vulkan/MoltenVK GPU
modules — portable (`blah2-gpu-vulkan.so`), wideband
(`blah2-gpu-wideband-vulkan.so`), and full-GPU resident
(`blah2-gpu-resident-vulkan.so`) — using FP32 plus 48-bit float-float emulated
precision (`ff_*`) with zero `shaderFloat64` requirement and automatic CPU
fallback, and can use a locally attached KrakenSDR.

## Prerequisites

Use Xcode Command Line Tools, Python 3.9 or newer, and a patched Node.js release
(`22.23.4+`, `24.22.1+`, or `26.12.1+`; Homebrew packages bundle `24.22.1`). Install the open-source
build dependencies with Homebrew:

```sh
brew install node@24 cmake ninja pkgconf asio rapidyaml cpp-httplib armadillo fftw rapidjson catch2
```

Full builds include Ettus USRP B210 (single-motherboard B210 via UHD), dual HackRF, and [Network IQ](NETWORK_IQ.md). Install their libraries with Homebrew.

```sh
brew install uhd hackrf zeromq
```

For GPU processing through MoltenVK, install:

```sh
brew install vulkan-loader vulkan-headers molten-vk glslang
```

VectorWarp does not download receiver firmware or the proprietary SDRplay SDK.
Get the macOS API 3.15 and headers directly from
[SDRplay](https://sdrplay.com/hardware-api/) if you want RSPduo support. Follow
its installation and API-service instructions locally. A separately installed
SDK alone does not add an adapter. The Homebrew package includes a checked
local adapter source kit; Settings can compile that adapter against your manual
SDK installation. A direct source build can instead enable the RSPduo option.

## Build and run

From the repository root:

```sh
script/build-macos.sh --backend all --test
build/macos/artifact/script/vectorwarp-macos
```

The public build supports only `--backend all`: it builds Ettus USRP B210 (UHD),
HackRF, and Network IQ adapters using the installed open-source libraries,
includes the RSPduo local adapter source kit, and retains Kraken's built-in
network client (experimental CR-8 remains off by default). Receiver
selection is a runtime setting, not a different radar-core build. These commands
do not configure or connect to a Kraken host. The Homebrew formula installs the local
Kraken companion automatically. For a source build, stage it into the same
artifact:

```sh
brew install eigen libusb
python3 script/build-kraken-macos.py --jobs 1 --output-dir build/macos/artifact
```

To include GPU processing in a source build, download VkFFT 1.3.4 and run:

```sh
VKFFT_ROOT=/absolute/path/to/VkFFT-1.3.4 script/build-macos.sh --backend all --gpu on --test
```

For RSPduo, install the vendor SDK first, then explicitly build against its local
paths (adjust the paths to your installation):

```sh
BLAH2_SDRPLAY_INCLUDE_DIR=/usr/local/include \
BLAH2_SDRPLAY_LIBRARY=/usr/local/lib/libsdrplay_api.so.3.15 \
  script/build-macos.sh --backend all --with-rspduo --build-dir build/macos-all-sdr --test
```

This adds the locally compiled RSPduo adapter alongside USRP, HackRF and Kraken;
it does not select a separate processing pipeline. Without `--with-rspduo`,
`all` includes the source kit so the adapter can be built after SDK installation.

This compiles VectorWarp's adapter locally; it does not copy or package the
vendor SDK. The macOS source-kit workflow uses the current user’s writable
application-support directory and AppleClang. The Linux privileged builder stays
separate. Physical capture still requires hardware validation.

Use the staged launcher for explicit lifecycle actions:

```sh
build/macos/artifact/script/vectorwarp-macos start
build/macos/artifact/script/vectorwarp-macos status
build/macos/artifact/script/vectorwarp-macos restart
build/macos/artifact/script/vectorwarp-macos stop
build/macos/artifact/script/vectorwarp-macos logs
```

The staged tree uses this Mac's Homebrew libraries and Node installation; it
is not a self-contained distributable `.app`, DMG, universal binary, or signed
installer. Move the whole artifact together, retaining those dependencies.

## Runtime scope

The macOS launcher is per-user and starts only the browser interface by default.
The launcher alone does not register a login service. Homebrew’s explicit
`brew services start vectorwarp` registers a per-user LaunchAgent;
`brew services stop vectorwarp` stops and unregisters it. Start processing explicitly after
choosing a valid receiver or replay file in Settings.

For installed Homebrew command names, updates, and service restarts, see
[Install VectorWarp](INSTALL.md#macos).
The local development tap must be regenerated from its source snapshot; it does
not receive public-tap upgrades.

The default state directory is `~/Library/Application Support/VectorWarp`.
The initial config binds to `127.0.0.1`. State, configuration, recordings and
logs belong in this user's writable application-support directory.
For isolated development or tests, set `VECTORWARP_MACOS_STATE` and optionally
`VECTORWARP_MACOS_CONFIG`, `VECTORWARP_MACOS_PROCESSOR` and
`VECTORWARP_MACOS_NODE`. Keep the selected config/processor consistent for all
commands against the same state directory. SDRplay's vendor service is independently
managed. The launcher owns only its own local Kraken controller and never stops
another application's receiver service.

Local USB Kraken is the live receiver path exercised on the M2. USRP/B210 and
dual HackRF use actual locally linked SDK modules but only simulated capture in
this work; no attached hardware result is claimed. The optional RSPduo adapter
uses a manually installed SDK and controlled missing-device/replay checks, not
a physical RSPduo. No remote Kraken setup is part of this port's acceptance
work.

## Validation boundary

Synthetic recordings, SDK stubs, loopback fixtures and library-load checks are
software tests. They do not prove physical USB capture, receiver tuning,
clocking, coherence, sustained sample throughput or RF behavior. The M2 Kraken
run proves a bounded local USB/capture/calibration path, not external RF
coherence, arbitrary interruption recovery, or a hard real-time deadline.
Apple Silicon macOS requires its own execution evidence (Intel Macs are
unsupported following Homebrew's x86_64 EOL). The presence of
a Vulkan SDK or an Apple GPU does not qualify GPU processing; CPU fallback stays
available.

Build commands and repeatable checks are below.

## Repeatable software checks

```sh
npm ci --prefix api --ignore-scripts --no-audit --no-fund
export NODE_PATH="$PWD/api/node_modules"
npm test --prefix api
npm run test:dom --prefix api
script/vectorwarp-macos.test.sh
python3 test/recording/processor_replay_test.py --binary build/macos/artifact/bin/blah2
python3 test/macos/processor_lifecycle_test.py --binary build/macos/artifact/bin/blah2
python3 test/macos/config_runtime_test.py --binary build/macos/artifact/bin/blah2
python3 test/macos/receiver_sdk_test.py --binary build/macos/artifact/bin/blah2
```

`--test` runs native CTest before staging, including macOS GPU worker isolation
fixtures. GPU-enabled builds also run physical GPU checks; they require a working
device and cannot be replaced by SDK discovery. Linux privileged receiver-helper
tests require Linux; the Linux CI/package matrix retains that coverage. The
current macOS workflows require the common CPU/GPU product-parity harness on
Apple Silicon, including the standalone package with Homebrew hidden.
Workflow definitions alone are not execution evidence for the current source.

The matching [Linux release-package run](https://github.com/mickeyslaven/blah2-VectorWarp/actions/runs/35400739837)
historically passed all ten OS/architecture jobs at that time (the current Linux
release matrix covers twelve OS/architecture targets), including their
installed-service and Chromium smoke checks. Those earlier results do not
establish acceptance of the current source or replace hardware qualification.

The launcher uses Python’s kernel file locking and macOS process identity APIs.
It records exact arguments and process birth time to avoid stopping an unrelated
process when a PID is reused.

For separately compiled RSPduo integration tests, the SDK harness accepts
`--include-rspduo --sdrplay-service /absolute/path/to/sdrplay_apiService` with a
binary containing all three optional adapters. This starts the explicitly
supplied service temporarily, tests nonexistent receiver identities and replay,
then stops only that service process. It does not install the SDK or register a
daemon. Keep vendor files outside the checkout and staged artifact.

For the normal local-source-kit package, also pass `--local-rspduo-kit` and
explicitly set `VECTORWARP_MACOS_STATE` to a private test directory under
`~/Library/Application Support/VectorWarp`, plus `BLAH2_SDRPLAY_INCLUDE_DIR`
and `BLAH2_SDRPLAY_LIBRARY` to the manually obtained SDK. This compiles the
staged kit, checks API receipt status and native loading, then runs the same
real SDK missing-device and synthetic replay checks. It accepts normal SDK
symlinks and does not copy vendor files into the package.

An optional six-minute supervisor check is available with
`processor_lifecycle_test.py --binary PATH --endurance-seconds 360`. It tests
actual API/processor crash recovery, process-pause staleness and replay memory
growth. Physical GPU application checks require a GPU-enabled artifact:
`python3 test/macos/gpu_runtime_test.py /absolute/path/to/bin/blah2`.

## Local ADS-B feeds

Settings uses the same decoder choices on both platforms. On macOS, local
discovery checks `<brew-prefix>/var/run/<decoder>/aircraft.json` and
`~/Library/Application Support/VectorWarp/adsb/<decoder>/aircraft.json`.
The standard Homebrew prefix is `/opt/homebrew` on Apple Silicon; an explicit
`HOMEBREW_PREFIX` can override it. Decoder
names are `readsb`, `dump1090-fa`, `dump1090`, and `dump1090-mutability`.
Configure your separately installed decoder to write fresh aircraft JSON in
one of these directories, or select its HTTP address in Settings. VectorWarp
does not install or start a decoder as part of discovery.

Automatic discovery also checks the existing loopback HTTP addresses. Stale,
malformed, oversized and symlinked files are rejected. Multiple healthy files
for one decoder are reported as ambiguous, rather than silently choosing one.
Linux keeps its existing `/run` paths.
