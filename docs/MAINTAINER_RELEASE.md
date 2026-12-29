# Maintainer release guide

VectorWarp publishes signed Linux packages, a notarized macOS package, a
Homebrew formula, and the package download page through GitHub Actions.

## One-time setup

1. Enable GitHub Actions and select **GitHub Actions** as the Pages source.
2. Protect the `release-signing`, `github-pages`, and `homebrew-publish`
   environments.
3. Add the package signing subkey as `VECTORWARP_ARCHIVE_SIGNING_KEY` and its
   40-character public fingerprint as
   `VECTORWARP_ARCHIVE_KEY_FINGERPRINT`. Commit only the public key at
   `packaging/keys/vectorwarp.asc`.
4. Add the Homebrew tap deploy key as `HOMEBREW_TAP_DEPLOY_KEY` in the
   `homebrew-publish` environment. Give it write access only to
   `mickeyslaven/homebrew-vectorwarp`.
5. On the signing Mac, install the release agent (supplying the reviewed input
   manifest and current notices directory; see
   [MACOS_RELEASE_AGENT.md](MACOS_RELEASE_AGENT.md)):

   ```sh
   python3 script/install-macos-release-agent.py --check \
     --input-manifest /absolute/current-review.json \
     --notices /absolute/current-notices
   python3 script/install-macos-release-agent.py \
     --input-manifest /absolute/current-review.json \
     --notices /absolute/current-notices
   ```

## Validate a change

Pull requests run the CPU, API, browser, macOS, receiver, package, and bundled
Kraken workflows. `release-packages.yml` builds the same native package profile
used by releases without publishing it or receiving signing credentials.

Before native signing or Homebrew publication, `script/verify-release-ci.py`
authenticates successful `main` runs of CI (`ci.yml`), macOS adapters
(`macos.yml`), Homebrew (`homebrew.yml`), and bundled Kraken
(`kraken-bundled.yml`) by default for the exact merged source commit
(`macos-standalone.yml` is verified alongside them via `--workflows` in
`script/verify-release-readiness.py` and `script/macos-release-agent.py`). PR merge
snapshots and another commit cannot qualify it. The latest matching run must
be complete and successful; a newer failure or pending run supersedes an older
success. A publication run cannot attest itself, so repeat hosted checks before
dispatching publication. Native releases include this check's provenance in
their signed checksum inventory. This software gate does not replace physical
GPU/SDR qualification, artifact binding, the full live soak or explicit release
permission. Homebrew's artifact-specific acceptance still requires maintainer
review before the protected publication dispatch.

To repeat an installed-package check on a disposable Linux host:

```sh
npm ci --prefix test/browser
test/browser/node_modules/.bin/playwright install --with-deps chromium --only-shell
sudo env "PATH=$PATH" bash script/test-installed-package.sh \
  --package /absolute/path/to/vectorwarp.deb \
  --image docker.io/library/ubuntu:22.04 \
  --browser-modules test/browser/node_modules --evidence service-evidence
```

Use the base image matching the package being tested.
`test-installed-package.sh` includes the folded address-family sandbox
(`check_api_address_families.py`), `--receiver-status`, and
`--processing-capabilities` checks inside the real systemd container (so
`script/artifact-plan.py native-package` no longer runs a redundant third
install via `smoke-native-package.sh` unless `--smoke` is passed explicitly),
and accepts `--skip-direct-replay` when live installed systemd replay
(`installed_service_test.py --verify-replay`) is used on non-representative
distros.

## Publish a release (Tag-Last flow)

Never create or push a `vMAJOR.MINOR.PATCH` tag until every platform build,
physical GPU qualification, and live soak is already green for the exact pinned
`main` commit SHA. Tagging is strictly the final ~2-minute signing and
publication step, preventing burned immutable version numbers when a single
platform or audit check needs a fix.

1. Run `python3 script/preflight-ci-local.py` locally (21 fast offline checks
   including YAML/SHA pins, repository budget, CI workflow contracts, and
   `standalone-isolation`), then merge passing changes to `main` (including
   synced `CITATION.cff`, `README.md` metadata, and `HOMEBREW_VERSION` in
   `.github/workflows/homebrew.yml`) and freeze that exact commit SHA.
