#!/usr/bin/env bash
set -euo pipefail

SOURCE_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd -P)
ARTIFACT="$SOURCE_DIR/build/native/artifact"
NODE_RUNTIME=
OUTPUT_DIR="$SOURCE_DIR/dist"
FORMAT=
DISTRO=
VERSION=
PACKAGE_RELEASE=1
DRY_RUN=false
PREFLIGHT_ONLY=false
TEST_ONLY=false

usage() {
  cat <<'EOF'
Usage: script/package-native.sh [options]

Build a distro-native VectorWarp release package from a native artifact.

  --format deb|rpm        Package format
  --distro NAME           ubuntu22.04, ubuntu24.04, ubuntu26.04, debian12, debian13, fedora43 or fedora44
  --version X.Y.Z         Stable release version (without v)
  --artifact PATH         Artifact made by build-native.sh
  --node-runtime PATH     Extracted official pinned Node.js Linux archive
  --output-dir PATH       Destination for package and manifest (default: dist)
  --test-only             Package only an open-test artifact; never for publication
  --preflight             Validate all inputs and tools, then stop
  --dry-run               Print the staging plan without writing a package
  -h, --help              Show this help

This script does not install dependencies, fetch files, modify the host, sign a
package, or start services. Run it inside the exact distribution named by
--distro. Release CI signs packages and repository metadata separately.
EOF
}

die() { printf 'package-native: %s\n' "$*" >&2; exit 1; }
say() { printf 'package-native: %s\n' "$*"; }
quote_command() { printf ' %q' "$@"; printf '\n'; }
run() { if $DRY_RUN; then printf '+'; quote_command "$@"; else "$@"; fi; }
need_command() { command -v "$1" >/dev/null 2>&1 || die "missing command: $1"; }

while (($#)); do
  case "$1" in
    --format) (($# >= 2)) || die '--format needs a value'; FORMAT=$2; shift 2 ;;
    --distro) (($# >= 2)) || die '--distro needs a value'; DISTRO=$2; shift 2 ;;
    --version) (($# >= 2)) || die '--version needs a value'; VERSION=$2; shift 2 ;;
    --artifact) (($# >= 2)) || die '--artifact needs a value'; ARTIFACT=$2; shift 2 ;;
    --node-runtime) (($# >= 2)) || die '--node-runtime needs a value'; NODE_RUNTIME=$2; shift 2 ;;
    --output-dir) (($# >= 2)) || die '--output-dir needs a value'; OUTPUT_DIR=$2; shift 2 ;;
    --test-only) TEST_ONLY=true; shift ;;
    --preflight) PREFLIGHT_ONLY=true; shift ;;
    --dry-run) DRY_RUN=true; shift ;;
    -h|--help) usage; exit 0 ;;
    *) die "unknown option: $1" ;;
  esac
done

[[ $FORMAT == deb || $FORMAT == rpm ]] || die '--format must be deb or rpm'
[[ $VERSION =~ ^[0-9]+\.[0-9]+\.[0-9]+$ ]] || die '--version must be a stable X.Y.Z version'
PACKAGE_VERSION=$VERSION
[[ -n $NODE_RUNTIME ]] || die '--node-runtime is required'
ARTIFACT=$(realpath -m "$ARTIFACT")
NODE_RUNTIME=$(realpath -m "$NODE_RUNTIME")
OUTPUT_DIR=$(realpath -m "$OUTPUT_DIR")
[[ $OUTPUT_DIR != / && $OUTPUT_DIR != "$SOURCE_DIR" ]] || die 'unsafe output directory'

case "$(uname -m)" in
  x86_64) DEB_ARCH=amd64; RPM_ARCH=x86_64; NODE_ARCH=x64 ;;
  aarch64|arm64) DEB_ARCH=arm64; RPM_ARCH=aarch64; NODE_ARCH=arm64 ;;
  *) die "unsupported build architecture: $(uname -m)" ;;
esac

