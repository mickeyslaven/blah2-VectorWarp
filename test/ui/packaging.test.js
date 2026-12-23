'use strict';

// Static/staged packaging acceptance. This test never invokes a package
// manager, modifies system configuration, starts services or touches hardware.
const assert = require('assert');
const fs = require('fs');
const path = require('path');
const {spawnSync} = require('child_process');

const root = path.resolve(__dirname, '../..');
const read = relative => fs.readFileSync(path.join(root, relative), 'utf8');
const packageScript = read('script/package-native.sh');
const releaseInstaller = read('script/install-release.sh');
const nativeInstaller = read('script/install-native.sh');
const buildScript = read('script/build-native.sh');
const debPostinst = read('packaging/deb/postinst');
const debPrerm = read('packaging/deb/prerm');
const rpmSpec = read('packaging/rpm/vectorwarp.spec.in');
const nodePin = read('packaging/node-runtime.env');
const nodeRuntime = Object.fromEntries(nodePin.split('\n').filter(line => /^NODE_[A-Z0-9_]+=/.test(line))
  .map(line => line.split(/=(.*)/s).slice(0, 2)));

const debianUhdRelationshipCheck = spawnSync('node', [path.join(root,
  'test/packaging/debian_uhd_relationship.test.js')], {encoding: 'utf8'});
assert.equal(debianUhdRelationshipCheck.status, 0,
  `Debian/DragonOS UHD relationship: ${debianUhdRelationshipCheck.stdout}${debianUhdRelationshipCheck.stderr}`);
const macosPythonLinkCheck = spawnSync('python3', [path.join(root,
  'test/packaging/test_macos_homebrew_python_links.py')], {encoding: 'utf8'});
assert.equal(macosPythonLinkCheck.status, 0,
  `Intel macOS Python link normalization: ${macosPythonLinkCheck.stdout}${macosPythonLinkCheck.stderr}`);

assert.match(buildScript, /cmake -G Ninja/);
assert.match(buildScript, /arm\*\|aarch64\|s390x\|ppc64le\|riscv\*/);
assert.match(buildScript, /VCPKG_FORCE_SYSTEM_BINARIES=1/);
assert.match(buildScript, /vcpkg_cmake_prefix=\(env CMAKE_POLICY_VERSION_MINIMUM=3\.5\)/);
assert.match(buildScript, /native-compiler-aliases/);
assert.match(buildScript, /-dumpmachine/);
assert.match(buildScript, /does not match host/);
assert.doesNotMatch(read('cmake/RapidJson.cmake'), /Wno-error=template-body/);
for (const manifestName of ['lib/vcpkg.json']) {
  const manifest = JSON.parse(read(manifestName));
  assert.deepEqual(manifest.dependencies.find(({name}) => name === 'rapidjson'),
    {name: 'rapidjson', 'version>=': '2023-07-17'});
  assert.deepEqual(manifest.overrides.find(({name}) => name === 'rapidjson'),
    {name: 'rapidjson', 'version-date': '2023-07-17'});
}

const receiverBuildCheck = spawnSync('python3', [path.join(root,
  'test/packaging/test_receiver_build.py')], {encoding: 'utf8'});
assert.equal(receiverBuildCheck.status, 0,
  `receiver build/install contract: ${receiverBuildCheck.stdout}${receiverBuildCheck.stderr}`);
const receiverSmokeCheck = spawnSync('python3', [path.join(root,
  'test/packaging/test_smoke_receiver_status.py')], {encoding: 'utf8'});
assert.equal(receiverSmokeCheck.status, 0,
  `receiver smoke schema: ${receiverSmokeCheck.stdout}${receiverSmokeCheck.stderr}`);
const artifactPlanCheck = spawnSync('python3', [path.join(root,
  'test/packaging/test_artifact_plan.py')], {encoding: 'utf8'});
assert.equal(artifactPlanCheck.status, 0,
  `canonical artifact admission: ${artifactPlanCheck.stdout}${artifactPlanCheck.stderr}`);