2. In parallel on `main`, run and verify (monitoring with the single
   rate-limit-safe poller `python3 script/watch-release-runs.py --sha "$(git rev-parse HEAD)" --branch main`
   instead of concurrent `gh run watch` loops):
   - Automatic `main` workflows (`ci.yml`, `macos.yml` — Apple Silicon build,
     replay, Kraken, lifecycle, and the 9 macOS-specific Node suites while Linux
     `ci.yml` gates the cross-platform API/DOM test suites (~166 unique commands
     / 171 invocations across `test`, `test:receiver-management`, and `test:dom`) —
     `homebrew.yml`, and `kraken-bundled.yml`).
   - Explicit `workflow_dispatch` on `main` of `release-packages.yml` with
     `version=MAJOR.MINOR.PATCH` and `publish=false` (pulls pre-baked GHCR
     builder and systemd service images from `build-linux-builder-images.yml`
     with automatic local-install fallback, warm `vcpkg`/`deps`/`ccache`/Node/Playwright
     caches, overlapped Playwright setup during containerized builds, full CTest
     and 18-case direct replay on representative `ubuntu24.04` and `fedora44`
     x64+arm64 targets while all 12 targets verify live systemd replay,
     Chromium UI, folded capability/sandbox checks, and published-package
     upgrade, plus verified same-commit package reuse unless
     `force_rebuild=true`).
   - Explicit `workflow_dispatch` on `main` of `macos-standalone.yml` with
     `release_candidate=true` (100% cache-free Apple Silicon ARM64 standalone
     build before any tag exists; runs full CTest, standalone Python contracts,
     staged UHD loading, isolated replay, lifecycle, driver probes, and audit;
     see `docs/MACOS_RUNNER_TART.md` for running the self-hosted ARM64 runner in
     an isolated macOS 15 Tart VM).
   - Explicit `workflow_dispatch` on `main` of `gpu-qualification.yml` (reuses
     verified physical FP32+FP64 receipts automatically when the deterministic
     `gpu_qual` input hash from `script/compute_ci_input_hashes.py` matches a
     prior authenticated `main` pass; set `force_gpu_qual=true` to force a
     fresh physical run. Fresh FP32 runs overlap `1 CPU + 1 GPU` when host
     `MemAvailable >= 4 GiB` while keeping strictly `gpu_workers=1`, and verify
     the 12-case parity baseline plus `failure-injection-portable` and
     `power-tbd-8-*`; FP64 retains the full 10-scenario matrix).
3. Complete the bounded live soak against the exact `unsigned-package-*`
   artifacts from step 2 (see below).
4. Run the Tag-Last preflight gate locally against that exact `main` commit
   before creating any tag:

   ```sh
   python3 script/verify-release-readiness.py \
     --version MAJOR.MINOR.PATCH \
     --candidate-run-id <CANDIDATE_RUN_ID> \
     --soak-receipt /path/to/soak-receipt.json \
     --print-commands
   ```

   This refuses tagging unless the checkout is clean, the tag does not already
   exist locally or on `origin`, `CITATION.cff` and `homebrew.yml` match the
   version, every required `main` workflow (including `macos-standalone.yml`,
   `gpu-qualification.yml`, and `release-packages.yml`) is green for the exact
   commit SHA, and the soak receipt binds the exact candidate run.
5. Only after `verify-release-readiness.py` passes, create and push the
   immutable `vMAJOR.MINOR.PATCH` tag at that exact commit:
   - `macos-standalone.yml` on the tag detects the already-verified exact-SHA
     `main` run and promotes its verified encrypted runtimes & diagnostics in
     ~20 seconds without rebuilding (unless `force_rebuild=true`).
   - Dispatch `release-packages.yml` from `vMAJOR.MINOR.PATCH` with
     `publish=true`, `candidate_run_id`, and `soak_receipt` to sign RPMs and
     create the draft release without rebuilding (~2 minutes).
