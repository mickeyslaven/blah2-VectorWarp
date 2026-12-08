# Disposable Tart macOS 15 Runner Guide

Running the self-hosted Apple Silicon GitHub Actions runner (`vectorwarp-macos-arm64`)
directly on a long-lived macOS 26 (Tahoe) desktop host introduces four operational risks:

1. **Higher minimum OS floor (`--minimum-os 26.0`):** Homebrew on macOS 26 installs
   `arm64_tahoe` bottles whose Mach-O `minos` is `26.0`. Because `script/package-macos-standalone.py`
   audits every bundled dylib against `--minimum-os` and requires both universal architectures
   to match, building on macOS 26 prevents targeting macOS 15 (Sequoia) users.
2. **Multi-version Homebrew Cellar & `uhd` collisions:** Long-lived hosts accumulate older
   unlinked formula kegs and share `/opt/homebrew` between stock `uhd` (`macos.yml`) and
   `vectorwarp/release-build/vectorwarp-uhd` (`macos-standalone.yml`).
3. **Desktop `/opt/homebrew` isolation hazard:** `macos-standalone.yml` temporarily hides
   `$(brew --prefix)` contents with `sudo mv` while proving standalone runtime isolation.
4. **CPU contention with local dev / Lima `merge-ci` workloads:** Background VMs spiking
   host load average can trip tight native CTest timeouts.

## Recommended Architecture: Disposable Tart macOS 15 (Sequoia) VM

[Tart](https://github.com/cirruslabs/tart) runs Apple Virtualization.framework macOS 15 VMs
at near-native Apple Silicon speed with instant APFS copy-on-write cloning.

### 1. One-time Base Image Preparation (macOS 15 Sequoia)

```bash
brew install cirruslabs/cli/tart

# Pull a clean macOS 15 (Sequoia) base image with Xcode CLT + Homebrew
tart clone ghcr.io/cirruslabs/macos-sequoia-xcode:latest vw-macos15-base

# Pre-install VectorWarp's Homebrew dependencies once into the base image
tart run --no-graphics vw-macos15-base &
# SSH into the VM (default user/pass: admin/admin; harden password & SSH key first), then:
#   brew install cmake ninja ccache pkgconf asio boost rapidyaml cpp-httplib \
#     armadillo fftw rapidjson catch2 hackrf eigen libusb vulkan-loader \
#     vulkan-headers glslang molten-vk python@3.12
#   Install GitHub Actions runner in ~/actions-runner (unconfigured)
#   Shut down the VM cleanly so vw-macos15-base is an immutable golden snapshot.
```

### 2. Ephemeral Per-Job Execution

For each job, clone from `vw-macos15-base` via APFS CoW (~1 second), mount a host-side
read-write ccache/source cache via `--dir=cache:$HOME/.cache/vectorwarp-tart-cache`, run
the GitHub Actions runner with `--ephemeral` and labels
`self-hosted,macOS,ARM64,vectorwarp-macos-arm64`, and delete the VM on exit:

```bash
#!/usr/bin/env bash
set -euo pipefail
vm="vw-runner-$$"
trap 'tart stop "$vm" 2>/dev/null || true; tart delete "$vm" 2>/dev/null || true' EXIT
tart clone vw-macos15-base "$vm"
tart set "$vm" --cpu 8 --memory 16384
tart run --no-graphics \
  --dir="vw-cache:$HOME/.cache/vectorwarp-tart-cache" \
  "$vm"
```

### 3. Restoring macOS 15+ Universal Installer Compatibility

Once the `vectorwarp-macos-arm64` runner is backed by macOS 15 (Sequoia):

1. Set repository variable `VECTORWARP_MACOS_MINIMUM_OS` to `15.0` (defaults to `26.0`
   while the bare-metal macOS 26 host is still active).
2. Run a cache-free `workflow_dispatch` of `macos-standalone.yml` (`release_candidate=true`)
   on `main` and verify both `arm64` and `x86_64` pass `package-macos-standalone.py audit`
   with `minimum_os: "15.0"`.

### 4. Host-Side CPU Contention Guard (Bare-Metal Fallback)

While running on a shared bare-metal Mac alongside local `merge-ci` / Lima scripts, wrap
heavy local CI commands with the repo's cross-process lock helper:

```bash
script/with-mac-ci-lock.sh --label merge-ci -- ./run-merge.sh ...
```

Self-hosted ARM64 GitHub Actions steps automatically acquire the same lockfile
(`$HOME/.cache/vectorwarp-mac-ci.lock` with stale-PID recovery) so GitHub Actions builds
and local Lima VMs never oversubscribe CPU simultaneously.
