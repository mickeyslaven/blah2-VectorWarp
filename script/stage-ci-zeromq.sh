#!/usr/bin/env bash
# Source only in disposable Ubuntu CI jobs with an older runner image.
# Use signed APT indexes and extract into job storage without running installers.
if ! pkg-config --atleast-version=4.3 libzmq; then
  zmq_root=$(mktemp -d "${RUNNER_TEMP:-/tmp}/vectorwarp-zmq.XXXXXXXX")
  (
    set -euo pipefail
    cd "$zmq_root"
    mkdir -p lists/partial archives/partial
    # Avoid the base image's package-cache cleanup hooks in the shared runner.
    printf '%s\n' '#clear APT::Update::Post-Invoke;' '#clear APT::Update::Post-Invoke-Success;' >job.conf
    opts=(-c "$PWD/job.conf" -o Debug::NoLocking=true -o Dir::State::lists="$PWD/lists"
          -o Dir::Cache::archives="$PWD/archives" -o Dir::Cache::pkgcache=
          -o Dir::Cache::srcpkgcache= -o Acquire::Languages=none)
    apt-get "${opts[@]}" -o APT::Update::Error-Mode=any update
    apt-get "${opts[@]}" --download-only --no-install-recommends -y install libzmq3-dev
    for deb in archives/*.deb; do dpkg-deb -x "$deb" .; done
    # Only the shared library is used. Static-only dependencies have system
    # include paths that would point CMake outside this job's extracted tree.
    sed -i -e "s|^prefix=/usr$|prefix=$PWD/usr|" -e '/^Requires.private:/d' usr/lib/*/pkgconfig/libzmq.pc
  )
  zmq_lib="$zmq_root/usr/lib/$(gcc -print-multiarch)"
  export PKG_CONFIG_PATH="$zmq_lib/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"
  export LD_LIBRARY_PATH="$zmq_lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
  pkg-config --atleast-version=4.3 libzmq
  if [[ -n ${GITHUB_ENV:-} ]]; then
    printf 'PKG_CONFIG_PATH=%s\nLD_LIBRARY_PATH=%s\n' "$PKG_CONFIG_PATH" "$LD_LIBRARY_PATH" >> "$GITHUB_ENV"
  fi
fi
