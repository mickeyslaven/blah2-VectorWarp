"""Repository integrity tests; never install packages or publish a repository.

VECTORWARP_REPOSITORY_INTEGRATION=1 also builds tiny format fixtures and signs
them with a temporary test-only key. Run that mode in an isolated test runner.
"""
import argparse
from copy import deepcopy
import importlib.util
from html import unescape
import hashlib
import json
import os
from pathlib import Path
import platform
import re
import shutil
import subprocess
import sys
import tempfile
import textwrap
import unittest
from unittest.mock import patch


ROOT = Path(__file__).resolve().parents[2]
SPEC = importlib.util.spec_from_file_location("repository", ROOT / "script/build-package-repository.py")
repository = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(repository)


class HomepageTests(unittest.TestCase):
    def assert_download_links_are_current(self, text):
        # Desktop downloads follow the canonical matrix. The independently
        # published Pi preview has versioned links bound to its release receipt.
        allowed = set()
        receipt = ROOT / 'packaging/pi/release.json'
        if receipt.is_file():
            pi = repository.verified_pi_image_release(receipt)
            base = pi['image_url'].rsplit('/', 1)[0]
            allowed = {pi['image_url'], pi['imager_url'],
                       f"{base}/vectorwarp_{pi['version']}-1_debian12_arm64.deb"}
        links = set(re.findall(
            r'https://github\.com/mickeyslaven/blah2-VectorWarp/releases/download/[^\s)<>"\x60]+',
            text))
        self.assertFalse(links - allowed, f'Untracked release downloads: {sorted(links - allowed)}')

    def release_manifest(self, release_version="1.2.3"):
        entries = []
        for (format, distro, version), (_, architectures) in repository.ARTIFACT_PLAN["release_targets"](release_version).items():
            for arch in sorted(architectures):
                label = f"{distro}{version}"
                filename = (f"vectorwarp_{release_version}-1_{label}_{arch}.deb" if format == "deb" else
                            f"vectorwarp-{release_version}-1.fc{version}.{arch}.rpm")
                entries.append(dict(format=format, distro=distro, distro_version=version,
                                    arch=arch, filename=filename))
        return dict(version=release_version, source_commit="a" * 40,
                    signing_fingerprint="A" * 40, packages=entries)

    def test_package_managers_are_primary_and_manual_routes_are_collapsed(self):
        page = repository.repository_homepage(self.release_manifest())
        for capability in ('Coherent multi-channel processing', 'calibrated coherent beam bank',
                           'two-CPI power integration', 'bearing-consistent track association',
                           'GPU-resident pipeline', 'bounded tracking'):
            self.assertIn(capability, page)
        primary = page[page.index('<h3>1. Install for your OS</h3>'):page.index('<h3>2. Configure and start radar</h3>')]
        for label in ('APT · recommended', 'DNF · recommended', 'Homebrew · recommended'):
            self.assertIn(label, primary)
        self.assertNotIn('<details', primary)
        self.assertNotIn('Download DEB', primary)
        self.assertNotIn('Download RPM', primary)
        self.assertNotIn('Download signed PKG', primary)
        self.assertIn('brew trust mickeyslaven/vectorwarp', primary)
        self.assertIn("repository's pinned signing", primary)
        manual = page[page.index('<details id="package-downloads">'):page.index('<section class="panel" aria-labelledby="results">')]
        self.assertIn('SHA256SUMS.asc', manual)
        self.assertIn('checksum alone does not authenticate', manual)
        self.assertNotRegex(manual, r'(?i)raspberry pi|pi 4')
        self.assertEqual(len({link for link in re.findall(r'href="([^"]+)"', manual)
                              if link.endswith(('.deb', '.rpm'))}), 12)
        self.assertNotRegex(page, r'<details[^>]*\bopen(?:[ =>])')
        self.assertLess(page.index('id="install-macos"'), page.index('id="package-downloads"'))
        self.assertLess(page.index('id="features"'), page.index('id="install-pi"'))
        self.assertEqual(page.count('id="install-pi"'), 1)
        self.assertNotRegex(page[:page.index('id="install-pi"')], r'(?i)raspberry pi|pi 4')

    def test_install_guide_keeps_normal_routes_before_manual_and_source_options(self):
        guide = (ROOT / 'docs/INSTALL.md').read_text()
        primary, manual = guide.split('## Manual package installation', 1)
        for command in ('sudo apt install -y vectorwarp', 'sudo dnf install -y vectorwarp',
                        'brew trust mickeyslaven/vectorwarp', 'brew install vectorwarp'):
            self.assertIn(command, primary)
        for section in ('## Build from source', '## Remove VectorWarp',
                        '## Other installation guides'):
            self.assertIn(section, manual)
            self.assertNotIn(section, primary)
        self.assertIn('brew upgrade vectorwarp', primary)
        self.assertNotIn('brew upgrade vectorwarp vectorwarp-heimdall', guide)
        self.assertIn('[Raspberry Pi 4](PI4_GUIDE.md)', manual)

    def test_downloads_use_exact_release_assets_and_all_os_rows(self):
        manifest = self.release_manifest()
        page = repository.repository_homepage(manifest)
        links = re.findall(r'href="([^"]+)"', page)
        package_links = {link for link in links if link.endswith((".deb", ".rpm"))}
        base = "https://github.com/mickeyslaven/blah2-VectorWarp/releases/download/v1.2.3"
        self.assertEqual(package_links, {f"{base}/{entry['filename']}" for entry in manifest['packages']})
        self.assertEqual(len(package_links), 12)
        for label in ('Ubuntu 22.04', 'Ubuntu 24.04', 'Ubuntu 26.04', 'Debian 12', 'Debian 13', 'Fedora 43', 'Fedora 44',
                      'DragonOS · Ubuntu 22.04 base', 'DragonOS · Ubuntu 24.04 base',
                      'DragonOS · Ubuntu 26.04 base', 'Limited platform: Raspberry Pi 4B',
                      'amd64 / x86_64', 'arm64 / aarch64'):
            self.assertIn(label, page)
        primary_table = page[page.index('<details id="package-downloads">'):page.index('<section class="panel" aria-labelledby="results">')]
        self.assertNotIn('Raspberry Pi', primary_table)
        pi_section = page[page.index('<section id="install-pi"'):page.index('</main>')]
        self.assertIn('debian12_arm64.deb', pi_section)
        self.assertNotIn('debian12_amd64.deb', pi_section)
        # Historical v0.1.49 and v0.1.50 preserve their 10-package matrix excluding Debian 12 and Fedora 43.
        for retired_ver in ("0.1.49", "0.1.50"):
            hist_page = repository.repository_homepage(self.release_manifest(retired_ver))
            hist_table = hist_page[hist_page.index('<details id="package-downloads">'):hist_page.index('<section class="panel" aria-labelledby="results">')]
            self.assertNotIn('Debian 12', hist_table)
            self.assertNotIn('Fedora 43', hist_table)
        self.assertLess(page.index('id="install"'), page.index('id="results"'))

    def test_download_preview_and_partial_manifests_never_invent_assets(self):
        preview = repository.repository_homepage()
        self.assertIn('downloads are not available in this preview', preview)
        self.assertNotIn('/releases/download/', preview)
        self.assertNotIn('.img.xz', preview)
        manifest = self.release_manifest()
        manifest['packages'] = [entry for entry in manifest['packages'] if
                                (entry['distro'], entry['arch']) == ('fedora', 'aarch64')]
        page = repository.repository_homepage(manifest)
        self.assertNotIn('Download DEB', page)
        self.assertNotIn('Raspberry Pi OS · 64-bit Bookworm', page)
        self.assertEqual(page.count('Download RPM'), 1)

    def test_macos_download_requires_verified_release_entry(self):
        manifest = self.release_manifest()
        self.assertNotIn('Download signed PKG', repository.repository_homepage(manifest))
        manifest['macos_package'] = {'filename': 'vectorwarp-1.2.3-macos-universal.pkg',
                                     'sha256': 'a' * 64,
                                     'source_archive': {'filename': 'vectorwarp-1.2.3-macos-corresponding-source.tar.gz',
                                                        'sha256': 'b' * 64}}
        page = repository.repository_homepage(manifest)
        self.assertIn('macOS 26+ · universal', page)
        self.assertIn('releases/download/v1.2.3/vectorwarp-1.2.3-macos-universal.pkg', page)
        self.assertIn('/Applications/VectorWarp.app/Contents/MacOS/VectorWarp', page)
        self.assertIn('pkgutil --check-signature vectorwarp-1.2.3-macos-universal.pkg', page)
        self.assertIn('releases/download/v1.2.3/vectorwarp-1.2.3-macos-corresponding-source.tar.gz', page)
        manifest['macos_package']['filename'] = 'vectorwarp-1.2.2-macos-universal.pkg'
        with self.assertRaisesRegex(ValueError, 'Mac package filename'):
            repository.repository_homepage(manifest)

    def test_pi_preview_can_accompany_an_older_desktop_release(self):
        manifest = self.release_manifest()
        manifest["version"] = "0.1.9"
        for entry in manifest["packages"]:
            entry["filename"] = entry["filename"].replace("1.2.3", "0.1.9")
        manifest["packages"] = [entry for entry in manifest["packages"]
                                if entry["distro_version"] != "12"]
        manifest["pi_image"] = {"version": "0.1.10", "status": "preview",
                                "tag": "v0.1.10-pi4-preview", "source_revision": "a" * 40,
                                "image": {"filename": "vectorwarp-pi4-0.1.10-arm64.img.xz",
                                          "sha256": "b" * 64, "bytes": 1,
                                          "raw_sha256": "c" * 64, "raw_bytes": 2},
                                "imager": {"filename": "vectorwarp-pi4-0.1.10.rpi-imager-manifest",
                                           "sha256": "d" * 64, "bytes": 3},
                                "image_url": "https://github.com/mickeyslaven/blah2-VectorWarp/releases/download/v0.1.10-pi4-preview/vectorwarp-pi4-0.1.10-arm64.img.xz",
                                "imager_url": "https://github.com/mickeyslaven/blah2-VectorWarp/releases/download/v0.1.10-pi4-preview/vectorwarp-pi4-0.1.10.rpi-imager-manifest"}
        page = repository.repository_homepage(manifest)
        self.assertIn("VectorWarp 0.1.9 · verified packages", page)
        self.assertIn("Preview image 0.1.10", page)
        self.assertIn(manifest["pi_image"]["image_url"], page)
        self.assertIn(manifest["pi_image"]["imager_url"], page)

    def test_macos_release_receipt_binds_version_commit_and_package_hash(self):
        with tempfile.TemporaryDirectory() as temporary:
            folder = Path(temporary)
            package = folder / 'vectorwarp-1.2.3-macos-universal.pkg'
            package.write_bytes(b'fixture package')
            source = folder / 'vectorwarp-1.2.3-macos-corresponding-source.tar.gz'
            source.write_bytes(b'fixture source')
            receipt = folder / 'macos-release.json'
            entry = {'schema': 1, 'version': '1.2.3', 'publication_commit': 'a' * 40,
                     'filename': package.name, 'sha256': repository.sha256(package),
                     'size': package.stat().st_size, 'apple_team_id': 'DJGHPX8T7R',
                     'notary_status': 'Accepted', 'gatekeeper': 'Notarized Developer ID',
                     'runtime_source_id': 'b' * 40,
                     'source_archive': {'filename': source.name, 'sha256': repository.sha256(source),
                                        'size': source.stat().st_size},
                     'notary_submission_id': '63123801-5d8c-4f6a-be1a-2629ec61382d'}
            receipt.write_text(json.dumps(entry))
            self.assertEqual(repository.verify_macos_release(receipt, folder, '1.2.3', 'a' * 40), entry)
            for change in ({'version': '1.2.4'}, {'publication_commit': 'c' * 40},
                           {'notary_status': 'Rejected'}, {'sha256': '0' * 64}):
                receipt.write_text(json.dumps({**entry, **change}))
                with self.subTest(change=change), self.assertRaises(ValueError):
                    repository.verify_macos_release(receipt, folder, '1.2.3', 'a' * 40)

    def test_downloads_reject_unsafe_or_duplicate_identities(self):
        for invalid in ('latest', '../main', '1.2.3?bad', '<script>'):
            manifest = self.release_manifest()
            manifest['version'] = invalid
            with self.subTest(version=invalid), self.assertRaises(ValueError):
                repository.repository_homepage(manifest)
        for invalid in ('../../package.deb', '" onclick="bad', None):
            manifest = self.release_manifest()
            manifest['packages'][0]['filename'] = invalid
            with self.subTest(filename=invalid), self.assertRaises(ValueError):
                repository.repository_homepage(manifest)
        manifest = self.release_manifest()
        manifest['packages'].append(manifest['packages'][0])
        with self.assertRaises(ValueError):
            repository.repository_homepage(manifest)

    def test_install_and_verification_commands_are_explicit_and_valid_shell(self):
        page = repository.repository_homepage(self.release_manifest())
        for text in ('sudo apt install -y curl gnupg', 'sudo dnf install -y curl gnupg2',
                     'sudo bash vectorwarp-install.sh --repo-only',
                     'sudo apt install -y vectorwarp', 'sudo dnf install -y vectorwarp',
                     'sudo dnf upgrade --refresh vectorwarp',
                     'sudo apt install ./matching.deb', 'sudo dnf install ./matching.rpm',
                     '<code>vectorwarp</code>', '<code>vectorwarp start</code>',
                     '<code>vectorwarp stop</code>', '<code>vectorwarp status</code>',
                     'Successful upgrades restart previously running VectorWarp services',
                     'intentionally stopped radar stopped',
                     'FocalX R37.1 is Ubuntu 22.04 (Jammy) amd64,\nnot Ubuntu 26.04',
                     'installs prerequisites', 'installer source',
                     'On a fresh install, radar processing stays stopped',
                     'SHA256SUMS.asc', 'vectorwarp-archive-key.asc', 'A' * 40,
                     'checksum alone does not authenticate', 'gpgv --keyring',
                     'sha256sum --check --strict --ignore-missing'):
            self.assertIn(text, page)
        self.assertNotIn('--only-upgrade', page)
        self.assertNotIn('less vectorwarp-install.sh', page)
        install_commands = []
        for code in re.findall(r'<pre><code>(.*?)</code></pre>', page, re.DOTALL):
            if 'curl --fail' in code:
                command = unescape(code)
                self.assertNotIn('\n', command)
                self.assertTrue(command.endswith('&& vectorwarp'))
                install_commands.append(command)
            if 'sudo apt' in code:
                self.assertNotIn('sudo dnf', code, 'Do not mix OS commands in one copyable block')
            result = subprocess.run(['bash', '-n'], input=unescape(code), text=True,
                                    capture_output=True, timeout=5)
            self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(len(install_commands), 2)
        for guide in ('README.md', 'docs/INSTALL.md'):
            text = (ROOT / guide).read_text()
            for fragment in ('sudo bash vectorwarp-install.sh --repo-only',
                             'sudo apt install -y vectorwarp',
                             'sudo dnf install -y vectorwarp', 'vectorwarp'):
                self.assertIn(fragment, text, f'{guide} must retain the install steps')
        for heading in ('1. Install for your OS', '2. Configure and start radar',
                        '3. Start, stop and check services', '4. Update'):
            self.assertIn(f'<h3>{heading}</h3>', page)

    def test_install_guidance_tracks_verified_release_version(self):
        manifest = self.release_manifest()
        manifest['version'] = '0.1.6'
        old_page = repository.repository_homepage(manifest)
        self.assertIn('VectorWarp 0.1.6 · verified packages', old_page)
        self.assertIn('A package update does not restart a running API or receiver helper', old_page)
        self.assertIn('sudo systemctl enable --now vectorwarp-api.service', old_page)
        self.assertIn('sudo systemctl restart vectorwarp-receiver.service', old_page)
        self.assertNotIn('<code>vectorwarp start</code>', old_page)
        self.assertNotIn('<code>vectorwarp help</code>', old_page)
        self.assertNotIn('Successful upgrades restart previously running VectorWarp services', old_page)

        manifest['version'] = '0.1.7'
        new_page = repository.repository_homepage(manifest)
        self.assertIn('VectorWarp 0.1.7 · verified packages', new_page)
        self.assertIn('<code>vectorwarp start</code>', new_page)
        self.assertIn('<code>vectorwarp restart</code>', new_page)
        self.assertIn('<code>vectorwarp help</code>', new_page)
        self.assertIn('Stop includes the web interface', new_page)
        self.assertIn('Successful upgrades restart previously running VectorWarp services', new_page)
        self.assertNotIn('A package update does not restart a running API', new_page)
        self.assertNotIn('sudo systemctl restart vectorwarp-receiver.service', new_page)
        self.assertNotIn('--only-upgrade', old_page)
        self.assertNotIn('--only-upgrade', new_page)

    def test_retired_benchmark_essays_stay_out_of_public_docs(self):
        retired = ('GPU_BENCHMARK_20260911.md', 'PI4_PERFORMANCE_20260911.md')
        for filename in retired:
            self.assertFalse((ROOT / 'docs' / filename).exists())
        for name in ('README.md', 'docs/INSTALL.md', 'docs/SETUP.md', 'packaging/README.md'):
            text = (ROOT / name).read_text()
            for filename in retired:
                self.assertNotIn(filename, text)

    def test_benchmark_tree_contains_summaries_not_raw_run_payloads(self):
        benchmark_root = ROOT / 'docs/benchmarks'
        forbidden_suffixes = ('.log', '.jsonl', '.frames.csv', '.command.json',
                              '.geometry.json', '.profile.json', '.summary.json')
        forbidden_names = {'array-per-cpi.csv', 'live-per-cpi.csv',
                           'paced-per-cpi.csv', 'per-cpi.csv'}
        raw = [path.relative_to(ROOT) for path in benchmark_root.rglob('*')
               if path.is_file() and
               (path.name.endswith(forbidden_suffixes) or path.name in forbidden_names)]
        self.assertEqual(raw, [], f'raw benchmark payloads belong in CI/release artifacts: {raw[:8]}')

    def test_homepage_results_section_leads_with_latest_benchmark_report(self):
        bench_root = ROOT / 'docs/benchmarks'
        campaigns = sorted(
            ((match.group(1), entry.name)
             for entry in bench_root.iterdir()
             if entry.is_dir()
             and (match := re.match(r'^(\d{8})-[A-Za-z0-9._-]+$', entry.name))
             and (entry / 'REPORT.md').is_file()),
        )
        self.assertTrue(campaigns, 'Expected at least one docs/benchmarks/<YYYYMMDD>-*/REPORT.md')
        latest_date, latest_name = campaigns[-1]
        months = ('', 'January', 'February', 'March', 'April', 'May', 'June',
                  'July', 'August', 'September', 'October', 'November', 'December')
        month_year = f'{months[int(latest_date[4:6])]} {latest_date[:4]}'

        page = repository.repository_homepage()
        results = re.search(r'(?s)<section\b[^>]*aria-labelledby="results"[^>]*>(.*?)</section>', page)
        self.assertIsNotNone(results, 'Homepage must render the #results benchmark section')
        body = results.group(1)
        report_url = (
            'https://github.com/mickeyslaven/blah2-VectorWarp/blob/main/'
            f'docs/benchmarks/{latest_name}/REPORT.md'
        )
        self.assertIn(report_url, body)
        lead_table = re.search(r'(?s)<table>\s*<caption>(.*?)</caption>(.*?)</table>', body)
        self.assertIsNotNone(lead_table, '#results must render a lead benchmark table')
        self.assertIn(month_year, lead_table.group(1))
        self.assertLess(body.index(report_url), lead_table.start())

    def test_page_has_accessible_layout_and_current_repository(self):
        page = repository.repository_homepage()
        for required in ('lang="en"', 'name="viewport"', '<caption>',
                         'scope="col"', 'scope="row"', 'overflow-x:auto',
                         'tabindex="0"', 'href="#install"',
                         'blah2-VectorWarp/blob/main/docs/INSTALL.md#build-from-source',
                         'experimental PlutoSDR support via GNU Radio',
                         'https://github.com/30hours/blah2'):
            self.assertIn(required, page)

    def test_quickstart_links_and_release_status(self):
        readme = ' '.join((ROOT / 'README.md').read_text().split())
        self.assertIn('sudo bash vectorwarp-install.sh --repo-only', readme)
        self.assertIn('https://mickeyslaven.github.io/blah2-VectorWarp/#install', readme)
        self.assert_download_links_are_current(readme)
        for claim in ('open-source passive-radar application',
                      'five-channel KrakenSDR Suite V2 (2–5 channels)',
                      'Dragon Labs CR-8 (8 channels) — experimental support. '
                      'Please contact the VectorWarp developers if you encounter any issues.',
                      'Experimental PlutoSDR support is also available via GNU Radio and [Network IQ](docs/NETWORK_IQ.md).',
                      'experimental PlutoSDR support via GNU Radio',
                      'Fused local and online ADS-B and MLAT feeds',
                      'Portable recording bundles', 'Hardware-independent replay',
                      'docs/media/vectorwarp-bistatic-range-doppler.gif',
                      'docs/media/vectorwarp-3d-live-airspace.gif'):
            self.assertIn(claim, readme)
        self.assertNotIn('Coherent 2–8 channel array support', readme)
        self.assertNotIn('GPU_BENCHMARK_20260911.md', readme)
        self.assertTrue((ROOT / 'html/favicon/vectorwarp-vw.svg').is_file())
        for name in ('README.md', 'docs/INSTALL.md', 'docs/SETUP.md', 'packaging/README.md'):
            document = ROOT / name
            for target in re.findall(r'\]\(([^)]+)\)', document.read_text()):
                if '://' in target or target.startswith('mailto:'):
                    continue
                relative, _, anchor = target.partition('#')
                destination = document.parent / relative if relative else document
                with self.subTest(document=name, target=target):
                    self.assertTrue(destination.is_file(), f'missing link: {target}')
                    if anchor:
                        headings = re.findall(r'^#+\s+(.+)$', destination.read_text(), re.MULTILINE)
                        anchors = {re.sub(r'[^\w\- ]', '', heading.lower()).replace(' ', '-')
                                   for heading in headings}
                        self.assertIn(anchor, anchors)

    def test_readme_install_routes_cover_mac_and_live_linux_packages(self):
        readme = (ROOT / 'README.md').read_text()
        self.assertIn('[installation guide](docs/INSTALL.md)', readme)
        guide = (ROOT / 'docs/INSTALL.md').read_text()
        self.assertIn('(https://mickeyslaven.github.io/blah2-VectorWarp/#install)', guide)
        self.assertIn('brew upgrade vectorwarp', guide)
        self.assertIn('## Build from source', guide)
        page = repository.repository_homepage(self.release_manifest())
        for command in ('sudo bash vectorwarp-install.sh --repo-only',
                        'vectorwarp start', 'vectorwarp stop', 'vectorwarp status'):
            self.assertIn(command, guide)
            self.assertIn(command, page)
        self.assertIn('experimental PlutoSDR support via GNU Radio', page)

    def test_install_docs_use_canonical_page_and_published_pi_receipt(self):
        for document in ('README.md', 'docs/INSTALL.md'):
            text = (ROOT / document).read_text()
            self.assertIn('https://mickeyslaven.github.io/blah2-VectorWarp/#install', text)
            self.assert_download_links_are_current(text)

    def test_future_release_homepage_has_only_its_own_asset_urls(self):
        manifest = self.release_manifest()
        manifest['version'] = '2.4.6'
        for entry in manifest['packages']:
            entry['filename'] = entry['filename'].replace('1.2.3', '2.4.6')
        page = repository.repository_homepage(manifest)
        base = 'https://github.com/mickeyslaven/blah2-VectorWarp/releases/download/v2.4.6'
        self.assertEqual({link for link in re.findall(r'href="([^"]+)"', page)
                          if link.endswith(('.deb', '.rpm'))},
                         {f"{base}/{entry['filename']}" for entry in manifest['packages']})
        self.assertNotIn('/v1.2.3/', page)
        self.assertNotIn('/v0.1.0/', page)
        for command in ('sudo bash vectorwarp-install.sh --repo-only',
                        'vectorwarp start', 'vectorwarp stop', 'vectorwarp status'):
            self.assertIn(command, page)

    def _release_selection_script(self):
        workflow = (ROOT / '.github/workflows/publish-package-repository.yml').read_text()
        match = re.search(r'(?ms)^      - id: release\n.*?^        run: \|\n'
                          r'((?:^          [^\n]*\n)+)', workflow)
        self.assertIsNotNone(match, 'workflow must retain the bounded release-selection step')
        return textwrap.dedent(match.group(1))

    def _select_release_tag(self, event, releases, event_tag='', input_tag='', ref='refs/heads/main',
                            release_sha='a' * 40, repository='mickeyslaven/blah2-VectorWarp'):
        with tempfile.TemporaryDirectory(prefix='vectorwarp-release-selection-') as temporary:
            temporary = Path(temporary)
            fixture = temporary / 'releases.json'
            fixture.write_text(json.dumps(releases))
            fake_gh = temporary / 'gh'
            fake_gh.write_text('#!/bin/sh\n[ "$1" = release ] && [ "$2" = list ] || exit 64\n'
                               'cat -- "$FAKE_RELEASES"\n')
            fake_gh.chmod(0o755)
            output = temporary / 'github-output'
            environment = {**os.environ, 'PATH': f'{temporary}:{os.environ["PATH"]}',
                           'GITHUB_EVENT_NAME': event, 'EVENT_TAG': event_tag,
                           'INPUT_TAG': input_tag, 'GITHUB_OUTPUT': str(output),
                           'INPUT_RELEASE_SHA': release_sha, 'GITHUB_REPOSITORY': repository,
                           'FAKE_RELEASES': str(fixture), 'GITHUB_REF': ref}
            result = subprocess.run(['bash', '-c', self._release_selection_script()], env=environment,
                                    text=True, capture_output=True, timeout=5)
            return result, output.read_text() if output.exists() else ''

    def test_repository_refresh_workflow_selects_only_latest_stable_release(self):
        workflow = (ROOT / '.github/workflows/publish-package-repository.yml').read_text()
        self.assertNotRegex(workflow, r'(?m)^  push:\n')
        self.assertNotRegex(workflow, r'(?m)^  release:\n')
        self.assertNotRegex(workflow, r'(?m)^  schedule:\n')
        self.assertIn("if: github.event_name == 'workflow_dispatch' && inputs.publish", workflow)
        self.assertNotIn('pull_request:', workflow)
        self.assertNotIn('pull_request_target:', workflow)
        self.assertIn('environment: release-signing', workflow)
        self.assertRegex(workflow, r'uses: actions/checkout@[^\n]+\n        with:\n          ref: \$\{\{ github.sha \}\}')
        self.assertIn('[[ $tag_commit == "$EXPECTED_RELEASE_SHA" ]]', workflow)
        self.assertIn('case "$GITHUB_EVENT_NAME" in', workflow)
        self.assertNotIn('push)', workflow)

        releases = [
            {'tagName': 'v2.4.5', 'isDraft': False, 'isPrerelease': False},
            {'tagName': 'v2.4.6', 'isDraft': False, 'isPrerelease': False},
            {'tagName': 'v2.5.0-rc.1', 'isDraft': False, 'isPrerelease': True},
            {'tagName': 'v9.9.9', 'isDraft': False, 'isPrerelease': True},
            {'tagName': 'v2.4.7', 'isDraft': True, 'isPrerelease': False},
        ]
        for event, event_tag, input_tag in (('workflow_dispatch', '', 'v2.4.6'),):
            with self.subTest(event=event):
                result, output = self._select_release_tag(event, releases, event_tag, input_tag)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(output, 'tag=v2.4.6\n')
        for event, event_tag, input_tag, fixture in (
                ('release', 'v2.4.6', '', releases),
                ('schedule', '', '', releases),
                ('release', 'v2.4.5', '', releases),
                ('release', 'v2.4.7', '', releases),
                ('workflow_dispatch', '', 'v2.4.5', releases),
                ('push', '', '', releases),
                ('pull_request', '', '', releases),
                ('schedule', '', '', [])):
            with self.subTest(event=event, tag=event_tag or input_tag):
                result, _ = self._select_release_tag(event, fixture, event_tag, input_tag)
                self.assertNotEqual(result.returncode, 0)
        for overrides in ({'release_sha': ''}, {'release_sha': 'main'},
                          {'release_sha': 'a' * 39}, {'ref': 'refs/heads/review'},
                          {'repository': 'untrusted/fork'}):
            with self.subTest(overrides=overrides):
                result, _ = self._select_release_tag('workflow_dispatch', releases,
                                                     input_tag='v2.4.6', **overrides)
                self.assertNotEqual(result.returncode, 0)


