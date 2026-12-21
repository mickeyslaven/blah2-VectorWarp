#!/usr/bin/env bash
# Ubuntu runtime runners lack pkg-config and gcc.
pkg-config --atleast-version=4.3 libzmq 2>/dev/null && return 0
pkg=libzmq3-dev
[[ ${1:-} == runtime ]] && pkg=libzmq5
zmq_root=$(mktemp -d "${RUNNER_TEMP:-/tmp}/vectorwarp-zmq.XXXXXXXX")
(
  set -euo pipefail
  cd "$zmq_root"
  mkdir -p lists/partial archives/partial
  printf '%s\n' '#clear APT::Update::Post-Invoke;' '#clear APT::Update::Post-Invoke-Success;' >job.conf
  opts=(-c "$PWD/job.conf" -o Debug::NoLocking=true -o Dir::State::lists="$PWD/lists"
        -o Dir::Cache::archives="$PWD/archives" -o Dir::Cache::pkgcache=
        -o Dir::Cache::srcpkgcache= -o Acquire::Languages=none)
  apt-get "${opts[@]}" -o APT::Update::Error-Mode=any update
  apt-get "${opts[@]}" --download-only --no-install-recommends -y install --reinstall "$pkg"
  for deb in archives/*.deb; do dpkg-deb -x "$deb" .; done
)
zmq_lib="$zmq_root/usr/lib/$(uname -m)-linux-gnu"
export LD_LIBRARY_PATH="$zmq_lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
[[ $pkg == libzmq5 ]] && return 0
sed -i -e "s|^prefix=/usr$|prefix=$zmq_root/usr|" -e '/^Requires.private:/d' "$zmq_lib/pkgconfig/libzmq.pc"
export PKG_CONFIG_PATH="$zmq_lib/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"
pkg-config --atleast-version=4.3 libzmq
if [[ -n ${GITHUB_ENV:-} ]]; then
  printf 'PKG_CONFIG_PATH=%s\nLD_LIBRARY_PATH=%s\n' "$PKG_CONFIG_PATH" "$LD_LIBRARY_PATH" >> "$GITHUB_ENV"
fi