[[ -r /etc/os-release ]] || die 'cannot identify the build distribution'
# This file contains simple distribution-owned assignments.
# shellcheck disable=SC1091
. /etc/os-release
VERSION=$PACKAGE_VERSION
target=$(python3 "$SOURCE_DIR/script/artifact-plan.py" target "$DISTRO" --format "$FORMAT" \
  --node-arch "$NODE_ARCH" --os-id "${ID:-}" --os-version "${VERSION_ID:-}" --os-codename "${VERSION_CODENAME:-}") || exit 1
read -r DISTRO_NAME DISTRO_VERSION CODENAME PACKAGE_ARCH <<<"$target"
[[ $CODENAME != - ]] || CODENAME=

for command in file realpath sha256sum stat tar visudo; do need_command "$command"; done
plan_options=(); if $TEST_ONLY; then plan_options+=(--test-only); fi
python3 "$SOURCE_DIR/script/artifact-plan.py" validate "$ARTIFACT" --level package "${plan_options[@]}"
backend=$(sed -n 's/^backend=//p' "$ARTIFACT/.vectorwarp-build")
build_os_id=$(sed -n 's/^build_os_id=//p' "$ARTIFACT/.vectorwarp-build")
build_os_version=$(sed -n 's/^build_os_version=//p' "$ARTIFACT/.vectorwarp-build")
build_arch=$(sed -n 's/^build_arch=//p' "$ARTIFACT/.vectorwarp-build")
compiled_receivers=$(sed -n 's/^compiled_receivers=//p' "$ARTIFACT/.vectorwarp-build")
local_build_receivers=$(sed -n 's/^local_build_receivers=//p' "$ARTIFACT/.vectorwarp-build")
SOURCE_COMMIT=$(bash "$SOURCE_DIR/script/artifact-source-commit.sh" "$ARTIFACT" "$SOURCE_DIR")
[[ $build_os_id == "${ID:-}" && $build_os_version == "${VERSION_ID:-}" && $build_arch == "$(uname -m)" ]] ||
  die 'artifact was not built natively on this exact distribution and architecture'
processor_file=$(file -Lb "$ARTIFACT/bin/blah2")
case "$NODE_ARCH" in
  x64) [[ $processor_file == *x86-64* || $processor_file == *x86_64* ]] || die 'processor architecture mismatch' ;;
  arm64) [[ $processor_file == *aarch64* || $processor_file == *ARM\ aarch64* ]] || die 'processor architecture mismatch' ;;
esac

[[ -x $NODE_RUNTIME/bin/node && -f $NODE_RUNTIME/LICENSE ]] ||
  die 'Node runtime must contain executable bin/node and LICENSE'
node_version=$($NODE_RUNTIME/bin/node --version 2>/dev/null || true)
expected_node=$(python3 "$SOURCE_DIR/script/artifact-plan.py" pin node)
[[ $node_version == "v$expected_node" ]] || die "Node runtime must be v$expected_node (found ${node_version:-unusable})"
node_file=$(file -Lb "$NODE_RUNTIME/bin/node")
case "$NODE_ARCH" in
  x64) [[ $node_file == *x86-64* || $node_file == *x86_64* ]] || die 'Node runtime architecture mismatch' ;;
  arm64) [[ $node_file == *aarch64* || $node_file == *ARM\ aarch64* ]] || die 'Node runtime architecture mismatch' ;;
esac

if [[ $FORMAT == deb ]]; then
  for command in dpkg-deb dpkg-shlibdeps; do need_command "$command"; done
else
  for command in rpmbuild rpm rpm2cpio cpio python3; do need_command "$command"; done
fi

say "native target: $DISTRO ($PACKAGE_ARCH)"
say "artifact: $ARTIFACT"
say "private runtime: Node.js ${node_version#v} ($NODE_ARCH)"
if $TEST_ONLY; then say 'test-only package: not for release publication'; fi
say 'services will remain disabled and stopped'
if $PREFLIGHT_ONLY; then say 'preflight passed'; exit 0; fi
if $DRY_RUN; then
  say "would stage with install-native.sh and write package to $OUTPUT_DIR"
  exit 0
fi

