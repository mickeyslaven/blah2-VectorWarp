#!/usr/bin/env bash
set -euo pipefail

SOURCE_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd -P)
RUN_FAST=true
RUN_CI_FAST=false
RUN_BROWSER=false
RUN_MACOS=false
RUN_FULL=false
RUN_STRIX=false
STRIX_HOST=${VECTORWARP_STRIX_HOST:-root@100.127.124.29}

usage() {
  cat <<'EOF'
Usage: script/local-preflight.sh [--fast] [--ci-fast] [--browser] [--macos] [--full] [--strix]

Run VectorWarp CI contract, API/DOM, browser, native build, CTest, and replay
checks locally in parallel before pushing, merging, or tagging.

  --fast     Run repository governance, workflow, soak, and packaging contracts (default)
  --ci-fast  Run the non-sudo ci.yml fast-checks slice (API, DOM, offline replay contracts)
  --browser  Run the Chromium browser route, responsive kiosk, and interaction acceptance suite
  --macos    Run macOS native build, CTest, offline replay, and launcher lifecycle contracts
  --full     Run --fast plus native build, CTest, and offline processor replay on this host
  --strix    Run Linux x86_64 native build + CTest + replay inside Strix CI container
  -h,--help  Show this help
EOF
}

explicit_slice=false
while (($#)); do
  case "$1" in
    --fast) RUN_FAST=true; shift ;;
    --ci-fast) RUN_CI_FAST=true; explicit_slice=true; shift ;;
    --browser) RUN_BROWSER=true; explicit_slice=true; shift ;;
    --macos) RUN_MACOS=true; explicit_slice=true; shift ;;
    --full) RUN_FULL=true; shift ;;
    --strix) RUN_STRIX=true; shift ;;
    -h|--help) usage; exit 0 ;;
    *) printf 'local-preflight: unknown option: %s\n' "$1" >&2; exit 2 ;;
  esac
done
if $explicit_slice && ! $RUN_FULL; then
  # When caller requests targeted shards (--ci-fast/--browser/--macos), still run
  # fast governance unless explicitly omitted; fast checks take <5s in parallel.
  RUN_FAST=true
fi

export TMPDIR=${TMPDIR:-/private/tmp}
[[ -d $TMPDIR ]] || TMPDIR=/tmp
cd "$SOURCE_DIR"