class PublicationAuthorizationTests(unittest.TestCase):
    """Run the actual pre-signing and deployment guards without remote writes."""

    def test_every_privileged_pages_job_requires_explicit_dispatch(self):
        workflow = (ROOT / '.github/workflows/publish-package-repository.yml').read_text()
        triggers = workflow.split('permissions:', 1)[0]
        self.assertNotRegex(triggers, r'(?m)^  (push|release|schedule|workflow_run|pull_request_target):')
        self.assertRegex(triggers, r'(?s)      publish:\n.*?type: boolean\n        default: false')
        for name in ('rebuild-repository', 'publish-pages'):
            job = re.search(r'(?ms)^  ' + name + r':\n(.*?)(?=^  [a-z][a-z-]*:|\Z)', workflow)
            self.assertIsNotNone(job)
            self.assertIn("if: github.event_name == 'workflow_dispatch' && inputs.publish", job.group(1))
            self.assertIn('environment:', job.group(1))
        candidate = (ROOT / '.github/workflows/pi-image.yml').read_text()
        for token in ('secrets.', 'contents: write', 'gh release create', 'gh release upload', 'deploy-pages@'):
            self.assertNotIn(token, candidate)

    def shell_step(self, name):
        workflow = (ROOT / '.github/workflows/publish-package-repository.yml').read_text()
        match = re.search(r'(?ms)^      - name: ' + re.escape(name) + r'\n'
                          r'.*?^        run: \|\n((?:^          [^\n]*\n)+)', workflow)
        self.assertIsNotNone(match)
        return textwrap.dedent(match.group(1))

    def test_pages_requires_signed_soak_receipt_for_exact_source_version_and_packages(self):
        workflow = (ROOT / '.github/workflows/publish-package-repository.yml').read_text()
        self.assertIn('--pattern release-soak-provenance.json', workflow)
        receipt = dict(schema=1, source_commit='a' * 40, version='1.2.3', packages={
            'vectorwarp_1.2.3.deb': {'signedPackageSha256': 'b' * 64},
            'vectorwarp-1.2.3.rpm': {'signedPackageSha256': 'c' * 64}})
        cases = [({}, 'signed', True), ({'source_commit': 'd' * 40}, 'signed', False),
                 ({'version': '1.2.4'}, 'signed', False), ({'schema': 0}, 'signed', False),
                 ({'packages': {}}, 'signed', False),
                 ({'packages': {'vectorwarp_1.2.3.deb': {'signedPackageSha256': 'f' * 64}}}, 'signed', False),
                 ({}, 'missing', False), ({}, 'uncovered', False), ({}, 'duplicate', False),
                 ({}, 'tampered', False)]
        with tempfile.TemporaryDirectory(prefix='vectorwarp-pages-soak-') as temporary:
            temporary = Path(temporary)
            packages = temporary / 'packages'
            packages.mkdir()
            manifest = dict(source_commit='a' * 40, version='1.2.3', packages=[
                {'filename': name, 'sha256': entry['signedPackageSha256']}
                for name, entry in receipt['packages'].items()])
            (packages / 'package-manifest.json').write_text(json.dumps(manifest))
            environment = {**os.environ, 'RELEASE_COMMIT': 'a' * 40, 'RELEASE_VERSION': '1.2.3'}
            for changes, mode, accepted in cases:
                with self.subTest(changes=changes, mode=mode):
                    path = packages / 'release-soak-provenance.json'
                    path.write_text(json.dumps({**receipt, **changes}))
                    line = f'{hashlib.sha256(path.read_bytes()).hexdigest()}  {path.name}\n'
                    if mode == 'missing':
                        path.unlink()
                    if mode == 'tampered':
                        path.write_text(path.read_text() + '\n')
                    (packages / 'SHA256SUMS').write_text('' if mode == 'uncovered' else
                                                       line * (2 if mode == 'duplicate' else 1))
                    result = subprocess.run(['bash', '-c', self.shell_step(
                        'Verify signed soak provenance matches every released package')],
                        cwd=temporary, env=environment, text=True, capture_output=True, timeout=5)
                    self.assertEqual(result.returncode == 0, accepted, result.stderr)

    def test_signing_guard_requires_exact_trusted_main_and_opt_in(self):
        with tempfile.TemporaryDirectory(prefix='vectorwarp-publication-guard-') as temporary:
            temporary = Path(temporary)
            fake_git = temporary / 'git'
            fake_git.write_text('#!/bin/bash\nset -eu\n'
                                'case "$1" in\n'
                                'rev-parse) printf "%s\\n" "$CHECKOUT_SHA" ;;\n'
                                'ls-remote) printf "%s\\trefs/heads/main\\n" "$MAIN_SHA" ;;\n'
                                '*) exit 64 ;;\nesac\n')
            fake_git.chmod(0o755)
            environment = {**os.environ, 'PATH': f'{temporary}:{os.environ["PATH"]}',
                           'GITHUB_EVENT_NAME': 'workflow_dispatch', 'PUBLISH': 'true',
                           'GITHUB_REPOSITORY': 'mickeyslaven/blah2-VectorWarp',
                           'GITHUB_REF': 'refs/heads/main', 'GITHUB_SHA': 'a' * 40,
                           'CHECKOUT_SHA': 'a' * 40, 'MAIN_SHA': 'a' * 40}
            script = self.shell_step('Verify publication opt-in and trusted workflow revision')
            cases = [{}, {'PUBLISH': 'false'}, {'PUBLISH': ''}, {'PUBLISH': '1'},
                     {'GITHUB_REPOSITORY': 'untrusted/fork'}, {'GITHUB_REF': 'refs/tags/v1.2.3'},
                     {'CHECKOUT_SHA': 'b' * 40}, {'MAIN_SHA': 'b' * 40}]
            cases += [{'GITHUB_EVENT_NAME': event}
                      for event in ('push', 'release', 'schedule', 'workflow_run', 'pull_request')]
            for changes in cases:
                with self.subTest(changes=changes):
                    result = subprocess.run(['bash', '-c', script], env={**environment, **changes},
                                            text=True, capture_output=True, timeout=5)
                    self.assertEqual(result.returncode == 0, not changes, result.stderr)

    def test_deployment_rejects_receipt_from_another_source_or_run(self):
        with tempfile.TemporaryDirectory(prefix='vectorwarp-publication-receipt-') as temporary:
            temporary = Path(temporary)
            repository = temporary / 'repository'
            repository.mkdir()
            (repository / 'install.sh').write_text('fixture')
            (repository / 'repository-manifest.json').write_text('{}')
            receipt = dict(authorization='workflow_dispatch:publish=true', workflow_sha='a' * 40,
                           release_sha='b' * 40, release_tag='v1.2.3', run_id='123', run_attempt='1')
            fake_git = temporary / 'git'
            fake_git.write_text('#!/bin/sh\n[ "$1" = ls-remote ] || exit 64\n'
                                'printf "%s\\n" "$TAG_REFS"\n')
            fake_git.chmod(0o755)
            environment = {**os.environ, 'PATH': f'{temporary}:{os.environ["PATH"]}',
                           'GITHUB_SHA': 'a' * 40, 'EXPECTED_RELEASE_SHA': 'b' * 40,
                           'TAG': 'v1.2.3', 'GITHUB_RUN_ID': '123', 'GITHUB_RUN_ATTEMPT': '1'}
            direct = 'b' * 40 + '\trefs/tags/v1.2.3'
            annotated = 'c' * 40 + '\trefs/tags/v1.2.3\n' + 'b' * 40 + '\trefs/tags/v1.2.3^{}'
            cases = [({}, direct, True), ({}, annotated, True), ({}, '', False),
                     ({}, 'c' * 40 + '\trefs/tags/v1.2.3', False)]
            cases += [({key: 'different'}, direct, False) for key in receipt]
            for changes, tag_refs, accepted in cases:
                with self.subTest(changes=changes, tag_refs=tag_refs):
                    (repository / 'publication-authorization.json').write_text(json.dumps({**receipt, **changes}))
                    result = subprocess.run(['bash', '-c', self.shell_step('Validate deployment input')],
                                            cwd=temporary, env={**environment, 'TAG_REFS': tag_refs}, text=True,
                                            capture_output=True, timeout=5)
                    self.assertEqual(result.returncode == 0, accepted, result.stderr)


