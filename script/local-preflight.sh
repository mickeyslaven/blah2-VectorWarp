#!/usr/bin/env bash
set -euo pipefail

SOURCE_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd -P)
MODE=fast
RUN_STRIX=false
STRIX_HOST=${VECTORWARP_STRIX_HOST:-root@100.127.124.29}

usage() {
  cat <<'EOF'
Usage: script/local-preflight.sh [--fast|--full] [--strix]

Run VectorWarp CI contract, architecture, native build, CTest, and replay
checks locally before pushing, merging, or tagging.

  --fast     Run repository governance, workflow, soak, and packaging contracts (default)
  --full     Also build and test native binaries + offline processor replay on this host
  --strix    Also run Linux x86_64 native build + CTest + replay inside Strix CI container
  -h,--help  Show this help
EOF
}

while (($#)); do
  case "$1" in
    --fast) MODE=fast; shift ;;
    --full) MODE=full; shift ;;
    --strix) RUN_STRIX=true; shift ;;
    -h|--help) usage; exit 0 ;;
    *) printf 'local-preflight: unknown option: %s\n' "$1" >&2; exit 2 ;;
  esac
done

export TMPDIR=${TMPDIR:-/private/tmp}
[[ -d $TMPDIR ]] || TMPDIR=/tmp
cd "$SOURCE_DIR"

echo "==> [1/3] Repository governance, workflow, soak, and packaging contracts"
python3 script/check_repository_budget.py
node script/check-public-tree.js
python3 test/script/test_repository_budget.py -v
python3 test/script/test_canonical_processing_architecture.py -v
if python3 -c 'import yaml' >/dev/null 2>&1; then
  python3 test/packaging/test_ci_workflows.py -v
else
  echo "local-preflight: skipping test_ci_workflows.py locally (pyyaml not installed; run with --strix or install pyyaml)"
fi
python3 test/packaging/test_release_ci.py -v
python3 test/packaging/test_release_matrix.py -v
python3 test/packaging/test_release_soak.py -v
python3 test/script/test_release_regression.py -v
python3 test/script/test_operational_acceptance.py -v
python3 test/script/test_functional_acceptance.py -v
python3 test/script/test_two_node_soak.py -v

if [[ $MODE == full ]]; then
  echo "==> [2/3] Local native build, CTest, and offline replay"
  if [[ $(uname -s) == Darwin ]]; then
    JOBS=$(sysctl -n hw.ncpu)
    VKFFT_DIR="$TMPDIR/vectorwarp-preflight-vkfft"
    python3 script/artifact-plan.py checkout VkFFT "$VKFFT_DIR"
    export VKFFT_ROOT="$VKFFT_DIR"
    export VECTORWARP_CCACHE=1
    npm ci --prefix api --ignore-scripts --no-audit --no-fund
    script/build-macos.sh --backend all --gpu on --test --jobs "$JOBS" --build-dir "$TMPDIR/vectorwarp-preflight-macos"
    python3 test/recording/processor_replay_test.py --binary "$TMPDIR/vectorwarp-preflight-macos/artifact/bin/blah2"
  else
    JOBS=$(nproc)
    export VECTORWARP_CCACHE=1
    script/build-native.sh --backend all --gpu on --test --jobs "$JOBS" --build-dir "$TMPDIR/vectorwarp-preflight-linux"
    python3 test/recording/processor_replay_test.py --binary "$TMPDIR/vectorwarp-preflight-linux/artifact/bin/blah2"
  fi
fi

if $RUN_STRIX; then
  echo "==> [3/3] Remote Linux x86_64 build, CTest, and replay on Strix ($STRIX_HOST)"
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
    export VCPKG_FORCE_SYSTEM_BINARIES=1
    export VCPKG_DEFAULT_BINARY_CACHE=/cache/vcpkg
    export VCPKG_BINARY_SOURCES="clear;files,/cache/vcpkg,readwrite"
    export CCACHE_DIR=/cache/ccache
    export VECTORWARP_CCACHE=1
    mkdir -p /cache/vcpkg /cache/ccache
    script/build-native.sh --backend all --gpu on --test --jobs "$(nproc)" --build-dir /work/build-strix
    python3 test/recording/processor_replay_test.py --binary /work/build-strix/artifact/bin/blah2
  '
EOF
fi

echo "local-preflight: ALL CHECKS PASSED"