run_parallel_group() {
  local title="$1"; shift
  local max_jobs="$1"; shift
  echo "==> $title"
  local log_dir pids=() cmds=() logs=() failed=() seq=0
  log_dir=$(mktemp -d "$TMPDIR/vw-preflight-logs.XXXXXX")
  trap 'rm -rf "$log_dir"' RETURN
  for cmd in "$@"; do
    while (( $(jobs -rp | wc -l) >= max_jobs )); do sleep 0.05; done
    local log="$log_dir/$((seq++)).log"
    cmds+=("$cmd"); logs+=("$log")
    bash -euo pipefail -c "$cmd" >"$log" 2>&1 & pids+=("$!")
  done
  local i
  for i in "${!pids[@]}"; do
    if wait "${pids[$i]}"; then
      printf '  [PASS] %s\n' "${cmds[$i]}"
    else
      printf '  [FAIL] %s\n' "${cmds[$i]}" >&2
      cat "${logs[$i]}" >&2
      failed+=("${cmds[$i]}")
    fi
  done
  if ((${#failed[@]})); then
    printf 'local-preflight: %d check(s) failed in %s\n' "${#failed[@]}" "$title" >&2
    return 1
  fi
}

if $RUN_FAST; then
  fast_cmds=(
    "python3 script/check_repository_budget.py"
    "node script/check-public-tree.js"
    "python3 test/script/test_repository_budget.py -v"
    "python3 test/script/test_canonical_processing_architecture.py -v"
    "python3 test/packaging/test_release_ci.py -v"
    "python3 test/packaging/test_release_matrix.py -v"
    "python3 test/packaging/test_release_soak.py -v"
    "python3 test/script/test_release_regression.py -v"
    "python3 test/script/test_operational_acceptance.py -v"
    "python3 test/script/test_functional_acceptance.py -v"
    "python3 test/script/test_two_node_soak.py -v"
  )
  if python3 -c 'import yaml' >/dev/null 2>&1; then
    fast_cmds+=("python3 test/packaging/test_ci_workflows.py -v")
  else
    echo "local-preflight: note: skipping test_ci_workflows.py locally (pyyaml not installed; run with --strix or install pyyaml)"
  fi
  run_parallel_group "Governance, workflow, soak, and packaging contracts" 6 "${fast_cmds[@]}"
fi

if $RUN_CI_FAST; then
  [[ -d api/node_modules ]] || npm ci --prefix api --ignore-scripts --no-audit --no-fund
  export NODE_PATH="$SOURCE_DIR/api/node_modules"
  ci_fast_cmds=(
    "python3 test/script/test_release_citation.py -v"
    "python3 test/packaging/test_gpu_platform_contract.py -v"
    "python3 test/gpu/test_product_parity_contract.py -v"
    "python3 test/gpu/test_pre_soak_receipt_gate.py -v"
    "python3 -m unittest discover -s test/gpu -p test_recorded_iq_qualification.py"
    "python3 -m unittest discover -s test/script -p test_replay_session.py"
    "python3 -m unittest discover -s test/script -p test_run_isolated_iq_replay.py"
    "python3 -m unittest discover -s test/script -p test_observer_allocation_contract.py"
    "python3 test/script/test_export_cycles.py -v"
    "node test/ui/deployment.test.js"
  )
  if [[ $(uname -s) == Linux ]]; then
    ci_fast_cmds+=(
      "python3 test/script/test_soak_identity.py -v"
      "node test/ui/packaging.test.js"
    )
  fi
  run_parallel_group "CI fast-checks contracts and offline replay regressions" 4 "${ci_fast_cmds[@]}"
  echo "==> API and DOM unit suites (parallelized internally)"
  npm test --prefix api
  npm run test:dom --prefix api
fi

if $RUN_BROWSER; then
  [[ -d api/node_modules ]] || npm ci --prefix api --ignore-scripts --no-audit --no-fund
  [[ -d test/browser/node_modules ]] || npm ci --prefix test/browser --ignore-scripts --no-audit --no-fund
  export NODE_PATH="$SOURCE_DIR/api/node_modules"
  export VECTORWARP_CHROME_EXECUTABLE="${VECTORWARP_CHROME_EXECUTABLE:-$(node -p "require('./test/browser/node_modules/playwright').chromium.executablePath()")}"
  if [[ ! -x $VECTORWARP_CHROME_EXECUTABLE ]]; then
    (cd test/browser && npx playwright install chromium)
  fi
  browser_out="$TMPDIR/vw-preflight-browser"
  rm -rf "$browser_out"
  export VECTORWARP_LAYOUT_INTERACTIONS=1
  export VECTORWARP_LAYOUT_REPORT="$browser_out/browser-layout.json"
  export VECTORWARP_LAYOUT_SCREENSHOTS="$browser_out/screenshots"
  run_parallel_group "Chromium browser routes, map, and kiosk acceptance" 4 \
    "node test/browser/locations.cjs" \
    "VECTORWARP_SCREENSHOT_DIR='$browser_out/screenshots/fusion' node test/browser/fusion-responsive.cjs" \
    "node test/browser/statistics.cjs" \
    "node test/browser/network-iq.cjs" \
    "node test/browser/all-routes-layout.cjs"
fi

if $RUN_MACOS || $RUN_FULL; then
  echo "==> Local native build, CTest, and offline replay"
  if [[ $(uname -s) == Darwin ]]; then
    JOBS=$(sysctl -n hw.ncpu)
    VKFFT_DIR="$TMPDIR/vectorwarp-preflight-vkfft"
    python3 script/artifact-plan.py checkout VkFFT "$VKFFT_DIR"
    export VKFFT_ROOT="$VKFFT_DIR"
    export VECTORWARP_CCACHE=1
    npm ci --prefix api --ignore-scripts --no-audit --no-fund
    script/build-macos.sh --backend all --gpu on --test --jobs "$JOBS" --build-dir "$TMPDIR/vectorwarp-preflight-macos"
    run_parallel_group "macOS offline replay and lifecycle contracts" 4 \
      "python3 test/recording/processor_replay_test.py --binary '$TMPDIR/vectorwarp-preflight-macos/artifact/bin/blah2'" \
      "python3 test/macos/config_runtime_test.py --gpu-capable --binary '$TMPDIR/vectorwarp-preflight-macos/artifact/bin/blah2'" \
      "python3 test/macos/receiver_sdk_test.py --binary '$TMPDIR/vectorwarp-preflight-macos/artifact/bin/blah2'" \
      "script/vectorwarp-macos.test.sh"
  else
    JOBS=$(nproc)
    export VECTORWARP_CCACHE=1
    script/build-native.sh --backend all --gpu on --test --jobs "$JOBS" --build-dir "$TMPDIR/vectorwarp-preflight-linux"
    python3 test/recording/processor_replay_test.py --binary "$TMPDIR/vectorwarp-preflight-linux/artifact/bin/blah2"
  fi
fi

if $RUN_STRIX; then
  echo "==> Remote Linux x86_64 build, CTest, and replay on Strix ($STRIX_HOST)"
  ARCHIVE=$(mktemp "$TMPDIR/vw-preflight-src.XXXXXX.tar.gz")
  trap 'rm -f "$ARCHIVE"' EXIT
  git archive --format=tar.gz -o "$ARCHIVE" HEAD
  scp -q "$ARCHIVE" "$STRIX_HOST:/tmp/vw-preflight-src.tar.gz"
  ssh "$STRIX_HOST" 'bash -euo pipefail -s' <<'EOF'
WORK=$(mktemp -d /tmp/vw-preflight.XXXXXX)
trap 'rm -rf "$WORK" /tmp/vw-preflight-src.tar.gz' EXIT
tar -xzf /tmp/vw-preflight-src.tar.gz -C "$WORK"
chown -R 1001:1001 "$WORK"
podman run --rm --cpus=8 --memory=8g --memory-swap=12g --pids-limit=2048 \
  --security-opt=label=disable --security-opt=no-new-privileges \
  --volume="$WORK:/work:rw" --volume=/var/lib/vectorwarp-ci-cache:/cache:rw \
  --entrypoint /bin/bash localhost/vectorwarp-actions-ubuntu24-ci:v1 -euo pipefail -c '
    cd /work
    source script/stage-ci-zeromq.sh
    export VCPKG_FORCE_SYSTEM_BINARIES=1
    export VCPKG_DEFAULT_BINARY_CACHE=/cache/vcpkg
    export VCPKG_BINARY_SOURCES="clear;files,/cache/vcpkg,readwrite"
    export CCACHE_DIR=/cache/ccache
    export VECTORWARP_CCACHE=1
    mkdir -p /cache/vcpkg /cache/ccache
    script/build-native.sh --backend all --gpu on --test --jobs 6 --build-dir /work/build-strix
    python3 test/recording/processor_replay_test.py --binary /work/build-strix/artifact/bin/blah2
  '
EOF
fi

echo "local-preflight: ALL CHECKS PASSED"
