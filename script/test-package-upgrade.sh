#!/usr/bin/env bash
# Upgrade a real published package to the candidate inside a disposable,
# systemd-booted OS. This is intentionally separate from the clean-install
# acceptance test so neither path can mask the other.
set -Eeuo pipefail

die() { printf 'test-package-upgrade: %s\n' "$*" >&2; exit 1; }
on_error() {
  local status=$1 line=$2 command=$3
  trap - ERR
  printf 'test-package-upgrade: command failed with status %s at line %s: %s\n' \
    "$status" "$line" "$command" >&2
  exit "$status"
}
trap 'on_error "$?" "$LINENO" "$BASH_COMMAND"' ERR

run_with_log() {
  local description=$1 log=$2 status
  shift 2
  if "$@" >"$log" 2>&1; then return; else status=$?; fi
  tail -n 80 "$log" >&2 || true
  die "$description failed with status $status; full log: $log"
}
previous= candidate= image= evidence= dragonos_fixture=false prebuilt_image=false
while (($#)); do
  case "$1" in
    --previous|--candidate|--image|--evidence)
      (($# >= 2)) || die "missing value for $1"
      case "$1" in
        --previous) previous=$2;; --candidate) candidate=$2;;
        --image) image=$2;; --evidence) evidence=$2;;
      esac
      shift 2 ;;
    --dragonos-uhd-fixture) dragonos_fixture=true; shift ;;
    --prebuilt-image) prebuilt_image=true; shift ;;
    *) die "unknown argument: $1" ;;
  esac
done
[[ $EUID == 0 ]] || die 'run explicitly with sudo on an ephemeral runner'
[[ -f $previous && -f $candidate && -n $image && -n $evidence ]] || die 'previous, candidate, image and evidence are required'
case "$candidate" in *.deb) format=deb;; *.rpm) format=rpm;; *) die 'unknown candidate format';; esac
case "$previous" in *.$format) ;; *) die 'previous and candidate formats differ';; esac
command -v podman >/dev/null || die 'Podman is required'
apparmor_profile=${VECTORWARP_TEST_APPARMOR_PROFILE:-unconfined}
[[ $apparmor_profile == unconfined || $apparmor_profile =~ ^vectorwarp-fedora-ci-[0-9a-f]{12,32}$ ]] ||
  die 'invalid disposable AppArmor profile name'
apparmor_labels=()
if [[ $apparmor_profile != unconfined ]]; then
  apparmor_labels=(--label="vectorwarp-ci-apparmor=$apparmor_profile")
fi
previous=$(realpath "$previous"); candidate=$(realpath "$candidate")
mkdir -p "$evidence"; evidence=$(realpath "$evidence")
source_root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
name="vectorwarp-upgrade-test-$(date +%s)-$$"
if $prebuilt_image; then
  test_image="$image"
else
  test_image="localhost/$name"
fi
container=
cleanup() {
  local status=$?; trap - EXIT
  if [[ -n $container ]]; then
    podman logs "$container" >"$evidence/container-boot.log" 2>&1 || true
    podman exec "$container" journalctl --no-pager -u vectorwarp-api -u vectorwarp-receiver -u vectorwarp-processor -u vectorwarp-health-watchdog.service -u vectorwarp-health-watchdog.timer >"$evidence/journal.log" 2>&1 || true
    podman inspect "$container" >"$evidence/container.json" || true
    podman rm --force "$container" >/dev/null 2>&1 || status=1
  fi
  if ! $prebuilt_image; then
    podman rmi "$test_image" >/dev/null 2>&1 || status=1
  fi
  exit "$status"
}
trap cleanup EXIT
sha256sum "$previous" "$candidate" >"$evidence/packages.sha256"
if $prebuilt_image; then
  printf 'Using pre-baked systemd service image: %s\n' "$test_image" >"$evidence/base-image.log"
else
  run_with_log 'base test image build' "$evidence/base-image.log" \
    podman build --jobs=1 --memory=2g --memory-swap=2g \
    --cpu-period=100000 --cpu-quota=200000 --build-arg "BASE_IMAGE=$image" \
    -t "$test_image" -f "$source_root/test/packaging/Containerfile.service-$format" \
    "$source_root/test/packaging"
fi
container=$(podman run -d --name "$name" --systemd=always --cgroupns=private \
  --cap-add=SYS_ADMIN --security-opt=label=disable --security-opt="apparmor=$apparmor_profile" \
  "${apparmor_labels[@]}" \
  --ulimit core=-1:-1 --cpus=2 --memory=2g --memory-swap=2g --pids-limit=512 "$test_image")
