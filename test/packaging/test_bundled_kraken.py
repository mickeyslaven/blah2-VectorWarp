#!/usr/bin/env python3
"""No-radio contract tests for package provenance and stable helper paths."""
import hashlib
import io
import json
import os
from pathlib import Path
import runpy
import shutil
import subprocess
import tempfile
import tarfile
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[2]


class BundledKraken(unittest.TestCase):
    def test_git_patch_fallback_isolated_from_parent_repository(self):
        apply = runpy.run_path(str(ROOT / 'script/build-kraken-macos.py'))['apply_source_patch']
        with tempfile.TemporaryDirectory() as temp:
            parent = Path(temp)
            subprocess.run(['git', 'init', '-q', parent], check=True)
            tree = parent / 'build/source'; tree.mkdir(parents=True)
            target = tree / 'value.txt'; target.write_text('old\n')
            patch_file = parent / 'change.patch'
            patch_file.write_text('''diff --git a/value.txt b/value.txt
--- a/value.txt
+++ b/value.txt
@@ -1 +1 @@
-old
+new
''')
            with patch('shutil.which', return_value=None):
                apply(tree, patch_file)
            self.assertEqual(target.read_text(), 'new\n')

    def test_rpm_manifest_owns_kraken_system_integration(self):
        spec = (ROOT / 'packaging/rpm/vectorwarp.spec.in').read_text()
        files = set(spec.split('\n%files\n', 1)[1].split('\n%changelog', 1)[0].splitlines())
        for path in (
            '/usr/lib/systemd/system/vectorwarp-heimdall.service',
            '/usr/lib/systemd/system/vectorwarp-kraken-build.service',
            '/usr/lib/udev/rules.d/72-vectorwarp-kraken.rules',
        ):
            with self.subTest(path=path):
                self.assertIn(path, files)

    def test_old_python_safe_extractor_rejects_escape_links_and_devices(self):
        extract = runpy.run_path(str(ROOT / 'script/build-kraken-macos.py'))['extract_sources']
        for name, kind in (('/escape', tarfile.REGTYPE), ('../escape', tarfile.REGTYPE),
                           ('root/link', tarfile.SYMTYPE), ('root/hard', tarfile.LNKTYPE),
                           ('root/fifo', tarfile.FIFOTYPE), ('root/device', tarfile.CHRTYPE)):
            member = tarfile.TarInfo(name); member.type = kind; member.linkname = '../../escape'
            class OldTar:
                def getmembers(self): return [member]
                def extractall(self, path): raise AssertionError('unsafe legacy extraction')
            with tempfile.TemporaryDirectory() as temp, self.assertRaises(ValueError):
                extract(OldTar(), Path(temp))
        data = io.BytesIO()
        with tarfile.open(fileobj=data, mode='w') as bundle:
            member = tarfile.TarInfo('root/a'); member.size = 2; member.mode = 0o4755
            bundle.addfile(member, io.BytesIO(b'ok'))
        data.seek(0)
        with tempfile.TemporaryDirectory() as temp, tarfile.open(fileobj=data) as bundle:
            with patch.object(bundle, 'extractall', side_effect=AssertionError('requires modern Python')):
                extract(bundle, Path(temp))
            self.assertEqual((Path(temp) / 'root/a').read_bytes(), b'ok')
            self.assertEqual((Path(temp) / 'root/a').stat().st_mode & 0o7777, 0o755)

    def test_source_kit_is_only_pinned_build_instructions(self):
        stage = runpy.run_path(str(ROOT / 'script/stage-kraken-kit.py'))['stage']
        identity = runpy.run_path(str(ROOT / 'script/vectorwarp-build-kraken.py'))['kit_identity']
        with tempfile.TemporaryDirectory() as temp:
            output = Path(temp)
            key = stage(ROOT, output)
            kit = json.loads((output / 'kit.json').read_text())
            self.assertEqual(key, identity(kit))
            self.assertEqual(key, stage(ROOT, output))
            self.assertFalse((output / 'bin').exists())
            self.assertFalse(any(path.suffix in ('.so', '.dylib', '.gz') for path in output.rglob('*')))
            self.assertEqual(set(kit['files']), {str(p.relative_to(output)) for p in output.rglob('*') if p.is_file()} - {'kit.json'})
            kit['files']['script/build-kraken.py'] = 'bad'
            with self.assertRaises(ValueError): identity(kit)

    def test_publication_rejects_links_and_special_files(self):
        copy = runpy.run_path(str(ROOT / 'script/vectorwarp-build-kraken.py'))['copy_regular']
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp).resolve()
            original = root / 'original'; original.write_bytes(b'artifact')
            link = root / 'link'; link.symlink_to(original)
            with self.assertRaises(OSError): copy(link, root / 'published')
            fifo = root / 'fifo'; os.mkfifo(fifo)
            with self.assertRaises(ValueError): copy(fifo, root / 'published')
            copy(original, root / 'published')
            self.assertEqual((root / 'published').read_bytes(), b'artifact')

    def test_release_rollback_selects_exact_kit_never_ambient_executable(self):
        module = runpy.run_path(str(ROOT / 'script/vectorwarp-heimdall.py'))
        select = module['companion_root']
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp); release = root / 'release'; kitdir = release / 'receiver-source/kraken'
            kitdir.mkdir(parents=True)
            files = {'config/kraken-macos-sources.json': 'pins'}
            key = hashlib.sha256(json.dumps(files, sort_keys=True, separators=(',', ':')).encode()).hexdigest()
            kit = dict(schema=1, kit_id=key, files=files)
            (kitdir / 'kit.json').write_text(json.dumps(kit))
            sandbox = {'read_json': lambda path: json.loads(path.read_text()),
                       'trusted': lambda path: path.stat()}
            with patch('runpy.run_path', return_value=sandbox):
                with self.assertRaisesRegex(ValueError, 'build-kraken'): select(release, root / 'generations')
                final = root / 'generations' / key / 'current'
                (final / 'bin').mkdir(parents=True); (final / 'share/heimdall').mkdir(parents=True)
                (final / 'kit-id').write_text(key)
                (final / 'bin/heimdall').write_bytes(b'pinned')
                (final / 'share/heimdall/index.html').write_text('local')
                receipt = dict(schema=2, driverLinkage='pinned-static', protocol='MCHT-v1;MCHQ-v2',
                    sourceManifestSha256='pins', artifacts={'bin/heimdall': hashlib.sha256(b'pinned').hexdigest()})
                (final / 'share/heimdall/build.json').write_text(json.dumps(receipt))
                self.assertEqual(select(release, root / 'generations'), final.resolve())
                # An upgraded kit cannot silently use the old generation; a
                # rollback restoring this kit selects the original again.
                kit['files']['config/kraken-macos-sources.json'] = 'new'
                kit['kit_id'] = hashlib.sha256(json.dumps(kit['files'], sort_keys=True, separators=(',', ':')).encode()).hexdigest()
                (kitdir / 'kit.json').write_text(json.dumps(kit))
                with self.assertRaisesRegex(ValueError, 'build-kraken'): select(release, root / 'generations')

    def test_saved_per_channel_gains_require_owned_command_and_readback(self):
        adapter = runpy.run_path(str(ROOT / 'script/vectorwarp-kraken-macos.py'))
        profile = dict(frequency=101000000, channels=2, gain=20, channel_gains=[19.7, 22.9])
        live = dict(instance_token='owned', settings=dict(center_freq=101000000, sample_rate=2400000, gain=20),
                    num_channels=2, operating_mode='coherent', calibration_state='CALIBRATED', channel_gains=[20, 20])
        self.assertEqual(adapter['matching_status'](live, profile), 'CHANNEL_GAINS_PENDING')
        live['channel_gains'] = profile['channel_gains']
        self.assertEqual(adapter['matching_status'](live, profile), 'CALIBRATED')
        class Connection:
            sent = None
            token = 'owned'
            def __enter__(self): return self
            def __exit__(self, *_): pass
            def settimeout(self, _): pass
            def recv(self, _):
                status = {'status': 'success', 'channel_gains': profile['channel_gains']}
                report = {**live, 'instance_token': self.token}
                return (json.dumps(status) + '\n' + json.dumps(report) + '\n').encode()
            def sendall(self, value): self.sent = json.loads(value)
        connection = Connection()
        with patch('socket.create_connection', return_value=connection):
            adapter['apply_channel_gains'](8092, profile, 'owned')
            self.assertEqual(connection.sent, {'command': 'set_channel_gains', 'gains': [19.7, 22.9]})
            connection.sent = None
            connection.token = 'foreign'
            with self.assertRaises(ValueError): adapter['apply_channel_gains'](8092, profile, 'owned')

    def test_receipt_rejects_missing_external_or_replaced_receiver(self):
        verify = runpy.run_path(str(ROOT / 'script/vectorwarp-heimdall.py'))['verify']
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            (root / 'bin').mkdir()
            (root / 'share/heimdall').mkdir(parents=True)
            binary = root / 'bin/heimdall'; binary.write_bytes(b'pinned test binary')
            receipt = {'schema': 2, 'driverLinkage': 'pinned-static', 'protocol': 'MCHT-v1;MCHQ-v2',
                       'artifacts': {'bin/heimdall': hashlib.sha256(binary.read_bytes()).hexdigest()}}
            file = root / 'share/heimdall/build.json'; file.write_text(json.dumps(receipt))
            self.assertEqual(verify(root), receipt)
            binary.write_bytes(b'uncontrolled replacement')
            with self.assertRaises(ValueError): verify(root)
            receipt['driverLinkage'] = 'system'; file.write_text(json.dumps(receipt))
            with self.assertRaises(ValueError): verify(root)

    @unittest.skipUnless(shutil.which('node') and (ROOT / 'api/node_modules').is_dir(), 'install API npm dependencies')
    def test_stable_watchdog_and_config_guard_resolve_current_release(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            (root / 'current').mkdir(); (root / 'libexec').mkdir()
            (root / 'current/api').symlink_to(ROOT / 'api', target_is_directory=True)
            for name in ('vectorwarp-health-watchdog.js', 'vectorwarp-config-guard.js'):
                helper = root / 'libexec' / name
                shutil.copy2(ROOT / 'script' / name, helper)
                subprocess.run(['node', '-e', 'require(process.argv[1])', str(helper)], check=True,
                               cwd='/', capture_output=True)

    def test_package_and_lifecycle_share_release_owner(self):
        unit = (ROOT / 'contrib/systemd/vectorwarp-heimdall.service.in').read_text()
        self.assertIn('PartOf=vectorwarp-processor.service', unit)
        self.assertIn('Type=notify', unit)
        self.assertIn('@PREFIX@/current/share/heimdall/service.py', unit)
        package = (ROOT / 'script/package-native.sh').read_text()
        required = json.loads((ROOT / 'packaging/artifact-plan.json').read_text())['required']['package']
        for item in ('bin/heimdall', 'share/heimdall/build.json', 'share/heimdall/sbom.cdx.json'):
            self.assertIn(item, required)
        self.assertIn('script/artifact-plan.py" validate "$ARTIFACT" --level package', package)
        self.assertIn('--node /opt/vectorwarp/runtime/node/bin/node', package)
        self.assertIn('run rm -f "$STAGE/opt/vectorwarp/current/bin/heimdall"', package)
        self.assertIn('"$STAGE/opt/vectorwarp/current/share/heimdall"', package)
        self.assertNotIn('"$STAGE/opt/vectorwarp/current/bin/heimdall"\n    "$STAGE', package)
        build_unit = (ROOT / 'contrib/systemd/vectorwarp-kraken-build.service.in').read_text()
        self.assertIn('PrivateDevices=yes', build_unit)
        self.assertIn('ProtectSystem=strict', build_unit)
        self.assertNotIn('[Install]', build_unit)

    def test_read_capture_caches_per_stat_retries_timeouts_and_fails_closed(self):
        import importlib.util
        spec = importlib.util.spec_from_file_location(
            'kraken_adapter', ROOT / 'script/vectorwarp-kraken-macos.py')
        adapter = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(adapter)
        with tempfile.TemporaryDirectory() as temp:
            cfg = Path(temp) / 'config.yml'
            cfg.write_text('capture: {}\n')
            capture_doc = {
                'fs': 2400000, 'fc': 527000000, 'replay': {'state': False},
                'device': {'type': 'Kraken', 'channel_count': 5,
                           'heimdall': {'host': '127.0.0.1', 'port': 5000, 'control_port': 8092, 'gain': 20}},
            }
            sleeps = []
            calls = [0]

            def flaky_timeout(*_args, **kwargs):
                calls[0] += 1
                self.assertEqual(kwargs.get('timeout'), 15)
                if calls[0] < 3:
                    raise subprocess.TimeoutExpired(['node'], 15)
                return json.dumps(capture_doc).encode()

            with patch.object(adapter.subprocess, 'check_output', side_effect=flaky_timeout), \
                 patch.object(adapter.time, 'sleep', side_effect=sleeps.append):
                first = adapter.read_capture(cfg, ROOT, 'node')
                second = adapter.read_capture(cfg, ROOT, 'node')
                # read_profile reusing passed capture must not invoke Node at all.
                profile = adapter.read_profile(cfg, ROOT, 'node', capture=first)
            self.assertEqual(calls[0], 3)
            self.assertEqual(sleeps, [1, 2])
            self.assertEqual(second, first)
            self.assertEqual(profile['frequency'], 527000000)

            # Updating config invalidates stat cache; non-timeout errors fail closed immediately.
            cfg.write_text('capture: {updated: true}\n')
            os.utime(cfg, ns=(cfg.stat().st_atime_ns, cfg.stat().st_mtime_ns + 1_000_000))
            for err in (
                subprocess.CalledProcessError(1, ['node']),
                b'not-json',
                b'["schema-error"]',
            ):
                sleeps.clear()
                calls[0] = 0
                effect = err if isinstance(err, Exception) else (lambda *_a, _val=err, **_k: _val)
                with patch.object(adapter.subprocess, 'check_output', side_effect=effect), \
                     patch.object(adapter.time, 'sleep', side_effect=sleeps.append):
                    with self.assertRaises((subprocess.CalledProcessError, ValueError)):
                        adapter.read_capture(cfg, ROOT, 'node')
                self.assertEqual(sleeps, [])

    def test_heimdall_check_and_run_spawn_node_once_each(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            (root / 'bin').mkdir()
            (root / 'share/heimdall').mkdir(parents=True)
            binary = root / 'bin/heimdall'
            binary.write_bytes(b'pinned')
            (root / 'share/heimdall/index.html').write_text('<html></html>')
            receipt = {
                'schema': 2, 'driverLinkage': 'pinned-static', 'protocol': 'MCHT-v1;MCHQ-v2',
                'artifacts': {'bin/heimdall': hashlib.sha256(b'pinned').hexdigest()},
            }
            (root / 'share/heimdall/build.json').write_text(json.dumps(receipt))
            shutil.copy2(ROOT / 'script/vectorwarp-kraken-macos.py', root / 'share/heimdall/controller.py')
            shutil.copy2(ROOT / 'script/vectorwarp-heimdall.py', root / 'share/heimdall/service.py')
            cfg = root / 'config.yml'
            cfg.write_text('capture: {}\n')
            capture_doc = {
                'fs': 2400000, 'fc': 527000000, 'replay': {'state': False},
                'device': {'type': 'Kraken', 'channel_count': 5,
                           'heimdall': {'host': '127.0.0.1', 'port': 5000, 'control_port': 8092, 'gain': 20}},
            }
            for action in ('check', 'run'):
                with self.subTest(action=action):
                    node_calls = [0]

                    def fake_check_output(*_args, **_kwargs):
                        node_calls[0] += 1
                        return json.dumps(capture_doc).encode()

                    fake_adapter = runpy.run_path(str(root / 'share/heimdall/controller.py'))
                    fake_adapter['main'] = lambda _argv: 0 if fake_adapter['read_profile'](
                        cfg.resolve(), root, 'node')['frequency'] == 527000000 else 1

                    original_run_path = runpy.run_path

                    def intercept_run_path(path_arg, *args, **kwargs):
                        if Path(path_arg).name == 'controller.py':
                            return fake_adapter
                        return original_run_path(path_arg, *args, **kwargs)

                    with patch('subprocess.check_output', side_effect=fake_check_output), \
                         patch('runpy.run_path', side_effect=intercept_run_path), \
                         patch('sys.argv', ['service.py', action, '--root', str(root),
                                            '--config', str(cfg), '--node', 'node']):
                        service = original_run_path(str(root / 'share/heimdall/service.py'))
                        self.assertEqual(service['main'](), 0)
                    self.assertEqual(node_calls[0], 1, f'{action} must spawn Node only once')

            # Non-Kraken receivers (such as NetworkIQ / GNU Radio / PlutoSDR) skip Heimdall
            # cleanly: check returns 1 (systemd ExecCondition skip) and run returns 0 without
            # inspecting companion binaries or touching USB.
            net_capture = {
                'fs': 2000000, 'fc': 551000000, 'replay': {'state': False},
                'device': {'type': 'NetworkIQ', 'endpoint': 'gnuradio://127.0.0.1:5555'},
            }
            for action, expected_rc in (('check', 1), ('run', 0)):
                with self.subTest(receiver='NetworkIQ', action=action):
                    fake_adapter = runpy.run_path(str(root / 'share/heimdall/controller.py'))
                    fake_adapter['main'] = lambda _argv: (_ for _ in ()).throw(AssertionError('must not launch Heimdall'))
                    original_run_path = runpy.run_path

                    def intercept_net(path_arg, *args, **kwargs):
                        if Path(path_arg).name == 'controller.py':
                            return fake_adapter
                        return original_run_path(path_arg, *args, **kwargs)

                    with patch('subprocess.check_output', return_value=json.dumps(net_capture).encode()), \
                         patch('runpy.run_path', side_effect=intercept_net), \
                         patch('sys.argv', ['service.py', action, '--root', str(root),
                                            '--config', str(cfg), '--node', 'node']):
                        service = original_run_path(str(root / 'share/heimdall/service.py'))
                        self.assertEqual(service['main'](), expected_rc)


if __name__ == '__main__': unittest.main()