6. The macOS release agent verifies the exact tag (accepting the promoted tag
   or exact-SHA `main` standalone run), locally assembles and verifies
   `vectorwarp-<version>-macos-corresponding-source.tar.gz` via
   `script/prepare-macos-release-inputs.py`,
   signs and notarizes the Mac package, uploads the PKG, corresponding-source
   tarball, and receipt to the draft release, publishes the complete
   draft, and immediately dispatches **both** `publish-package-repository.yml`
   (`publish=true`) and `homebrew.yml` (`publish=true`, when `origin/main` and
   `HOMEBREW_VERSION` match the release) in parallel (idempotently tracked in
   `state.json`; disable via `"auto_dispatch_downstream": false`).
7. For manual or Linux-only releases, run one command to trigger both
   post-release workflows in parallel and watch them to completion:

   ```sh
   python3 script/trigger-post-release.py --tag vMAJOR.MINOR.PATCH --watch
   ```

   `publish-package-repository.yml` verifies the release, signs APT/DNF
   metadata, and deploys the download page through Pages while `homebrew.yml`
   publishes the tap in parallel.
8. Verify the public install page, package matrix, checksums, signing key, and
   clean-host installation.

### Citation metadata and Zenodo DOI

- **Before tagging any release:** update `CITATION.cff` `version` (matching the
  tag without the leading `v`, e.g. `MAJOR.MINOR.PATCH` for
  `vMAJOR.MINOR.PATCH`) and `date-released`
  (`YYYY-MM-DD`), and keep the `README.md` BibTeX snippet and Zenodo DOI badge
  in sync. Release validation (`script/verify-release-citation.py`) rejects any
  `v*` tag whose `CITATION.cff` `version` does not match the tag.
- **Right after the first Zenodo-linked GitHub Release:** once
  Zenodo mints the initial archive, record the permanent Zenodo Concept DOI
  ("Cite all versions", `10.5281/zenodo.<id>`) in `CITATION.cff` (`doi` and
  `identifiers`) and add the matching Zenodo DOI badge and DOI line to
  `README.md`.
- **On every subsequent release:** confirm the Zenodo webhook archived the new
  GitHub Release cleanly and keep `CITATION.cff` `version`, `date-released`, and
  any tracked version DOI up to date.

The package matrix covers supported Ubuntu, Debian, Fedora, x86-64, and ARM64
targets. DragonOS uses its matching Ubuntu repository. Raspberry Pi OS is
archived and no longer a supported platform. The RSPduo package contains the
local adapter source kit; users install SDRplay's API separately and build
support in Settings.

## Publish Homebrew

Before publication, satisfy the release acceptance conditions below for the
candidate being advertised. A prior version's soak is not current evidence.

`homebrew.yml` builds and tests on merges to `main`; those runs cannot publish.
After acceptance, an explicit dispatch with `publish` enabled (automatically
triggered by `macos-release-agent.py` or `script/trigger-post-release.py`, or
manually via `workflow_dispatch`) authenticates the already-green exact-SHA
`main` run holding `reviewed-homebrew-tap`, skips recompiling on the Mac runner
unless `force_rebuild=true`, independently regenerates and diffs the formulas
for the exact current `main` source, and fast-forwards the public tap in ~35
seconds. It does not require a Linux release tag.

For a local formula build:

```sh
script/package-homebrew-local.sh build/homebrew-local --install-tap
brew install --build-from-source vectorwarp/local/vectorwarp
```

## Final candidate and bounded live acceptance

Complete source fixes, UI cache changes, config migrations, packaging fixes and
release-documentation changes before freezing the candidate. Native builds
record `source_clean`; packaging rejects dirty or unproven artifacts and dirty
packaging checkouts. Keep generated evidence outside the source checkout or
under an ignored build directory. Build and test the final merged commit;
pre-merge artifacts do not identify that commit. Any subsequent source or
artifact change requires new qualification and a fresh soak cohort.

Preserve the exact downloadable package SHA-256, build manifest, build logs,
dependency notices/source closure and installation/config-preservation receipts.
Retain the deployment record connecting that package or native artifact to the
installed tree. The installed-tree digest below also covers API/UI assets,
modules, file modes and internal symlink targets; it is a different digest from
the compressed package SHA-256. Do not infer package qualification merely from
a matching source commit when release jobs rebuild the binaries.