run mkdir -p "$OUTPUT_DIR"
if [[ $FORMAT == deb ]]; then
  EXPECTED_ASSET="vectorwarp_${VERSION}-${PACKAGE_RELEASE}_${DISTRO}_${DEB_ARCH}.deb"
else
  EXPECTED_ASSET="vectorwarp-${VERSION}-${PACKAGE_RELEASE}.fc${DISTRO_VERSION}.${RPM_ARCH}.rpm"
fi
for destination in "$OUTPUT_DIR/$EXPECTED_ASSET" "$OUTPUT_DIR/$EXPECTED_ASSET.manifest.json"; do
  [[ ! -e $destination && ! -L $destination ]] ||
    die "refusing to replace existing output: $destination"
done
WORK_DIR=$(mktemp -d "$OUTPUT_DIR/.vectorwarp-package.XXXXXX")
trap 'rm -rf "$WORK_DIR"' EXIT
STAGE="$WORK_DIR/root"
run mkdir -p "$STAGE"
run "$SOURCE_DIR/script/install-native.sh" --artifact "$ARTIFACT" --destdir "$STAGE" --target-distro "$DISTRO_NAME"

# Upstream Suite supplies no repository-wide binary redistribution grant. The
# package ships only our pinned download/build instructions and patches. Apply
# this to test packages too so lifecycle tests exercise the published layout.
run rm -f "$STAGE/opt/vectorwarp/current/bin/heimdall"
run rm -rf "$STAGE/opt/vectorwarp/current/lib/kraken" "$STAGE/opt/vectorwarp/current/share/heimdall"
run install -d -m 0755 "$STAGE/opt/vectorwarp/current/share/heimdall"
for helper in service.py controller.py; do
  run install -m 0644 "$ARTIFACT/share/heimdall/$helper" "$STAGE/opt/vectorwarp/current/share/heimdall/$helper"
done

NODE_TARGET="$STAGE/opt/vectorwarp/runtime/node"
run install -d -m 0755 "$NODE_TARGET/bin"
run install -m 0755 "$NODE_RUNTIME/bin/node" "$NODE_TARGET/bin/node"
run install -m 0644 "$NODE_RUNTIME/LICENSE" "$NODE_TARGET/LICENSE"

# Bind packaged units and helpers to the verified private Node runtime.
sed -i 's|--node /usr/bin/node|--node /opt/vectorwarp/runtime/node/bin/node|' \
  "$STAGE/usr/lib/systemd/system/vectorwarp-heimdall.service"
sed -i 's|ExecStart=/usr/bin/node |ExecStart=/opt/vectorwarp/runtime/node/bin/node |' \
  "$STAGE/usr/lib/systemd/system/vectorwarp-api.service" \
  "$STAGE/usr/lib/systemd/system/vectorwarp-health-watchdog.service" \
  "$STAGE/usr/lib/systemd/system/vectorwarp-config-guard.service"
sed -i 's|ExecCondition=/usr/bin/node |ExecCondition=/opt/vectorwarp/runtime/node/bin/node |' \
  "$STAGE/usr/lib/systemd/system/vectorwarp-api.service" \
  "$STAGE/usr/lib/systemd/system/vectorwarp-processor.service"
sed -i 's|/usr/bin/node|/opt/vectorwarp/runtime/node/bin/node|g' \
  "$STAGE/opt/vectorwarp/libexec/vectorwarp-restart"
grep -q '^ExecStart=/opt/vectorwarp/runtime/node/bin/node ' \
  "$STAGE/usr/lib/systemd/system/vectorwarp-api.service" || die 'could not bind API unit to private Node'
grep -q '^ExecStart=/opt/vectorwarp/runtime/node/bin/node ' \
  "$STAGE/usr/lib/systemd/system/vectorwarp-health-watchdog.service" ||
  die 'could not bind health watchdog to private Node'
grep -q '^ExecStart=/opt/vectorwarp/runtime/node/bin/node ' \
  "$STAGE/usr/lib/systemd/system/vectorwarp-config-guard.service" ||
  die 'could not bind config guard to private Node'