deadline=$((SECONDS + 60)); state=
while ((SECONDS < deadline)); do
  state=$(podman exec "$container" timeout 5 systemctl is-system-running 2>/dev/null || true)
  [[ $state == running || $state == degraded ]] && break
  sleep .25
done
[[ $state == running || $state == degraded ]] || die "test systemd did not boot: $state"
podman cp "$previous" "$container:/tmp/previous.$format"
podman cp "$candidate" "$container:/tmp/candidate.$format"
if [[ $format == deb ]]; then
  run_with_log 'apt package index refresh' "$evidence/apt-update.log" \
    podman exec "$container" env DEBIAN_FRONTEND=noninteractive apt-get update -qq
  # Automated upgrades must preserve the operator-owned dpkg conffile without
  # reading stdin. The byte-for-byte hash assertion below remains authoritative.
  install_cmd=(env DEBIAN_FRONTEND=noninteractive apt-get --yes \
    -o Dpkg::Options::=--force-confold install)
  query_cmd=(dpkg-query -W -f '${Version}')
  # Keep dpkg's ${field} placeholders single-quoted for the container's POSIX
  # shell; otherwise dash treats ${binary:Package} as shell substitution.
  ecosystem_cmd="dpkg-query -W -f='\${binary:Package}\\t\${Version}\\n' 2>/dev/null | grep -Ei '^(gnuradio|uhd-host|libuhd|sdrplay)' | sort || true"
else
  install_cmd=(dnf --assumeyes --setopt=install_weak_deps=False --setopt=fastestmirror=True --setopt=retries=10 --setopt=timeout=30 --setopt=minrate=50000 install)
  query_cmd=(rpm -q --qf '%{VERSION}-%{RELEASE}')
  ecosystem_cmd='rpm -qa --qf "%{NAME}\t%{EVR}\n" | grep -Ei "^(gnuradio|uhd|sdrplay)" | sort || true'
fi
run_with_log 'previous package install' "$evidence/previous-install.log" \
  podman exec "$container" "${install_cmd[@]}" "/tmp/previous.$format"
before=$(podman exec "$container" "${query_cmd[@]}" vectorwarp)
podman exec "$container" sh -c "$ecosystem_cmd" >"$evidence/ecosystem-before.tsv"
# Model a configured pre-journal RSPduo installation. Published packages ship
# with an intentionally invalid first-run Unconfigured marker; leaving that in
# place would correctly exercise config-invalid instead of the receiver-journal
# recovery path this upgrade test is intended to prove.
podman exec "$container" sed -i 's/type: "Unconfigured"/type: "RspDuo"/' /etc/vectorwarp/config.yml
podman exec "$container" grep -Fq 'type: "RspDuo"' /etc/vectorwarp/config.yml ||
  die 'published-package fixture could not select RSPduo'
# Make the conffile byte-distinct without exposing its contents in evidence.
# A comment is valid YAML and models operator-owned state.
podman exec "$container" sh -c "printf '\n# upgrade-matrix-user-state\n' >>/etc/vectorwarp/config.yml"
config_before=$(podman exec "$container" sha256sum /etc/vectorwarp/config.yml | awk '{print $1}')
podman exec "$container" test ! -e /etc/vectorwarp/config.yml.receiver-state.json || die 'published-package fixture unexpectedly has a receiver journal'
podman exec "$container" systemctl enable --now vectorwarp-api.service vectorwarp-receiver.socket
podman exec "$container" systemctl stop vectorwarp-processor.service vectorwarp-restart.service
# Model a real previous-release host where vectorwarp-health-watchdog.timer stayed
# active while the processor was stopped; candidate preinst must quiesce it cleanly.
podman exec "$container" systemctl start vectorwarp-health-watchdog.timer >/dev/null 2>&1 || true
run_with_log 'candidate package upgrade' "$evidence/candidate-upgrade.log" \
  podman exec "$container" "${install_cmd[@]}" "/tmp/candidate.$format"
after=$(podman exec "$container" "${query_cmd[@]}" vectorwarp)
[[ $after != "$before" ]] || die 'candidate did not replace the published package'
if [[ $format == deb ]]; then
  podman exec "$container" dpkg --compare-versions "$after" gt "$before" || die 'candidate is not newer than the published DEB'
else
  podman exec -i "$container" python3 - "$before" "$after" <<'PY' || die 'candidate is not newer than the published RPM'
import rpm, sys
def evr(value):
    version, release = value.split('-', 1)
    return ('0', version, release)