class PublicDeploymentTests(unittest.TestCase):
    """Execute the actual post-deploy shell with offline HTTP fixtures."""

    def run_check(self, mode='current', manifest=None, page_url=None):
        workflow = (ROOT / '.github/workflows/publish-package-repository.yml').read_text()
        match = re.search(r'(?ms)^      - name: Check public installation page and downloads\n'
                          r'.*?^        run: \|\n((?:^          [^\n]*\n)+)', workflow)
        self.assertIsNotNone(match)
        manifest = manifest if manifest is not None else HomepageTests().release_manifest()
        with tempfile.TemporaryDirectory(prefix='vectorwarp-public-check-') as directory:
            directory = Path(directory)
            staged = directory / 'repository'
            (staged / 'keys').mkdir(parents=True)
            for name in ('index.html', 'install.sh', 'keys/vectorwarp.asc'):
                (staged / name).write_text(f'fixture {name}\n')
            (staged / 'repository-manifest.json').write_text(json.dumps(manifest))
            fake_curl = directory / 'curl'
            fake_curl.write_text(f'#!{sys.executable}\n' + textwrap.dedent('''\
                import os, sys
                from pathlib import Path
                from urllib.parse import urlsplit
                args = sys.argv[1:]
                url = next(value for value in args if value.startswith('https://'))
                with open('requests.log', 'a') as log:
                    log.write(url + '\\n')
                mode = os.environ['FIXTURE_MODE']
                if '--head' in args:
                    sys.exit(22 if mode == 'missing-package' else 0)
                if mode == 'unavailable':
                    sys.exit(22)
                name = urlsplit(url).path.split('/blah2-VectorWarp/', 1)[1]
                state = Path('retry-state')
                stale = mode == 'stale' or (mode == 'retry' and not state.exists())
                state.touch()
                content = b'stale' if stale else (Path('repository') / name).read_bytes()
                Path(args[args.index('--output') + 1]).write_bytes(content)
                '''))
            fake_curl.chmod(0o755)
            fake_sleep = directory / 'sleep'
            fake_sleep.write_text('#!/bin/sh\nexit 0\n')
            fake_sleep.chmod(0o755)
            env = {**os.environ, 'PATH': f'{directory}:{os.environ["PATH"]}',
                   'RUNNER_TEMP': str(directory), 'FIXTURE_MODE': mode, 'GITHUB_RUN_ID': '123',
                   'PAGE_URL': page_url or 'https://mickeyslaven.github.io/blah2-VectorWarp/'}
            result = subprocess.run(['bash', '-c', textwrap.dedent(match.group(1))],
                                    cwd=directory, env=env, text=True, capture_output=True, timeout=10)
            log = directory / 'requests.log'
            return result, log.read_text().splitlines() if log.exists() else []

    def test_current_and_eventually_current_files_check_every_package(self):
        manifest = HomepageTests().release_manifest()
        expected = {f'https://github.com/mickeyslaven/blah2-VectorWarp/releases/download/v1.2.3/{p["filename"]}'
                    for p in manifest['packages']}
        for mode, count in (('current', 16), ('retry', 17)):
            with self.subTest(mode=mode):
                result, requests = self.run_check(mode)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(len(requests), count)
                self.assertEqual({url for url in requests if '/releases/download/' in url}, expected)

    def test_legacy_release_pages_require_the_pre_bookworm_matrix(self):
        manifest = HomepageTests().release_manifest()
        manifest["version"] = "0.1.9"
        manifest["packages"] = [entry for entry in manifest["packages"]
                                if entry["distro_version"] not in ("12", "43")]
        for entry in manifest["packages"]:
            entry["filename"] = entry["filename"].replace("1.2.3", "0.1.9")
        result, requests = self.run_check(manifest=manifest)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(len(requests), 14)
        self.assertEqual(sum('/releases/download/v0.1.9/' in url for url in requests), 10)

    def test_stale_unavailable_or_missing_downloads_fail(self):
        for mode in ('stale', 'unavailable', 'missing-package'):
            with self.subTest(mode=mode):
                result, requests = self.run_check(mode)
                self.assertNotEqual(result.returncode, 0)
                self.assertLessEqual(len(requests), 6)
        result, requests = self.run_check(page_url='https://untrusted.example/')
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual(requests, [])

    def test_invalid_package_lists_and_versions_fail_before_download_checks(self):
        valid = HomepageTests().release_manifest()
        invalid_manifests = []
        for packages in ([], None, 'not an array', valid['packages'][:-1],
                         [valid['packages'][0]] * 10):
            invalid_manifests.append({**valid, 'packages': packages})
        for filename in ('../secret.deb', 'bad\\nfile.rpm', '', None, 123):
            fixture = deepcopy(valid)
            fixture['packages'][0]['filename'] = filename
            invalid_manifests.append(fixture)
        for version in ('latest', None, '../v1.2.3'):
            invalid_manifests.append({**valid, 'version': version})
        for manifest in invalid_manifests:
            with self.subTest(manifest=manifest):
                result, requests = self.run_check(manifest=manifest)
                self.assertNotEqual(result.returncode, 0)
                self.assertFalse(any('/releases/download/' in url for url in requests))