For a publishable native-package candidate, explicitly dispatch **Build release
packages** from `main` with the intended `version` and `publish=false`. Preserve
the successful run ID and attempt, then deploy its exact `unsigned-package-*`
artifacts. Soak the package-installed tree, not the pre-packaging native build:
packaging changes integration files, and any deployment-local tree mutation
invalidates that package's qualification. Candidate artifacts are retained for
30 days; expire or lose them and a new candidate/soak is required.

Use the canonical [live-cohort binding and evidence procedure](LIVE_RELEASE_COHORT.md)
for the current schema, probe commands, per-node resources, and qualification
receipts. The monitor supports one, two, or more reviewed mixed-capability
nodes through the same lifecycle; node identity never selects acceptance logic.
The historical monitor filename remains for installed timer/CLI compatibility.
Use a fresh state directory whenever the binding or verifier changes; preserve
failed and historical evidence.

Release acceptance requires `releaseAccepted: true`: valid binding, no sticky
startup/capture/restart/binding failure, and at least 600 continuous healthy
seconds with no observation gap over 180 seconds. `latestHealthy`, a short
diagnostic window, or unbound `steadyStateAccepted` cannot release a candidate.
The ten-minute minimum replaces the former 24-hour requirement by explicit
maintainer direction. It is bounded operational acceptance, not a long-duration
reliability claim. Every completed CPI must meet its reviewed deadline; capture
loss/discontinuity and restarts remain disqualifying. Eligible traffic must
produce detections and measurement-backed tracks under the reviewed evaluation
policy. Insufficient eligible finalized traffic is explicitly inconclusive and
cannot qualify publication. Freeze a complete pre-install operational baseline,
then compare only fresh post-install passes using the
[operational acceptance procedure](OPERATIONAL_RELEASE_ACCEPTANCE.md).
The unmatched/independent-track nonincrease proxy is not a false-alarm-rate claim.
Paired recorded-IQ research evidence remains separate from stable publication.
The monitor uses each binding's reviewed ambiguity and clutter backends rather
than assuming a receiver- or host-specific backend. The monitor explicitly
requires recording to be disabled; recording stress
and recovery tests are separate acceptance evidence.

Only after acceptance, dispatch **Build release packages** from the immutable
version tag with `publish=true`, `candidate_run_id` and `soak_receipt`. The latter
is a JSON object containing `bindingJson` (the exact binding file contents as
a JSON string, including whitespace) and `summary` (the final summary object).
The protected `release-signing` approver must review and attest the host
evidence; unsigned host JSON is not independent remote attestation. Promotion
authenticates the prior successful same-source/main workflow run, downloads its
existing packages without rebuilding, and compares actual package SHA-256,
installed-tree and runtime executable hashes to the accepted binding. It also
checks the frozen monitor/probe hashes and the full bounded acceptance policy. Signing must
preserve all payload hashes; only RPM signature/container bytes may change.
The signed `release-soak-provenance.json` records this unsigned-to-signed chain.

The same source must pass the native package install/upgrade/remove matrix,
macOS source/standalone checks, and physical GPU qualification in
[GPU_ACCELERATION.md](GPU_ACCELERATION.md). Linux FP32-only and FP64 parity
receipts must cover the same unified artifact (both device classes execute and
qualify `gpu` and `gpu-resident` with zero `shaderFloat64` requirement via
FP32 + 48-bit float-float emulated precision). A two-node soak does not qualify
every receiver or OS. Physical SDR checks and any separately rebuilt package
still need their own evidence. Both Linux and macOS (Apple Silicon via
MoltenVK) build and package all three Vulkan GPU modules (`blah2-gpu-vulkan.so`,
`blah2-gpu-wideband-vulkan.so`, and `blah2-gpu-resident-vulkan.so`) with zero
`shaderFloat64` requirement; Raspberry Pi is archived and no longer a
supported platform ([PI4_GUIDE.md](PI4_GUIDE.md)). Do not promote untested
hardware or driver combinations into tested claims.
Signing/notarization credentials, trusted GPU runners and final publication
authorization are external release prerequisites.

## Operations

- Inspect the macOS release agent with
  `launchctl print gui/$(id -u)/com.vectorwarp.macos-release-agent`.
- APT metadata is renewed by the scheduled package-repository workflow.
- Rotate the signing subkey and Homebrew deploy key before they expire, keeping
  an overlap period so existing installations can receive the new public key.