grep -q '^ExecCondition=/opt/vectorwarp/runtime/node/bin/node ' \
  "$STAGE/usr/lib/systemd/system/vectorwarp-api.service" || die 'could not bind API version check to private Node'
grep -q '^ExecCondition=/opt/vectorwarp/runtime/node/bin/node ' \
  "$STAGE/usr/lib/systemd/system/vectorwarp-processor.service" || die 'could not bind receiver startup check to private Node'
grep -q '^/opt/vectorwarp/runtime/node/bin/node ' \
  "$STAGE/opt/vectorwarp/libexec/vectorwarp-restart" || die 'could not bind restart helper to private Node'
visudo -cf "$STAGE/etc/sudoers.d/vectorwarp" >/dev/null

# The rendered integration files above replace the templates/helpers inside the
# release payload. npm command shims and executable CLI scripts are not used by
# the API; leaving them executable makes RPM infer a false /usr/bin/node
# dependency even though the verified private runtime is authoritative.
run rm -rf "$STAGE/opt/vectorwarp/current/systemd" \
  "$STAGE/opt/vectorwarp/current/libexec" \
  "$STAGE/opt/vectorwarp/current/api/node_modules/.bin"
run find "$STAGE/opt/vectorwarp/current/api/node_modules" -type f -exec chmod a-x '{}' +
# Node-backed helpers are data for the pinned private runtime, not host
# executables. Detect their interpreter shebang instead of trusting a filename
# suffix (the bearing diagnostic intentionally has none), so future helpers
# cannot silently reintroduce an RPM /usr/bin/node or /usr/bin/env dependency.
for helper in "$STAGE/opt/vectorwarp/libexec/"*; do
  [[ -f $helper ]] || continue
  first_line=
  IFS= read -r first_line <"$helper" || true
  case $first_line in '#!'*node*) run chmod 0644 "$helper" ;; esac
done
for helper in vectorwarp-health-watchdog.js vectorwarp-config-guard.js; do
  [[ -f $STAGE/opt/vectorwarp/libexec/$helper ]] || die "packaged helper is missing: $helper"
  unit=${helper%.js}.service
  grep -q "/opt/vectorwarp/libexec/$helper" "$STAGE/usr/lib/systemd/system/$unit" ||
    die "packaged $unit does not use its stable integration helper"
  ! grep -q '/opt/vectorwarp/current/libexec/' "$STAGE/usr/lib/systemd/system/$unit" ||
    die "packaged $unit points into the removed release libexec directory"
done

printf 'package=vectorwarp\nversion=%s\nsource_commit=%s\nrelease=%s\ndistro=%s\narchitecture=%s\nnode=%s\nbackend=%s\ncompiled_receivers=%s\nlocal_build_receivers=%s\ntest_only=%s\n' \
  "$VERSION" "$SOURCE_COMMIT" "$PACKAGE_RELEASE" "$DISTRO" "$PACKAGE_ARCH" "${node_version#v}" \
  "$backend" "$compiled_receivers" "$local_build_receivers" "$TEST_ONLY" \
  >"$STAGE/opt/vectorwarp/PACKAGE-METADATA"
printf '{"schema":1,"version":"%s","sourceCommit":"%s","package":"%s"}\n' \
  "$VERSION" "$SOURCE_COMMIT" "$FORMAT" >"$STAGE/opt/vectorwarp/current/BUILD-RECEIPT.json"

install -m 0755 "$SOURCE_DIR/packaging/activate-upgrade" "$STAGE/opt/vectorwarp/libexec/vectorwarp-activate-upgrade"