class ManifestTests(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory(prefix="vectorwarp-manifest-test-")
        self.addCleanup(self.temporary.cleanup)
        self.root = Path(self.temporary.name)
        self.package = self.root / "vectorwarp_1.2.3-1_ubuntu24.04_amd64.deb"
        self.package.write_bytes(b"manifest validation fixture, not a DEB")
        self.entry = dict(name="vectorwarp", version="1.2.3", release="1", format="deb",
                          distro="ubuntu", distro_version="24.04", codename="noble", arch="amd64",
                          filename=self.package.name, size=self.package.stat().st_size,
                          sha256=repository.sha256(self.package), backend="all", gpu="auto",
                          compiled_receivers=["Usrp", "HackRF", "Kraken", "NetworkIQ"], local_build_receivers=["RspDuo"],
                          node_version="24.22.1")
        self.manifest = self.root / "manifest.json"

    def load(self, entries=None, document=None):
        self.manifest.write_text(json.dumps(document if document is not None else
                                           {"schema": 1, "version": "1.2.3",
                                            "source_commit": "a" * 40,
                                            "packages": entries or [self.entry]}))
        return repository.load_manifest(self.manifest, self.root)[1]

    def test_valid_entry(self):
        self.assertEqual(self.load(), [self.entry])

    def test_republishing_requires_the_selected_release_receiver_profile(self):
        for version in ("0.1.61", "0.1.62"):
            package = self.root / self.package.name.replace("1.2.3", version)
            package.write_bytes(self.package.read_bytes())
            entry = dict(self.entry, filename=package.name, version=version)
            document = dict(schema=1, version=version, source_commit="a" * 40, packages=[entry])
            for network in (False, True):
                entry["compiled_receivers"] = ["Usrp", "HackRF", "Kraken"] + (["NetworkIQ"] if network else [])
                if network == (version == "0.1.62"):
                    self.assertEqual(self.load(document=document), [entry])
                else:
                    with self.assertRaisesRegex(ValueError, "all open adapters"):
                        self.load(document=document)

    def test_receiver_specific_or_incomplete_packages_are_rejected(self):
        for changes in ({"backend": "kraken"},
                        {"backend": "open-test", "test_only": True,
                         "compiled_receivers": ["Kraken", "Usrp", "HackRF"]},
                        {"test_only": True}, {"test_only": "false"},
                        {"test_only": None}, {"test_only": 0},
                        {"local_build_receivers": []},
                        {"compiled_receivers": ["Kraken", "RspDuo", "Usrp", "Usrp"]}):
            with self.subTest(changes=changes), self.assertRaises(ValueError):
                self.load([{**self.entry, **changes}])

    def test_resolute_target_is_valid(self):
        package = self.root / "vectorwarp_1.2.3-1_ubuntu26.04_amd64.deb"
        package.write_bytes(b"resolute manifest fixture, not a DEB")
        entry = {**self.entry, "distro_version": "26.04", "codename": "resolute",
                 "filename": package.name, "size": package.stat().st_size,
                 "sha256": repository.sha256(package)}
        self.assertEqual(self.load([entry]), [entry])

    def test_debian_trixie_target_is_valid(self):
        package = self.root / "vectorwarp_1.2.3-1_debian13_amd64.deb"
        package.write_bytes(b"trixie manifest fixture, not a DEB")
        entry = {**self.entry, "distro": "debian", "distro_version": "13", "codename": "trixie",
                 "filename": package.name, "size": package.stat().st_size,
                 "sha256": repository.sha256(package)}
        self.assertEqual(self.load([entry]), [entry])

    def test_debian_bookworm_arm64_target_is_valid(self):
        package = self.root / "vectorwarp_1.2.3-1_debian12_arm64.deb"
        package.write_bytes(b"bookworm arm64 manifest fixture, not a DEB")
        entry = {**self.entry, "distro": "debian", "distro_version": "12", "codename": "bookworm",
                 "arch": "arm64", "filename": package.name, "size": package.stat().st_size,
                 "sha256": repository.sha256(package)}
        self.assertEqual(self.load([entry]), [entry])

    def test_fedora_43_and_44_targets_require_matching_fc_release(self):
        for version, arch in (("43", "x86_64"), ("44", "x86_64"), ("44", "aarch64")):
            release = f"1.fc{version}"
            package = self.root / f"vectorwarp-1.2.3-{release}.{arch}.rpm"
            package.write_bytes(f"fedora {version} {arch} manifest fixture".encode())
            entry = {k: v for k, v in self.entry.items() if k != "codename"}
            entry.update(format="rpm", distro="fedora", distro_version=version, arch=arch,
                         release=release, filename=package.name,
                         size=package.stat().st_size, sha256=repository.sha256(package))
            self.assertEqual(self.load([entry]), [entry])
            wrong = "1.fc44" if version == "43" else "1.fc43"
            bad_pkg = self.root / f"vectorwarp-1.2.3-{wrong}.{arch}.rpm"
            bad_pkg.write_bytes(b"wrong fc release fixture")
            with self.assertRaisesRegex(ValueError, "Unexpected package release"):
                self.load([{**entry, "release": wrong, "filename": bad_pkg.name,
                            "size": bad_pkg.stat().st_size, "sha256": repository.sha256(bad_pkg)}])

    def test_bad_document_shapes(self):
        for document in ([], None, 1, "text", {"schema": 2, "packages": []},
                         {"schema": 1, "packages": []}, {"schema": 1, "packages": [None]}):
            with self.subTest(document=document):
                self.manifest.write_text(json.dumps(document))
                with self.assertRaises(ValueError):
                    repository.load_manifest(self.manifest, self.root)

    def test_manifest_requires_source_and_single_version(self):
        for document in ({"schema": 1, "version": "1.2.3", "packages": [self.entry]},
                         {"schema": 1, "version": "1.2.3", "source_commit": "short",
                          "packages": [self.entry]},
                         {"schema": 1, "version": "9.9.9", "source_commit": "a" * 40,
                          "packages": [self.entry]}):
            with self.subTest(document=document), self.assertRaises(ValueError):
                self.load(document=document)

    def test_release_matrix_requires_every_target_once(self):
        current = [{"format": fmt, "distro": distro, "distro_version": version, "arch": arch}
                   for fmt, distro, version, arch in repository.release_targets_for_version("1.2.3")]
        self.assertEqual(len(current), 12)
        for version in ("0.1.48", "0.1.51", "1.2.3"):
            repository.verify_release_matrix(current, version)
        with self.assertRaisesRegex(ValueError, "matrix"):
            repository.verify_release_matrix(current[:-1], "1.2.3")
        with self.assertRaisesRegex(ValueError, "matrix"):
            repository.verify_release_matrix(current + [current[0]], "1.2.3")
        retired_gap = [{"format": fmt, "distro": distro, "distro_version": version, "arch": arch}
                       for fmt, distro, version, arch in repository.release_targets_for_version("0.1.49")]
        self.assertEqual(len(retired_gap), 10)
        for version in ("0.1.49", "0.1.50"):
            repository.verify_release_matrix(retired_gap, version)
            with self.assertRaisesRegex(ValueError, "matrix"):
                repository.verify_release_matrix(current, version)
        with self.assertRaisesRegex(ValueError, "matrix"):
            repository.verify_release_matrix(retired_gap, "0.1.51")
        previous = [entry for entry in current if entry["distro_version"] != "43"]
        self.assertEqual(len(previous), 11)
        for version in ("0.1.10", "0.1.38"):
            repository.verify_release_matrix(previous, version)
        with self.assertRaisesRegex(ValueError, "matrix"):
            repository.verify_release_matrix(previous, "0.1.48")
        legacy = [entry for entry in previous if entry["distro_version"] != "12"]
        repository.verify_release_matrix(legacy, "0.1.9")
        with self.assertRaisesRegex(ValueError, "matrix"):
            repository.verify_release_matrix(current, "0.1.9")

    def test_pi_image_receipt_is_validated_and_never_invented(self):
        with tempfile.TemporaryDirectory() as directory:
            receipt = Path(directory) / "release.json"
            record = {"version": "1.2.3", "status": "preview", "tag": "v1.2.3",
                      "source_revision": "a" * 40,
                      "image": {"filename": "vectorwarp-pi4-1.2.3-arm64.img.xz", "sha256": "b" * 64,
                                "bytes": 123, "raw_sha256": "c" * 64, "raw_bytes": 456},
                      "imager": {"filename": "vectorwarp-pi4-1.2.3.rpi-imager-manifest", "sha256": "d" * 64,
                                 "bytes": 789}}
            receipt.write_text(json.dumps(record))
            entry = repository.verified_pi_image_release(receipt, "1.2.3", "a" * 40)
            self.assertEqual(entry["image_url"],
                             "https://github.com/mickeyslaven/blah2-VectorWarp/releases/download/v1.2.3/vectorwarp-pi4-1.2.3-arm64.img.xz")
            self.assertEqual(entry["imager_url"],
                             "https://github.com/mickeyslaven/blah2-VectorWarp/releases/download/v1.2.3/vectorwarp-pi4-1.2.3.rpi-imager-manifest")
            preview = {**record, "version": "0.1.10", "tag": "v0.1.10-pi4-preview"}
            receipt.write_text(json.dumps(preview))
            preview_entry = repository.verified_pi_image_release(receipt)
            self.assertEqual(preview_entry["tag"], "v0.1.10-pi4-preview")
            self.assertIn("/v0.1.10-pi4-preview/", preview_entry["image_url"])
            with self.assertRaises(ValueError):
                repository.verified_pi_image_release(receipt, "0.1.9", "a" * 40)
            for change in ({"tag": "../v1.2.3"},
                           {"image": {**record["image"], "filename": "../image.img.xz"}},
                           {"imager": {**record["imager"], "bytes": 0}},
                           {"source_revision": "bad"}):
                with self.subTest(change=change):
                    receipt.write_text(json.dumps({**record, **change}))
                    with self.assertRaises(ValueError):
                        repository.verified_pi_image_release(receipt, "1.2.3", "a" * 40)

    def test_path_traversal_and_duplicate_names(self):
        for name in ("../a.deb", "/tmp/a.deb", "a/b.deb", "-a.deb", "a\nb.deb"):
            with self.subTest(name=name), self.assertRaises(ValueError):
                self.load([{**self.entry, "filename": name}])
        with self.assertRaisesRegex(ValueError, "unique"):
            self.load([self.entry, self.entry])

    def test_wrong_metadata_types(self):
        for field in ("format", "distro", "distro_version", "arch", "version", "name", "release"):
            with self.subTest(field=field), self.assertRaises(ValueError):
                self.load([{**self.entry, field: []}])

    def test_target_and_version_mismatch(self):
        for update in ({"arch": "riscv64"}, {"codename": "jammy"}, {"version": "1.2.3-rc1"},
                       {"name": "another-package"}, {"release": "2"}, {"distro_version": "26.04"}):
            with self.subTest(update=update), self.assertRaises(ValueError):
                self.load([{**self.entry, **update}])

    def test_filename_and_build_profile_are_immutable(self):
        for update in ({"filename": "renamed.deb"}, {"backend": "kraken"}, {"gpu": "off"},
                       {"node_version": "25.0.0"}):
            with self.subTest(update=update), self.assertRaises(ValueError):
                self.load([{**self.entry, **update}])

    def test_checksum_and_size_tampering(self):
        for update in ({"sha256": "0" * 64}, {"size": 1}, {"size": True}):
            with self.subTest(update=update), self.assertRaises(ValueError):
                self.load([{**self.entry, **update}])

    def test_symlink_package(self):
        other = self.root / "other"
        self.package.rename(other)
        self.package.symlink_to(other)
        with self.assertRaisesRegex(ValueError, "regular package"):
            self.load()

    def test_size_budget(self):
        with patch.object(repository, "MAX_BYTES", 1), self.assertRaisesRegex(ValueError, "budget"):
            self.load()

    def test_rpm_digest_only_is_not_signature(self):
        reports = ((0, b"SHA256 digest: OK\n", False),
                   (0, b"Header V4 RSA/SHA256 Signature, key ID 1234: OK\n", True),
                   (0, b"Header V4 RSA/SHA256 Signature, key ID 1234: NOKEY\n", False),
                   (1, b"Header V4 RSA/SHA256 Signature, key ID 1234: OK\n", False))
        for code, report, expected in reports:
            result = subprocess.CompletedProcess([], code, stdout=report, stderr=b"")
            with patch.object(repository.subprocess, "run", return_value=result):
                self.assertEqual(repository.verified_rpm(Path("fixture"), Path("db")), expected)


@unittest.skipUnless(os.environ.get("VECTORWARP_REPOSITORY_INTEGRATION") == "1",
                     "set VECTORWARP_REPOSITORY_INTEGRATION=1 in an isolated runner")
class SignedRepositoryTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        for tool in ("gpg", "gpgv", "gpgconf", "dpkg-deb", "apt-ftparchive", "rpmbuild",
                     "rpm", "rpmsign", "createrepo_c", "apt-get"):
            if not shutil.which(tool):
                raise RuntimeError(f"Integration tests require {tool}; no silent skips")
        cls.temporary = tempfile.TemporaryDirectory(prefix="vectorwarp-signed-repository-test-")
        cls.addClassCleanup(cls.temporary.cleanup)
        cls.root = Path(cls.temporary.name)
        # Model the production custody plan: a certification-only primary stays
        # offline while CI imports an export containing only its signing subkey.
        offline_home = cls.root / "offline-gnupg"
        offline_home.mkdir(mode=0o700)
        cls.addClassCleanup(lambda: subprocess.run(
            ["gpgconf", "--homedir", str(offline_home), "--kill", "gpg-agent"],
            capture_output=True, timeout=10))
        with patch.dict(os.environ, {"GNUPGHOME": str(offline_home)}):
            repository.run(["gpg", "--batch", "--pinentry-mode", "loopback", "--passphrase", "",
                            "--quick-generate-key", "VectorWarp ephemeral test <test@example.invalid>",
                            "rsa2048", "cert", "1d"])
            cls.public = cls.root / "public.asc"
            cls.public.write_bytes(repository.run(["gpg", "--batch", "--armor", "--export"]))
            cls.fingerprint = repository.public_fingerprint(cls.public)
            repository.run(["gpg", "--batch", "--pinentry-mode", "loopback", "--passphrase", "",
                            "--quick-add-key", cls.fingerprint, "rsa2048", "sign", "1d"])
            cls.public.write_bytes(repository.run(["gpg", "--batch", "--armor", "--export",
                                                   cls.fingerprint]))
            subkeys = repository.run(["gpg", "--batch", "--armor", "--export-secret-subkeys",
                                      cls.fingerprint])
        cls.keyhome = cls.root / "ci-gnupg"
        cls.keyhome.mkdir(mode=0o700)
        cls.environment = patch.dict(os.environ, {"GNUPGHOME": str(cls.keyhome)})
        cls.environment.start()
        cls.addClassCleanup(cls.environment.stop)
        cls.addClassCleanup(lambda: subprocess.run(
            ["gpgconf", "--homedir", str(cls.keyhome), "--kill", "gpg-agent"],
            capture_output=True, timeout=10))
        subprocess.run(["gpg", "--batch", "--import"], input=subkeys, check=True,
                       capture_output=True, timeout=180)
        records = repository.run(["gpg", "--batch", "--with-colons", "--list-secret-keys"]).decode().splitlines()
        primary_records = [record.split(":") for record in records if record.startswith("sec:")]
        subkey_records = [record.split(":") for record in records if record.startswith("ssb:")]
        if (len(primary_records) != 1 or primary_records[0][14] != "#" or
                len(subkey_records) != 1 or subkey_records[0][11] != "s" or
                subkey_records[0][14] != "+"):
            raise RuntimeError("CI fixture must contain only a usable signing subkey, not the primary secret")
        cls.packages = cls.root / "packages"
        cls.packages.mkdir()
        cls.entries = []
        for codename, distro, version, arch in (("jammy", "ubuntu", "22.04", "amd64"),
                                                ("noble", "ubuntu", "24.04", "arm64"),
                                                ("resolute", "ubuntu", "26.04", "amd64"),
                                                ("bookworm", "debian", "12", "arm64"),
                                                ("trixie", "debian", "13", "amd64")):
            stage = cls.root / f"deb-{codename}"
            (stage / "DEBIAN").mkdir(parents=True)
            (stage / "DEBIAN/control").write_text(
                f"Package: vectorwarp\nVersion: 1.2.3-1\nArchitecture: {arch}\n"
                "Maintainer: Test <test@example.invalid>\nDescription: Repository test only\n")
            (stage / "usr/share/vectorwarp").mkdir(parents=True)
            (stage / "usr/share/vectorwarp/test.txt").write_text("Not an application package.\n")
            distro_label = f"debian{version}" if distro == "debian" else f"ubuntu{version}"
            package = cls.packages / f"vectorwarp_1.2.3-1_{distro_label}_{arch}.deb"
            repository.run(["dpkg-deb", "--build", "--root-owner-group", str(stage), str(package)])
            cls.entries.append(cls.entry(package, "deb", distro, version, arch, codename))
        top = cls.root / "rpmbuild"
        top.mkdir()
        rpm_arch = {"x86_64": "x86_64", "aarch64": "aarch64", "arm64": "aarch64"}.get(platform.machine())
        if not rpm_arch:
            raise RuntimeError("RPM integration fixtures require a supported release architecture")
        spec = cls.root / "fixture.spec"
        spec.write_text("Name: vectorwarp\nVersion: 1.2.3\nRelease: 1.fc44\nSummary: Repository test only\n"
                        f"License: MIT\nBuildArch: {rpm_arch}\n%description\nNot an application package.\n"
                        "%install\nmkdir -p %{buildroot}/usr/share/vectorwarp\n"
                        "printf 'test only\\n' > %{buildroot}/usr/share/vectorwarp/test.txt\n"
                        "%files\n/usr/share/vectorwarp/test.txt\n")
        repository.run(["rpmbuild", "--define", f"_topdir {top}", "-bb", str(spec)])
        rpm = next((top / "RPMS").rglob("*.rpm"))
        package = cls.packages / rpm.name
        shutil.copyfile(rpm, package)
        cls.entries.append(cls.entry(package, "rpm", "fedora", "44", rpm_arch))
        cls.manifest = cls.root / "manifest.json"
        cls.manifest.write_text(json.dumps({"schema": 1, "version": "1.2.3",
                                           "source_commit": "a" * 40,
                                           "packages": cls.entries}))

    @staticmethod
    def entry(file, format, distro, version, arch, codename=None):
        result = dict(name="vectorwarp", version="1.2.3", release=f"1.fc{version}" if format == "rpm" else "1",
                      format=format, distro=distro, distro_version=version, arch=arch,
                      filename=file.name, sha256=repository.sha256(file), size=file.stat().st_size,
                      backend="all", gpu="auto", node_version="24.22.1",
                      compiled_receivers=["Usrp", "HackRF", "Kraken", "NetworkIQ"], local_build_receivers=["RspDuo"])
        if codename:
            result["codename"] = codename
        return result

    def args(self, output):
        return argparse.Namespace(packages=str(self.packages), manifest=str(self.manifest),
                                  output=str(self.root / output), public_key=str(self.public),
                                  fingerprint=self.fingerprint, signing_key=self.fingerprint,
                                  installer_template=str(ROOT / "script/install-release.sh"),
                                  expected_version="1.2.3", expected_source_commit="a" * 40,
                                  require_release_matrix=False)

    def test_signed_site_and_refresh_preserve_packages(self):
        args = self.args("signed-site")
        original_hashes = {file.name: repository.sha256(file) for file in self.packages.iterdir()}
        document = repository.build(args)
        site = Path(args.output)
        self.assertEqual(len(document["packages"]), 6)
        for codename in ("jammy", "noble", "resolute", "bookworm", "trixie"):
            self.assertIn("Valid-Until:", (site / f"apt/dists/{codename}/Release").read_text())
            self.assertTrue((site / f"apt/dists/{codename}/InRelease").is_file())
        self.assertIn(self.fingerprint, (site / "install.sh").read_text())
        self.assertNotIn("@SIGNING_FINGERPRINT@", (site / "install.sh").read_text())
        # Let the real package manager verify/download indexes, but confine all
        # state/cache writes to this disposable fixture. Never install packages.
        apt_state = self.root / "apt-test"
        (apt_state / "lists/partial").mkdir(parents=True)
        (apt_state / "cache/archives/partial").mkdir(parents=True)
        (apt_state / "status").touch()
        sources = apt_state / "sources.list"
        sources.write_text("".join(
            f"deb [arch=amd64 signed-by={site}/keys/vectorwarp.gpg] file://{site}/apt {codename} main\n"
            for codename in ("jammy", "noble", "resolute", "bookworm", "trixie")))
        repository.run(["apt-get", "-o", f"Dir::Etc::sourcelist={sources}",
                        "-o", "Dir::Etc::sourceparts=-", "-o", f"Dir::State={apt_state}",
                        "-o", f"Dir::State::status={apt_state}/status", "-o", f"Dir::Cache={apt_state}/cache",
                        "-o", "APT::Sandbox::User=root", "-o", "APT::Architecture=amd64",
                        "-o", "Acquire::Languages=none", "-o", "APT::Update::Error-Mode=any", "update"])
        for file in self.packages.iterdir():
            self.assertEqual(repository.sha256(file), original_hashes[file.name], "Input package mutated")
        refresh_packages = self.root / "refresh-packages"
        refresh_packages.mkdir()
        for entry in document["packages"]:
            published = site / entry["repository_path"]
            self.assertEqual(repository.sha256(published), entry["sha256"])
            shutil.copyfile(published, refresh_packages / entry["filename"])
        refresh = self.args("refreshed-site")
        refresh.packages = str(refresh_packages)
        refresh.manifest = str(site / "repository-manifest.json")
        actual_run = repository.run

        def forbid_resigning(command, **kwargs):
            self.assertNotEqual(command[0], "rpmsign", "Refresh must not re-sign an immutable RPM")
            return actual_run(command, **kwargs)

        with patch.object(repository, "run", side_effect=forbid_resigning):
            refreshed = repository.build(refresh)
        self.assertEqual(document["packages"], refreshed["packages"])
        with self.assertRaisesRegex(ValueError, "must not exist"):
            repository.build(args)

    def test_bad_public_key_and_secret_file_fail_closed(self):
        args = self.args("wrong-key-site")
        args.fingerprint = args.signing_key = "0" * 40
        with self.assertRaisesRegex(ValueError, "fingerprint"):
            repository.build(args)
        secret = self.root / "secret-test-key.asc"
        secret.write_bytes(repository.run(["gpg", "--batch", "--armor", "--export-secret-keys",
                                          self.fingerprint]))
        args = self.args("secret-site")
        args.public_key = str(secret)
        with self.assertRaisesRegex(ValueError, "public|secret"):
            repository.build(args)
        self.assertFalse(Path(args.output).exists())

    def test_release_selection_and_full_matrix_fail_closed(self):
        args = self.args("wrong-version-site")
        args.expected_version = "9.9.9"
        with self.assertRaisesRegex(ValueError, "version"):
            repository.build(args)
        args = self.args("wrong-source-site")
        args.expected_source_commit = "b" * 40
        with self.assertRaisesRegex(ValueError, "source commit"):
            repository.build(args)
        args = self.args("partial-matrix-site")
        args.require_release_matrix = True
        with self.assertRaisesRegex(ValueError, "matrix"):
            repository.build(args)

    def test_real_metadata_mismatch_and_tampering(self):
        entry = deepcopy(self.entries[0])
        entry["version"] = "9.9.9"
        with self.assertRaisesRegex(ValueError, "metadata"):
            repository.verify_metadata(entry, self.packages / entry["filename"])
        args = self.args("tampered-site")
        bad = self.root / "tampered-manifest.json"
        bad.write_text(json.dumps({"schema": 1, "version": "1.2.3", "source_commit": "a" * 40,
                                   "packages": [{**self.entries[0], "sha256": "0" * 64}]}))
        args.manifest = str(bad)
        with self.assertRaisesRegex(ValueError, "checksum"):
            repository.build(args)
        self.assertFalse(Path(args.output).exists())


if __name__ == "__main__":
    unittest.main(verbosity=2)
