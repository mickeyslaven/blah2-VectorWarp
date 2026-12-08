#!/usr/bin/env bash
# Lightweight cross-process mutex for self-hosted macOS CI runners and local
# merge-ci / Lima workloads so concurrent heavy builds never spike host CPU
# load and trip CTest 5s timing bounds.
set -euo pipefail

lock_dir="${VECTORWARP_MAC_CI_LOCK:-$HOME/.cache/vectorwarp-mac-ci.lock}"
timeout_seconds="${VECTORWARP_MAC_CI_LOCK_TIMEOUT:-3600}"
label="ci"

while (($#)); do
  case "$1" in
    --lock-dir)
      (($# >= 2)) || { echo "with-mac-ci-lock: --lock-dir requires a value" >&2; exit 2; }
      lock_dir="$2"
      shift 2
      ;;
    --timeout)
      (($# >= 2)) || { echo "with-mac-ci-lock: --timeout requires a value" >&2; exit 2; }
      timeout_seconds="$2"
      shift 2
      ;;
    --label)
      (($# >= 2)) || { echo "with-mac-ci-lock: --label requires a value" >&2; exit 2; }
      label="$2"
      shift 2
      ;;
    --)
      shift
      break
      ;;
    *)
      break
      ;;
  esac
done

(($# > 0)) || { echo "Usage: with-mac-ci-lock.sh [--lock-dir PATH] [--timeout SEC] [--label NAME] -- COMMAND..." >&2; exit 2; }

mkdir -p "$(dirname "$lock_dir")"
deadline=$((SECONDS + timeout_seconds))
acquired=false
warned=false

release_lock() {
  if [[ "$acquired" == true ]]; then
    rm -rf "$lock_dir" 2>/dev/null || true
    acquired=false
  fi
}
trap release_lock EXIT INT TERM

while true; do
  if mkdir "$lock_dir" 2>/dev/null; then
    printf 'pid=%s\nlabel=%s\nstarted=%s\n' "$$" "$label" "$(date -u +%Y-%m-%dT%H:%M:%SZ)" > "$lock_dir/owner.txt"
    acquired=true
    break
  fi
  if [[ -f "$lock_dir/owner.txt" ]]; then
    owner_pid=$(awk -F= '$1 == "pid" { print $2; exit }' "$lock_dir/owner.txt" 2>/dev/null || true)
    owner_label=$(awk -F= '$1 == "label" { print $2; exit }' "$lock_dir/owner.txt" 2>/dev/null || true)
    if [[ "$owner_pid" =~ ^[0-9]+$ ]] && ! kill -0 "$owner_pid" 2>/dev/null; then
      echo "with-mac-ci-lock: reclaiming stale lock from exited pid=$owner_pid ($owner_label)" >&2
      rm -rf "$lock_dir" 2>/dev/null || true
      continue
    fi
  fi
  if ((SECONDS >= deadline)); then
    echo "with-mac-ci-lock: timed out after ${timeout_seconds}s waiting for $lock_dir" >&2
    exit 1
  fi
  if [[ "$warned" != true ]]; then
    echo "with-mac-ci-lock: waiting for host CI lock $lock_dir (label=$label)..." >&2
    warned=true
  fi
  sleep 2
done

"$@"