for (const contract of [
  'test_ci_workflows.py',
  'test_release_matrix.py',
  'test_sdrplay_distribution.py',
  'test_install_docs.py'
]) {
  const result = spawnSync('python3', [path.join(root, 'test/packaging', contract)], {encoding: 'utf8'});
  assert.equal(result.status, 0, `${contract}: ${result.stdout}${result.stderr}`);
}
const gpuSetupCheck = spawnSync('python3', [path.join(root,
  'test/packaging/test_gpu_setup.py')], {encoding: 'utf8'});
assert.equal(gpuSetupCheck.status, 0,
  `Pi-only signed-native GPU setup/access contract: ${gpuSetupCheck.stdout}${gpuSetupCheck.stderr}`);
assert.match(buildScript, /-DBUILD_TESTING=OFF -DBLAH2_OUTPUT_DIR="\$ARTIFACT_TMP\/bin"/);
assert.match(packageScript, /"test_only": %s/);
assert.match(packageScript, /BUILD-RECEIPT\.json/);
assert.match(read('script/artifact-source-commit.sh'), /artifact source commit does not match packaging source checkout/);
assert.match(packageScript, /current\/BUILD-RECEIPT\.json/);
assert.match(buildScript, /source_commit=%s/);
assert.match(packageScript, /sourceCommit/);
assert.match(packageScript, /artifact-source-commit\.sh" "\$ARTIFACT" "\$SOURCE_DIR"/);
assert.match(read('script/artifact-source-commit.sh'), /git -C "\$source_dir" rev-parse HEAD/);
assert.match(packageScript, /TEST-ONLY package includes Kraken, USRP and dual HackRF/);
assert.match(packageScript, /local RSPduo source kit/);
assert.match(buildScript, /stage-rspduo-kit\.py/);
assert.match(buildScript, /local_build_receivers=%s/);
assert.match(buildScript, /test_only=%s/);
assert.match(rpmSpec, /__requires_exclude.*libsdrplay_api/);
assert.match(debPrerm, /systemctl stop[\s\S]*vectorwarp-sdrplay-build\.service/,
  'Package removal must stop the local RSPduo build oneshot before removing its files.');
assert.match(rpmSpec, /%preun[\s\S]*systemctl stop[\s\S]*vectorwarp-sdrplay-build\.service/,
  'RPM removal must stop the local RSPduo build oneshot before removing its files.');
const receiverModules = read('cmake/ReceiverModules.cmake');
const macRspduoRpath = /if\(APPLE\)\s+(?:#[^\n]*\n\s*)*set_property\(TARGET blah2ReceiverRspduo APPEND PROPERTY INSTALL_RPATH "\/usr\/local\/lib"\)\s+endif\(\)/;
assert.match(receiverModules, macRspduoRpath,
  'The macOS RSPduo module alone may use the externally installed SDK runtime path.');
assert.doesNotMatch(receiverModules.replace(macRspduoRpath, ''), /INSTALL_RPATH[^\n]*\/usr\/local\/lib/,
  'Linux package targets must not acquire the macOS SDK runtime path.');
assert.doesNotMatch(rpmSpec, /QA_RPATHS|__brp_check_rpaths/,
  'Universal packages must retain the normal RPM RPATH checks');
assert.doesNotMatch(packageScript, /strip --strip-unneeded/,
  'Pre-stripping does not replace finalization after the complete RPM BRP chain.');
assert.match(rpmSpec, /%global vectorwarp_saved_os_install_post %\{__os_install_post\}/,
  'Keep every distro BRP command before binding the local adapter kit.');
assert.match(rpmSpec, /%global __os_install_post %\{vectorwarp_saved_os_install_post\} \/usr\/bin\/python3 -I "%\{SOURCE1\}" "%\{buildroot\}"/,
  'Finalize the kit only after normal distro post-processing.');
assert.match(packageScript, /SOURCES\/finalize-rspduo-kit\.py/);
assert.match(packageScript, /rpmbuild rpm rpm2cpio cpio python3/,
  'RPM extraction verifies the final kit/core binding with explicit rpm2cpio and cpio tools.');
assert.match(packageScript, /final RPM core hash does not match local RSPduo kit/,
  'The extracted final RPM, not an intermediate staging tree, is authoritative for kit/core binding.');
assert.match(read('src/capture/ReceiverLoader.cpp'),
  /open_receiver_library\(path, std::strcmp\(module.receiver, "RspDuo"\) == 0 \?\s*"\/usr\/local\/lib\/libsdrplay_api.so.3.15" : nullptr, "libsdrplay_api.so.3"\)/,
  'Only RSPduo may use the exact fixed vendor-library fallback');

// Matrix jobs must not upload immutable artifacts under the same name.
const ciWorkflow = read('.github/workflows/ci.yml');
assert.ok(ciWorkflow.includes('name: upstream-diff-ubuntu-24.04-${{ github.sha }}'));
assert.ok(ciWorkflow.includes('name: native-build-${{ matrix.runner }}-${{ github.sha }}'));
assert.ok(ciWorkflow.includes('name: unified-ctest-${{ matrix.runner }}-${{ matrix.shard }}-${{ github.sha }}'));

for (const relative of [
  'script/package-native.sh',
  'script/install-release.sh',
  'script/smoke-native-package.sh',
  'script/build-native.sh',
  'packaging/deb/postinst',
  'packaging/deb/prerm',
  'packaging/deb/postrm'
]) {
  const check = spawnSync('bash', ['-n', path.join(root, relative)], {encoding: 'utf8'});
  assert.equal(check.status, 0, `${relative}: ${check.stderr}`);
}

assert.match(packageScript, /dpkg-shlibdeps/);
assert.match(packageScript, /Depends: %s, systemd/,
  'Debian runtime libraries must remain automatically derived from the packaged ELF set.');
assert.doesNotMatch(packageScript, /Depends:(?:(?!\\n).)*uhd-host/,
  'A stock uhd-host must not block compatible custom UHD runtime packages.');
assert.match(packageScript, /Recommends: uhd-host/,
  'Stock APT installs UHD host tools, images and the vendor udev rule by default.');
assert.match(packageScript, /rpmbuild/);
assert.match(rpmSpec, /^Requires:\s+uhd-firmware$/m,
  'Fedora packages need the matching B210 firmware image subpackage.');
assert.match(rpmSpec, /usermod --append --groups usrp vectorwarp/,
  'Fedora UHD grants B210 device nodes to the usrp group; the processor account must join it.');
assert.match(rpmSpec, /systemd-sysusers \/usr\/lib\/sysusers\.d\/uhd\.conf/,
  'Fedora package setup must not depend on UHD sysusers transaction ordering.');
assert.match(nativeInstaller,
  /\$RECEIVER_TYPES == \*Usrp\* && \$TARGET_DISTRO == fedora[\s\S]*usermod --append --groups usrp vectorwarp/,
  'A direct Fedora source install needs the same official UHD device-node group.');
assert.match(packageScript, /dpkg-deb --build --root-owner-group/);
assert.match(packageScript, /dpkg-deb -f "\$WORK_DIR\/\$ASSET" Package/);
assert.match(packageScript, /dpkg-deb -f "\$WORK_DIR\/\$ASSET" Version/);
assert.match(packageScript, /dpkg-deb -f "\$WORK_DIR\/\$ASSET" Architecture/);
assert.match(packageScript, /rpm -qp --qf/);
assert.match(packageScript, /install-native\.sh.*--artifact.*--destdir/s);
assert.match(packageScript, /visudo -cf/);
assert.match(packageScript, /Node runtime architecture mismatch/);
assert.match(packageScript,
  /ExecCondition=\/opt\/vectorwarp\/runtime\/node\/bin\/node[\s\S]*vectorwarp-api\.service[\s\S]*ExecCondition=\/opt\/vectorwarp\/runtime\/node\/bin\/node[\s\S]*vectorwarp-processor\.service/,
  'Binary packages must bind API and receiver conditions to their private Node runtime.');
assert.match(packageScript,
  /ExecStart=\/opt\/vectorwarp\/runtime\/node\/bin\/node[\s\S]*vectorwarp-health-watchdog\.service[\s\S]*vectorwarp-config-guard\.service/,
  'Binary packages must bind watchdog and config-guard services to their private Node runtime.');
assert.match(packageScript,
  /case \$first_line in '#!'\*node\*\) run chmod 0644 "\$helper"/,
  'Every packaged Node-shebang helper must be excluded from executable RPM dependency scanning.');
assert.match(packageScript, /packaged helper is missing/);
assert.match(packageScript, /does not use its stable integration helper/);
assert.match(packageScript, /points into the removed release libexec directory/);
assert.doesNotMatch(packageScript,
  /ExecStartPre=\/opt\/vectorwarp\/runtime\/node\/bin\/node /,
  'Packaging must not restore the retired restart-looping receiver pre-check.');
assert.match(packageScript, /bin\/blah2-gpu-vulkan\.so/);
assert.match(packageScript, /RPM incorrectly depends on system Node/);
assert.match(packageScript, /api\/node_modules\/\.bin/);
assert.match(packageScript, /refusing to replace existing output/);
assert.match(packageScript, /ln "\$WORK_DIR\/\$ASSET" "\$OUTPUT_DIR\/\$ASSET"/);
assert.doesNotMatch(packageScript, /apt(-get)? install|dnf install|curl |wget /);

const packageSmoke = read('script/smoke-native-package.sh');
assert.match(packageSmoke, /apt-get --yes install/);
assert.match(packageSmoke, /dnf --assumeyes install/);
assert.match(packageSmoke, /opt\/vectorwarp\/runtime\/node\/bin\/node/);
assert.match(packageSmoke, /\/api\/system\/status/);
assert.match(packageSmoke, /\/api\/config\/capabilities/);
assert.match(packageSmoke, /test\/packaging\/check_api_address_families\.py/,
  'Package smoke must exercise the API under the rendered address-family filter.');
assert.match(packageSmoke, /runuser --user vectorwarp-api/);
assert.match(packageSmoke, /--supp-group vectorwarp-config/);
assert.match(packageSmoke, /exec sudo -- bash "\$0" --test-only --package "\$package_arg"/);
assert.match(packageSmoke, /test-only smoke requires the exact open-test receiver metadata/);
assert.match(packageSmoke, /stable smoke requires the all-receiver package metadata/);
assert.match(packageSmoke, /local_build_receivers/);
assert.match(packageSmoke, /localBuildable/);
assert.match(packageSmoke, /\/display\/configuration\//);
assert.doesNotMatch(packageSmoke, /systemctl|vectorwarp-processor/);
const releaseWorkflow = read('.github/workflows/release-packages.yml');
const standaloneWorkflow = read('.github/workflows/macos-standalone.yml');
const debBuilderDeps = read('packaging/linux-builders/deps-deb.txt');
const rpmBuilderDeps = read('packaging/linux-builders/deps-rpm.txt');
assert.doesNotMatch(releaseWorkflow, /\blibhackrf-devel\b/, 'Fedora calls its SDK package hackrf-devel');
assert.doesNotMatch(rpmBuilderDeps, /\blibhackrf-devel\b/, 'Fedora calls its SDK package hackrf-devel');
assert.ok(releaseWorkflow.includes('packaging/linux-builders/deps-deb.txt'),
  'Debian-family fallback builder must consume the canonical deps-deb.txt manifest');
assert.ok(releaseWorkflow.includes('packaging/linux-builders/deps-rpm.txt'),
  'Fedora fallback builder must consume the canonical deps-rpm.txt manifest');
assert.ok(read('packaging/linux-builders/Containerfile.deb').includes('packaging/linux-builders/deps-deb.txt'));
assert.ok(read('packaging/linux-builders/Containerfile.rpm').includes('packaging/linux-builders/deps-rpm.txt'));
for (const pkg of ['libhackrf-dev', 'libusb-1.0-0-dev', 'libuhd-dev', 'uhd-host', 'libboost-dev']) {
  assert.match(debBuilderDeps, new RegExp(`^${pkg.replace(/\./g, '\\.')}$`, 'm'),
    `Canonical Debian-family builder deps must include ${pkg}`);
}
for (const pkg of ['cpio', 'hackrf-devel', 'libusb1-devel', 'uhd-devel', 'boost-devel']) {
  assert.match(rpmBuilderDeps, new RegExp(`^${pkg.replace(/\./g, '\\.')}$`, 'm'),
    `Canonical Fedora builder deps must include ${pkg}`);
}
assert.match(read('docs/SETUP.md'), /\]\(INSTALL\.md\)/,
  'Receiver setup must point to the canonical installation instructions');
const sourceSetup = read('docs/INSTALL.md').replace(/\\\n\s*/g, ' ');
assert.match(sourceSetup, /sudo apt install[^\n]*\blibuhd-dev\b[^\n]*\blibboost-dev\b[^\n]*\blibhackrf-dev\b[^\n]*\blibusb-1\.0-0-dev\b/,
  'The source quickstart must include both SDK header dependencies');
assert.match(sourceSetup, /sudo dnf install[^\n]*\buhd-devel\b[^\n]*\bboost-devel\b[^\n]*\bhackrf-devel\b[^\n]*\blibusb1-devel\b/);
assert.doesNotMatch(sourceSetup, /\blibhackrf-devel\b/);
const packagingGuide = read('packaging/README.md');
assert.ok(packagingGuide.includes('x86-64 (amd64 / x86_64)'));
assert.ok(packagingGuide.includes('ARM64 (arm64 / aarch64)'));
assert.match(releaseWorkflow, /expected \{len\(expected\)\} package manifests/);
assert.match(releaseWorkflow, /-eq 12/);
assert.match(releaseWorkflow, /Stable tags must point to the exact current main commit/);
assert.match(releaseWorkflow, /Unsigned test packages must be built from the exact current main commit/);
assert.match(releaseWorkflow, /'version': version, 'source_commit': source_commit\.lower\(\)/);
assert.match(releaseWorkflow, /--expected-source-commit .*--require-release-matrix/s);
assert.match(releaseWorkflow, /SHA256SUMS\.asc/);
assert.match(releaseWorkflow, /gpgv --keyring repository\/keys\/vectorwarp\.gpg/);
const publishWorkflow = read('.github/workflows/publish-package-repository.yml');
assert.match(publishWorkflow, /Release assets do not match the immutable release tag/);
assert.match(publishWorkflow, /--expected-version .*--expected-source-commit .*--require-release-matrix/s);
assert.match(publishWorkflow, /cmp packages\/vectorwarp-archive-key\.asc packaging\/keys\/vectorwarp\.asc/);
assert.match(publishWorkflow, /gpgv --keyring .*SHA256SUMS\.asc packages\/SHA256SUMS/s);

assert.match(nodePin, /^NODE_VERSION=24\.22\.1$/m);
assert.match(nodePin, /^NODE_X64_SHA256=[0-9a-f]{64}$/m);
assert.match(nodePin, /^NODE_ARM64_SHA256=[0-9a-f]{64}$/m);
assert.match(nodePin, /^NODE_DARWIN_X64_SHA256=[0-9a-f]{64}$/m);
assert.match(nodePin, /^NODE_DARWIN_ARM64_SHA256=[0-9a-f]{64}$/m);
assert.ok(standaloneWorkflow.includes('source packaging/node-runtime.env'));
assert.ok(standaloneWorkflow.includes('NODE_DARWIN_ARM64_SHA256'));
assert.ok(!standaloneWorkflow.includes('NODE_DARWIN_X64_SHA256'));
assert.ok(standaloneWorkflow.includes('VECTORWARP_STANDALONE_NODE'));
assert.doesNotMatch(standaloneWorkflow, /brew --prefix node@24/,
  'Standalone packages must use the checksum-pinned official Node runtime');
assert.match(read('script/check-node-version.js'), /22\.23\.4\+, 24\.22\.1\+, or 26\.12\.1\+/);
assert.match(buildScript, /build_os_id=/);
assert.match(buildScript, /build_os_version=/);
assert.match(buildScript, /build_arch=/);
assert.match(buildScript, /for command in .*ninja/);
assert.match(buildScript, /env CMAKE_POLICY_VERSION_MINIMUM=3\.5/);
assert.match(buildScript, /licenses\/VkFFT\.txt/);

assert.match(debPostinst, /systemd-sysusers/);
assert.match(debPostinst, /systemd-tmpfiles/);
assert.match(read('contrib/systemd/vectorwarp.tmpfiles'),
  /^d \/var\/lib\/vectorwarp-api\/calibration 0750 vectorwarp-api vectorwarp-api -$/m,
  'Package activation must repair the writable statistics-ledger directory');
assert.match(read('contrib/systemd/vectorwarp.tmpfiles'),
  /^d \/var\/lib\/vectorwarp\/recordings 2770 vectorwarp vectorwarp-config -$/m,
  'Recordings directory must carry setgid 2770 so imported .vwr files remain readable by vectorwarp-processor');
assert.match(debPostinst, /\/opt\/vectorwarp\/libexec\/vectorwarp-activate-web/);
const webActivation = read('script/vectorwarp-activate-web');
assert.match(webActivation, /is-active --quiet vectorwarp-api\.service/);
assert.match(webActivation, /is-active --quiet vectorwarp-receiver\.service/);
assert.match(webActivation, /systemctl enable vectorwarp-api\.service/);
assert.match(webActivation, /systemctl start vectorwarp-receiver\.socket/);
assert.match(webActivation, /systemctl --job-mode=ignore-dependencies start vectorwarp-api\.service/);
assert.doesNotMatch(debPostinst, /systemctl[^\n]*vectorwarp-processor\.service/);
assert.match(rpmSpec, /%config\(noreplace\).*\/etc\/vectorwarp\/config\.yml/);
const rpmPost = rpmSpec.match(/%post\n([\s\S]*?)\n%postun/)[1];
assert.match(rpmPost, /\/opt\/vectorwarp\/libexec\/vectorwarp-activate-web/);
assert.doesNotMatch(rpmPost, /systemctl[^\n]*vectorwarp-processor\.service/);

assert.match(releaseInstaller, /EXPECTED_FINGERPRINT=@SIGNING_FINGERPRINT@/);
assert.match(releaseInstaller, /\[0-9A-F\]\{40\}/);
assert.match(releaseInstaller, /Signed-By: \/usr\/share\/keyrings\/vectorwarp-archive-keyring\.gpg/);
assert.match(releaseInstaller, /gpgcheck=1/);
assert.match(releaseInstaller, /repo_gpgcheck=1/);
assert.doesNotMatch(releaseInstaller, /trusted=yes|no-gpg-check|gpgcheck=0/);
assert.match(releaseInstaller, /--start-web/);
assert.match(releaseInstaller, /systemctl enable --now vectorwarp-api\.service/);
assert.doesNotMatch(releaseInstaller, /systemctl enable --now vectorwarp-processor\.service/);

// These are os-release metadata fixtures, not DragonOS ISO boots. Sourcing is
// deliberate: install-release.sh returns before parsing arguments or touching
// the host when it is not its own process.
function detectPlatform(id, version, ubuntuCodename, versionCodename, machine,
  dpkgArch = (machine === 'x86_64' ? 'amd64' : 'arm64'), variantId = '') {
  const command = [
    'source "$1"',
    'detect_platform "$2" "$3" "$4" "$5" "$6" "$7" "$8"',
    'printf "%s/%s/%s" "$manager" "$codename" "$package_arch"'
  ].join('; ');
  return spawnSync('bash', ['-c', command, 'packaging-detector',
    path.join(root, 'script/install-release.sh'), id, version, ubuntuCodename,
    versionCodename, machine, dpkgArch, variantId], {encoding: 'utf8'});
}

for (const [id, version, ubuntuCodename, versionCodename, machine, expected, dpkgArch, variantId] of [
  ['ubuntu', '22.04', 'jammy', 'jammy', 'x86_64', 'apt/jammy/amd64'],
  ['ubuntu', '22.04', 'jammy', 'jammy', 'aarch64', 'apt/jammy/arm64'],
  ['ubuntu', '24.04', 'noble', 'noble', 'x86_64', 'apt/noble/amd64'],
  ['ubuntu', '24.04', 'noble', 'noble', 'arm64', 'apt/noble/arm64'],
  ['ubuntu', '26.04', 'resolute', 'resolute', 'x86_64', 'apt/resolute/amd64'],
  ['ubuntu', '26.04', 'resolute', 'resolute', 'arm64', 'apt/resolute/arm64'],
  ['debian', '12', '', 'bookworm', 'aarch64', 'apt/bookworm/arm64'],
  ['debian', '12', '', 'bookworm', 'arm64', 'apt/bookworm/arm64'],
  ['debian', '13', '', 'trixie', 'x86_64', 'apt/trixie/amd64'],
  ['debian', '13', '', 'trixie', 'arm64', 'apt/trixie/arm64'],
  ['raspbian', '13', '', 'trixie', 'aarch64', 'apt/trixie/arm64'],
  ['raspbian', '13', '', 'trixie', 'arm64', 'apt/trixie/arm64'],
  ['debian', '13', '', 'trixie', 'aarch64', 'apt/trixie/arm64', 'arm64', 'raspbian'],
  ['fedora', '44', '', '', 'x86_64', 'dnf//x86_64'],
  ['fedora', '43', '', '', 'x86_64', 'dnf//x86_64'],
  ['fedora', '44', '', '', 'aarch64', 'dnf//aarch64'],
  ['dragonos-focalx', 'FocalX', 'jammy', 'jammy', 'x86_64', 'apt/jammy/amd64'],
  ['dragonos-focalx', 'FocalX', 'jammy', 'jammy', 'arm64', 'apt/jammy/arm64'],
  ['dragonos-noble', 'Noble', 'noble', 'noble', 'x86_64', 'apt/noble/amd64'],
  ['dragonos-noble', 'Noble', 'noble', 'noble', 'arm64', 'apt/noble/arm64'],
  ['dragonos-resolute', 'R1', 'noble', 'dragonos-r1', 'x86_64', 'apt/noble/amd64'],
  ['dragonos', 'R1', 'resolute', '', 'x86_64', 'apt/resolute/amd64'],
  ['dragonos-resolute', 'R1', '', 'resolute', 'arm64', 'apt/resolute/arm64'],
  ['dragonos-noble', '24.04', '', '', 'x86_64', 'apt/noble/amd64']
]) {
  const actual = detectPlatform(id, version, ubuntuCodename, versionCodename, machine, dpkgArch, variantId);
  assert.equal(actual.status, 0, `${id}/${version}: ${actual.stderr}`);
  assert.equal(actual.stdout, expected);
}
for (const fixture of [
  ['ubuntu', '20.04', 'focal', 'focal', 'x86_64'],
  ['ubuntu', '27.04', 'questing', 'questing', 'x86_64'],
  ['debian', '12', '', 'bookworm', 'x86_64'],
  ['debian', '13', '', 'bookworm', 'x86_64'],
  ['raspbian', '13', '', 'trixie', 'armv7l'],
  ['raspbian', '13', '', 'trixie', 'aarch64', 'armhf'],
  ['debian', '13', '', 'trixie', 'x86_64', 'amd64', 'raspbian'],
  ['raspbian', '12', '', 'trixie', 'aarch64'],
  ['raspbian', '13', '', 'bookworm', 'aarch64'],
  ['kali', '13', '', 'trixie', 'aarch64'],
  ['linuxmint', '22', 'noble', 'noble', 'x86_64'],
  ['dragonos', 'R1', 'focal', '', 'x86_64'],
  ['dragonos-resolute', 'R1', '', '', 'x86_64'],
  ['dragonos-resolute', 'R1', 'r1', '', 'x86_64'],
  ['dragonos', '26.04', 'noble', '', 'x86_64'],
  ['dragonos', 'R1', 'resolute', 'noble', 'x86_64'],
  ['ubuntu', '24.04', 'jammy', 'jammy', 'x86_64'],
  ['fedora', '44', '', '', 'riscv64'],
  ['fedora', '43', '', '', 'aarch64'],
  ['fedora', '42', '', '', 'x86_64']
]) {
  const actual = detectPlatform(...fixture);
  assert.notEqual(actual.status, 0, `unexpected supported fixture: ${fixture.join('/')}`);
  assert.equal(actual.stdout, '', `rejected fixture wrote stdout: ${fixture.join('/')}`);
  assert.match(actual.stderr, /install-release: .+/, `missing rejection: ${fixture.join('/')}`);
}

console.log('Native package acceptance passed: native distro checks, pinned runtime, preserved config, signed repositories and no automatic radar start.');