raise SystemExit(0 if rpm.labelCompare(evr(sys.argv[2]), evr(sys.argv[1])) > 0 else 1)
PY
fi
config_after=$(podman exec "$container" sha256sum /etc/vectorwarp/config.yml | awk '{print $1}')
[[ $config_after == "$config_before" ]] || die 'operator config changed across package upgrade'
printf 'before_sha256=%s\nafter_sha256=%s\n' "$config_before" "$config_after" >"$evidence/config-preservation.txt"
podman exec "$container" systemctl is-active --quiet vectorwarp-api.service || die 'active API was not restored after upgrade'
podman exec "$container" systemctl is-active --quiet vectorwarp-receiver.socket || die 'active receiver socket was not restored after upgrade'
! podman exec "$container" systemctl is-active --quiet vectorwarp-processor.service || die 'stopped processor was incorrectly activated'
! podman exec "$container" systemctl is-active --quiet vectorwarp-restart.service || die 'stopped restart service was incorrectly activated'
! podman exec "$container" systemctl is-active --quiet vectorwarp-health-watchdog.timer || die 'watchdog timer was incorrectly activated on stopped processor upgrade'
# A pre-journal RSPduo config must fail closed with a public recovery action.
# Persist only the reason/action/recovery fields; never copy config contents.
podman exec "$container" systemctl start vectorwarp-config-guard.service
podman exec "$container" test -f /var/lib/vectorwarp-api/config-guard.json || die 'missing reconciliation diagnostic'
podman exec "$container" journalctl --no-pager -u vectorwarp-config-guard.service >"$evidence/config-guard.log"
grep -Fq 'processor stopped pending exact receiver reconciliation' "$evidence/config-guard.log" ||
  die 'config guard did not emit the clear reconciliation message'
podman exec -i "$container" python3 - <<'PY' >"$evidence/reconciliation.json"
import json
path = '/var/lib/vectorwarp-api/config-guard.json'
value = json.load(open(path, encoding='utf-8'))
assert value['reason'] == 'receiver-journal-missing'
assert value['action'] == 'processor-stopped'
assert 'Settings Apply' in value['recovery']
print(json.dumps({key: value[key] for key in ('reason', 'action', 'recovery')}, sort_keys=True))
PY
podman exec "$container" sh -c "$ecosystem_cmd" >"$evidence/ecosystem-after.tsv"
cmp "$evidence/ecosystem-before.tsv" "$evidence/ecosystem-after.tsv" || die 'upgrade changed the host GNU Radio/UHD/SDRplay ecosystem'
printf 'previous=%s\ncandidate=%s\n' "$before" "$after" >"$evidence/versions.txt"