if [[ $FORMAT == deb ]]; then
  CONTROL="$STAGE/DEBIAN"
  install -d -m 0755 "$CONTROL" "$WORK_DIR/debian"
  # dpkg-shlibdeps requires package metadata in its working directory and
  # derives the exact ABI package names of this distribution from the ELF set.
  printf 'Source: vectorwarp\nSection: hamradio\nPriority: optional\nMaintainer: Mickey Slaven <mickeyslaven@gmail.com>\nStandards-Version: 4.6.2\n\nPackage: vectorwarp\nArchitecture: %s\nDescription: VectorWarp\n' \
    "$DEB_ARCH" >"$WORK_DIR/debian/control"
  printf 'libblah2-capture-core 1 vectorwarp (= %s-%s)\n' \
    "$VERSION" "$PACKAGE_RELEASE" >"$WORK_DIR/debian/shlibs.local"
  binaries=(
    "$STAGE/opt/vectorwarp/current/bin/blah2"
    "$STAGE/opt/vectorwarp/current/bin/blah2-gpu-worker"
    "$STAGE/opt/vectorwarp/current/bin/blah2-gpu-vulkan.so"
    "$STAGE/opt/vectorwarp/current/bin/blah2-gpu-wideband-vulkan.so"
    "$STAGE/opt/vectorwarp/current/bin/blah2-gpu-resident-vulkan.so"
    "$STAGE/opt/vectorwarp/current/bin/libblah2-capture-core.so.1"
    "$STAGE/opt/vectorwarp/current/bin/blah2-receiver-usrp.so"
    "$STAGE/opt/vectorwarp/current/bin/blah2-receiver-hackrf.so"
    "$STAGE/opt/vectorwarp/current/bin/blah2-receiver-networkiq.so"
    "$STAGE/opt/vectorwarp/current/bin/blah2-iq-send"
    "$STAGE/opt/vectorwarp/runtime/node/bin/node"
  )
  shlib_args=()
  for binary in "${binaries[@]}"; do shlib_args+=("-e$binary"); done
  # Our private capture ABI is provided inside this same package. The optional
  # RSPduo module additionally needs the separately licensed vendor API, so it
  # must not make that unavailable library a mandatory package dependency.
  shlibs_output=$(cd "$WORK_DIR" && dpkg-shlibdeps -O -xvectorwarp \
    -l"$STAGE/opt/vectorwarp/current/bin" "${shlib_args[@]}")
  shlibs=${shlibs_output#shlibs:Depends=}
  [[ -n $shlibs && $shlibs != "$shlibs_output" ]] || die 'could not derive Debian runtime dependencies'
  [[ $shlibs == *libzmq* ]] || die "Debian runtime dependencies missing libzmq: $shlibs"
  installed_size=$(du -sk "$STAGE" | awk '{print $1}')
  if $TEST_ONLY; then package_summary='Test-only package: Kraken, USRP and dual HackRF adapters; no RSPduo adapter.'; else package_summary='One package includes Kraken, USRP and dual HackRF adapters plus a local RSPduo source kit. RSPduo requires the separately installed SDRplay API and an explicit local build.'; fi
  # APT installs Recommends by default, keeping stock B210 tools/images/udev
  # ready without making Ubuntu's exact uhd-host/libuhd pairing mandatory for
  # compatible DragonOS or other custom UHD stacks. dpkg-shlibdeps above still
  # places the actual libuhd ABI requirement in Depends.
  printf 'Package: vectorwarp\nVersion: %s-%s\nArchitecture: %s\nMaintainer: Mickey Slaven <mickeyslaven@gmail.com>\nInstalled-Size: %s\nDepends: %s, systemd, sudo, python3, python3-apt, passwd, util-linux, g++, binutils, cmake, ninja-build, make, git, pkg-config, libeigen3-dev, libusb-1.0-0-dev, libssl-dev, zlib1g-dev, ca-certificates\nRecommends: uhd-host\nSection: hamradio\nPriority: optional\nHomepage: https://github.com/mickeyslaven/blah2-VectorWarp\nDescription: Native passive-radar processor and web interface\n %s Fresh installation never starts radar.\n' \
    "$VERSION" "$PACKAGE_RELEASE" "$DEB_ARCH" "$installed_size" "$shlibs" "$package_summary" >"$CONTROL/control"
  printf '/etc/vectorwarp/config.yml\n/etc/sudoers.d/vectorwarp\n' >"$CONTROL/conffiles"
  if [[ -f $STAGE/etc/vectorwarp-management/receivers.json ]]; then
    printf '/etc/vectorwarp-management/receivers.json\n' >>"$CONTROL/conffiles"
  fi
  install -m 0755 "$SOURCE_DIR/packaging/deb/postinst" "$CONTROL/postinst"
  install -m 0755 "$SOURCE_DIR/packaging/deb/preinst" "$CONTROL/preinst"
  install -m 0755 "$SOURCE_DIR/packaging/deb/prerm" "$CONTROL/prerm"
  install -m 0755 "$SOURCE_DIR/packaging/deb/postrm" "$CONTROL/postrm"
  ASSET="vectorwarp_${VERSION}-${PACKAGE_RELEASE}_${DISTRO}_${DEB_ARCH}.deb"
  dpkg-deb --build --root-owner-group "$STAGE" "$WORK_DIR/$ASSET"
  deb_identity="$(dpkg-deb -f "$WORK_DIR/$ASSET" Package) $(dpkg-deb -f "$WORK_DIR/$ASSET" Version) $(dpkg-deb -f "$WORK_DIR/$ASSET" Architecture)"
  [[ $deb_identity == "vectorwarp $VERSION-$PACKAGE_RELEASE $DEB_ARCH" ]] ||
    die "Debian package identity mismatch: $deb_identity"
  MANIFEST_RELEASE=$PACKAGE_RELEASE
else
  TOPDIR="$WORK_DIR/rpmbuild"
  install -d "$TOPDIR/BUILD" "$TOPDIR/BUILDROOT" "$TOPDIR/RPMS" "$TOPDIR/SOURCES" "$TOPDIR/SPECS" "$TOPDIR/SRPMS"
  # The spec appends this finalizer AFTER the complete distro BRP chain. Binding
  # before brp-strip-comment-note (even after a manual strip) is not sufficient.
  install -m 0644 "$SOURCE_DIR/script/finalize-rspduo-kit.py" \
    "$TOPDIR/SOURCES/finalize-rspduo-kit.py"
  tar -C "$STAGE" -cf "$TOPDIR/SOURCES/vectorwarp-root.tar" .
  RPM_RELEASE="${PACKAGE_RELEASE}.fc${DISTRO_VERSION}"
  sed -e "s|@VERSION@|$VERSION|g" -e "s|@RPM_RELEASE@|$RPM_RELEASE|g" \
    "$SOURCE_DIR/packaging/rpm/vectorwarp.spec.in" |
    awk -v script="$SOURCE_DIR/packaging/deb/preinst" '
      $0 == "@UPGRADE_PRE_SCRIPT@" {
        while ((getline line < script) > 0) print line
        close(script)
        next
      }
      { print }
    ' >"$TOPDIR/SPECS/vectorwarp.spec"
  if $TEST_ONLY; then
    sed -i -e '/^package includes Kraken, USRP and dual HackRF receiver adapters plus a local$/c\TEST-ONLY package includes Kraken, USRP and dual HackRF receiver adapters; it deliberately excludes RSPduo and is not for publication.' \
      -e '/^RSPduo source kit, CPU processing and optional Vulkan acceleration selected at$/d' \
      -e '/^runtime\. RSPduo needs the separately installed SDRplay API and an explicit$/d' \
      -e '/^local build\. Receiver software is checked in Settings\.$/d' \
      "$TOPDIR/SPECS/vectorwarp.spec"
  fi
  rpmbuild --define "_topdir $TOPDIR" --define "_arch $RPM_ARCH" -bb "$TOPDIR/SPECS/vectorwarp.spec"
  rpm_file=$(find "$TOPDIR/RPMS" -type f -name 'vectorwarp-*.rpm' ! -name '*debuginfo*' -print -quit)
  [[ -n $rpm_file ]] || die 'rpmbuild did not produce a package'
  ASSET="vectorwarp-${VERSION}-${RPM_RELEASE}.${RPM_ARCH}.rpm"
  mv "$rpm_file" "$WORK_DIR/$ASSET"
  rpm_identity=$(rpm -qp --qf '%{NAME} %{VERSION} %{RELEASE} %{ARCH}' "$WORK_DIR/$ASSET")
  [[ $rpm_identity == "vectorwarp $VERSION $RPM_RELEASE $RPM_ARCH" ]] ||
    die "RPM package identity mismatch: $rpm_identity"
  if rpm -qp --requires "$WORK_DIR/$ASSET" | grep -Fxq /usr/bin/node; then
    die 'RPM incorrectly depends on system Node instead of its private runtime'
  fi
  if ! rpm -qp --requires "$WORK_DIR/$ASSET" | grep -q 'libzmq\.so'; then
    die 'RPM runtime dependencies missing libzmq'
  fi
  extracted="$WORK_DIR/rpm-verify"
  install -d "$extracted"
  (cd "$extracted" && rpm2cpio "$WORK_DIR/$ASSET" | cpio -idm --quiet)
  python3 - "$extracted/opt/vectorwarp/current" "$TEST_ONLY" <<'PY'
import json, pathlib, runpy, sys
root = pathlib.Path(sys.argv[1])
identity = runpy.run_path(str(root.parent / 'libexec/vectorwarp-cohort-check'))
root = root.resolve()
identity['check_declared_hashes'](root)
if sys.argv[2] == 'true':
    sys.exit(0)
value = json.loads((root / 'receiver-source/rspduo/kit.json').read_text())
if identity['file_hash'](root / 'bin/libblah2-capture-core.so.1') != value.get('core_sha256'):
    raise SystemExit('final RPM core hash does not match local RSPduo kit')
PY
  MANIFEST_RELEASE=$RPM_RELEASE
fi

sha256=$(sha256sum "$WORK_DIR/$ASSET" | awk '{print $1}')
size=$(stat -c %s "$WORK_DIR/$ASSET")
manifest="$WORK_DIR/$ASSET.manifest.json"
{
  printf '{\n'
  printf '  "name": "vectorwarp",\n'
  printf '  "version": "%s",\n' "$VERSION"
  printf '  "release": "%s",\n' "$MANIFEST_RELEASE"
  printf '  "format": "%s",\n' "$FORMAT"
  printf '  "distro": "%s",\n' "$DISTRO_NAME"
  printf '  "distro_version": "%s",\n' "$DISTRO_VERSION"
  if [[ -n $CODENAME ]]; then printf '  "codename": "%s",\n' "$CODENAME"; fi
  printf '  "arch": "%s",\n' "$PACKAGE_ARCH"
  printf '  "filename": "%s",\n' "$ASSET"
  printf '  "sha256": "%s",\n' "$sha256"
  printf '  "size": %s,\n' "$size"
  printf '  "backend": "%s",\n' "$backend"
  python3 -c 'import json,sys
for name,value in zip(("compiled_receivers","local_build_receivers"),sys.argv[1:]):
    print("  " + json.dumps(name) + ": " + json.dumps(value.split(",") if value else []) + ",")' \
    "$compiled_receivers" "$local_build_receivers"
  printf '  "test_only": %s,\n' "$TEST_ONLY"
  printf '  "gpu": "auto",\n'
  printf '  "node_version": "%s"\n' "$expected_node"
  printf '}\n'
} >"$manifest"

# WORK_DIR is deliberately created inside OUTPUT_DIR, so hard links provide an
# atomic no-clobber publish on the same filesystem. Roll back only the package
# link created by this invocation if publishing its sidecar loses a race.
ln "$WORK_DIR/$ASSET" "$OUTPUT_DIR/$ASSET" ||
  die "refusing to replace existing output: $OUTPUT_DIR/$ASSET"
if ! ln "$manifest" "$OUTPUT_DIR/$ASSET.manifest.json"; then
  rm -f -- "$OUTPUT_DIR/$ASSET"
  die "refusing to replace existing output: $OUTPUT_DIR/$ASSET.manifest.json"
fi
say "package ready: $OUTPUT_DIR/$ASSET"
say "manifest ready: $OUTPUT_DIR/$ASSET.manifest.json"
if $TEST_ONLY; then say 'test-only package is unsigned and must not be published'; else say 'package is unsigned; release CI must sign and re-hash it before publication'; fi