# Post-upgrade regression: install a valid live (non-replay, setupRequired=false)
# Usrp config so vectorwarp-health-watchdog.js exercises its live api-stopped path
# rather than returning early for setup-required. Pause config-guard.path while
# swapping config.yml directly.
podman exec "$container" systemctl stop vectorwarp-config-guard.path vectorwarp-config-guard.service
podman exec "$container" sh -c '
  node=/opt/vectorwarp/runtime/node/bin/node
  [ -x "$node" ] || node=/usr/bin/node
  "$node" -e "
    const fs = require(\"fs\");
    const yaml = require(\"/opt/vectorwarp/current/api/node_modules/js-yaml\");
    const {configurationForReceiver} = require(\"/opt/vectorwarp/current/api/config-store\");
    fs.writeFileSync(\"/etc/vectorwarp/config.yml\", yaml.dump(configurationForReceiver(\"Usrp\")));
  "
'
podman exec "$container" systemctl start vectorwarp-health-watchdog.timer
podman exec "$container" vectorwarp stop >"$evidence/post-upgrade-stop.log" 2>&1
for unit in vectorwarp-health-watchdog.timer vectorwarp-health-watchdog.service \
            vectorwarp-api.service vectorwarp-processor.service \
            vectorwarp-heimdall.service vectorwarp-restart.service \
            vectorwarp-receiver.service vectorwarp-receiver.socket; do
  ! podman exec "$container" systemctl is-active --quiet "$unit" || die "unit remained active after post-upgrade vectorwarp stop: $unit"
done
podman exec "$container" rm -f /var/lib/vectorwarp-api/health-watchdog.json
podman exec "$container" systemctl start vectorwarp-health-watchdog.service
podman exec -i "$container" python3 - <<'PY'
import json, time
from pathlib import Path
p = Path('/var/lib/vectorwarp-api/health-watchdog.json')
st = json.loads(p.read_text())
assert st.get('lastProbeReason') == 'api-stopped', st
st['apiUnhealthySince'] = int(time.time() * 1000) - 60000
p.write_text(json.dumps(st))
PY
podman exec "$container" systemctl start vectorwarp-health-watchdog.service
podman exec -i "$container" python3 - <<'PY'
import json
from pathlib import Path
st = json.loads(Path('/var/lib/vectorwarp-api/health-watchdog.json').read_text())
assert st.get('lastProbeReason') == 'api-stopped', st
PY
! podman exec "$container" systemctl is-active --quiet vectorwarp-api.service || die 'watchdog resurrected stopped API after upgrade'
! podman exec "$container" systemctl is-active --quiet vectorwarp-processor.service || die 'watchdog resurrected stopped processor after upgrade'
podman exec "$container" vectorwarp open >"$evidence/post-upgrade-open.log" 2>&1
podman exec "$container" systemctl is-active --quiet vectorwarp-api.service || die 'vectorwarp open did not start API after upgrade'
! podman exec "$container" systemctl is-active --quiet vectorwarp-processor.service || die 'vectorwarp open unexpectedly started processor on live config'
! podman exec "$container" systemctl is-active --quiet vectorwarp-health-watchdog.timer || die 'vectorwarp open unexpectedly started watchdog timer'

# Mid-transition upgrade regression: package-manager upgrade invoked while
# vectorwarp-processor.service is activating must wait cleanly instead of failing
# immediately with "cannot inspect processor state". Keep ExecStart untouched so
# vectorwarp-cohort-check verifies the real packaged entrypoint after unpack.
podman exec "$container" mkdir -p /run/systemd/system/vectorwarp-processor.service.d
podman exec -i "$container" sh -c 'cat >/run/systemd/system/vectorwarp-processor.service.d/99-upgrade-transition.conf' <<'EOF'
[Service]
ExecStartPre=/bin/sleep 3
Restart=no
EOF
podman exec "$container" systemctl daemon-reload
podman exec "$container" systemctl --no-block start vectorwarp-processor.service
trans_deadline=$((SECONDS + 8))
trans_state=
while ((SECONDS < trans_deadline)); do
  trans_state=$(podman exec "$container" systemctl show --property=ActiveState --value vectorwarp-processor.service)
  [[ $trans_state == activating ]] && break
  sleep .1
done
[[ $trans_state == activating ]] || die "expected processor activating before mid-transition upgrade, got: $trans_state"
if [[ $format == deb ]]; then
  reinstall_cmd=(env DEBIAN_FRONTEND=noninteractive apt-get --yes --reinstall -o Dpkg::Options::=--force-confold install)
else
  reinstall_cmd=(dnf --assumeyes --disablerepo='*' reinstall)
fi
run_with_log 'mid-transition candidate package upgrade' "$evidence/mid-transition-upgrade.log" \
  podman exec "$container" "${reinstall_cmd[@]}" "/tmp/candidate.$format"
podman exec "$container" systemctl is-active --quiet vectorwarp-api.service || die 'API not restored after mid-transition upgrade'
! podman exec "$container" systemctl is-active --quiet vectorwarp-processor.service || die 'processor unexpectedly active without hardware after mid-transition upgrade'
! podman exec "$container" systemctl is-active --quiet vectorwarp-health-watchdog.timer || die 'watchdog timer unexpectedly active after mid-transition upgrade'
podman exec "$container" rm -f /run/systemd/system/vectorwarp-processor.service.d/99-upgrade-transition.conf
podman exec "$container" rmdir /run/systemd/system/vectorwarp-processor.service.d 2>/dev/null || true
podman exec "$container" systemctl daemon-reload
podman exec "$container" vectorwarp stop >"$evidence/post-transition-stop.log" 2>&1
! podman exec "$container" systemctl is-active --quiet vectorwarp-processor.service || die 'processor stayed active after final stop'
! podman exec "$container" systemctl is-active --quiet vectorwarp-health-watchdog.timer || die 'watchdog timer stayed active after final stop'

if $dragonos_fixture; then
  [[ $format == deb ]] || die 'DragonOS UHD fixture requires a DEB candidate'
  # Use a second clean userspace: the real upgrade container intentionally has
  # stock UHD installed by the published package and must not be mutated into a
  # synthetic DragonOS system.
  run_with_log 'DragonOS custom UHD dependency fixture' "$evidence/dragonos-custom-uhd.log" \
    podman run --rm --security-opt=label=disable \
    -v "$candidate:/tmp/candidate.deb:ro" \
    -v "$source_root/test/packaging/dragonos-custom-uhd-fixture.sh:/tmp/fixture.sh:ro" \
    "$test_image" bash /tmp/fixture.sh /tmp/candidate.deb
fi
printf 'Published-package upgrade passed: %s -> %s\n' "$before" "$after"
