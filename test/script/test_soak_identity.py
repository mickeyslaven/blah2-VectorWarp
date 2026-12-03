"""Bounded identity fixtures; never inspect live nodes or invoke systemctl."""
import importlib.util
import copy
import os
from pathlib import Path
import shutil
import tempfile
import unittest
from unittest.mock import MagicMock, patch

ROOT = Path(__file__).resolve().parents[2]
SPEC = importlib.util.spec_from_file_location("soak_identity", ROOT / "tools/vectorwarp_soak_identity.py")
IDENTITY = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(IDENTITY)


class ArtifactIdentityTests(unittest.TestCase):
    def test_process_cwd_uses_declared_plan_only_when_proc_access_is_denied(self):
        proc, declared = MagicMock(), Path('/declared/service/cwd')
        proc.__truediv__.return_value.resolve.side_effect = PermissionError('ptrace denied')
        self.assertEqual(IDENTITY.process_cwd(proc, declared), declared)
        executable = MagicMock()
        executable.resolve.return_value = Path('/usr/bin/node')
        self.assertEqual(IDENTITY.process_executable(proc, executable),
                         (Path('/usr/bin/node'), 'service-plan'))
        proc.__truediv__.return_value.resolve.side_effect = FileNotFoundError('process disappeared')
        with self.assertRaises(FileNotFoundError):
            IDENTITY.process_cwd(proc, declared)
        with self.assertRaises(FileNotFoundError):
            IDENTITY.process_executable(proc, executable)

    def fixture(self, root):
        root.chmod(0o755)
        release = root / "candidate"
        for name in ("bin/blah2", "api/server.js"):
            file = release / name
            file.parent.mkdir(parents=True, exist_ok=True)
            file.write_text("candidate")
        (release / "bin/blah2").chmod(0o755)
        config, node = root / "config.yml", root / "node"
        config.write_text("site configuration")
        node.write_text("runtime")
        def command(arguments):
            return "{ path=" + arguments[0] + " ; argv[]=" + " ".join(arguments) + " ; ignore_errors=no ; pid=0 ; }"
        units = {unit: {"ActiveState": "inactive", "WorkingDirectory": str(release),
            "User": "vectorwarp-api" if "api" in unit else "vectorwarp",
            "ExecStart": command([str(node), str(release / "api/server.js"), str(config)]
                if "api" in unit else [str(release / "bin/blah2"), "--config", str(config)]),
            "Environment": "LD_LIBRARY_PATH=" + str(release / "bin")} for unit in IDENTITY.UNITS}
        return release, config, node, units

    def test_activation_checks_effective_api_processor_and_loader_paths(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            release, config, node, units = self.fixture(root)
            with self.assertRaisesRegex(ValueError, "provenance"):
                IDENTITY.preflight(release, config, units)
            legacy = IDENTITY.preflight(release, config, units, allow_legacy=True)
            self.assertEqual(legacy["artifactHashProvenance"], "legacy-unpinned")
            module = release / "bin/blah2-gpu-resident-vulkan.so"
            module.write_bytes(b"installed resident module")
            for key, name in IDENTITY.NATIVE_HASH_PATHS.items():
                if not (release / name).exists():
                    (release / name).write_bytes(key.encode())
            manifest = release / ".vectorwarp-build"
            pins = IDENTITY.installed_hashes(release)
            declared = "".join(f"{key}={value}\n" for key, value in pins.items())
            manifest.write_text(f"processor_sha256={pins['processor_sha256']}\n"
                                "resident_module_sha256=" + "a" * 64 + "\n")
            with self.assertRaisesRegex(ValueError, "incomplete"):
                IDENTITY.preflight(release, config, units, allow_legacy=True)
            manifest.write_text(declared)
            self.assertEqual(IDENTITY.preflight(release, config, units)["verifiedDeclaredHashes"], pins)
            module.write_bytes(b"different pre-launch resident module")
            with self.assertRaisesRegex(ValueError, "installed bytes: resident_module_sha256"):
                IDENTITY.preflight(release, config, units)
            module.write_bytes(b"installed resident module")
            (release / "bin/blah2").write_bytes(b"wrong processor")
            with self.assertRaisesRegex(ValueError, "installed bytes: processor_sha256"):
                IDENTITY.preflight(release, config, units)
            (release / "bin/blah2").write_bytes(b"candidate")
            for key in ("gpu_worker_sha256", "portable_module_sha256", "wideband_module_sha256"):
                target = release / IDENTITY.NATIVE_HASH_PATHS[key]
                original = target.read_bytes()
                target.write_bytes(b"wrong native member")
                with self.subTest(key=key), self.assertRaisesRegex(ValueError, "installed bytes: " + key):
                    IDENTITY.preflight(release, config, units)
                target.write_bytes(original)
            for text in (declared + f"resident_module_sha256={pins['resident_module_sha256']}\n",
                         "resident_module_sha256=source-or-malformed-digest\n"):
                manifest.write_text(text)
                with self.assertRaisesRegex(ValueError, "invalid or duplicate"):
                    IDENTITY.preflight(release, config, units)
            manifest.write_text("source_commit=legacy-without-installed-byte-pins\n")
            self.assertEqual(IDENTITY.check_declared_hashes(release, allow_legacy=True), {})
            with self.assertRaisesRegex(ValueError, "incomplete"):
                IDENTITY.check_declared_hashes(release)
            manifest.write_text(declared)
            proc_root = root / "proc"
            for pid, executable, arguments, descendants in (
                    (1, node, [str(node), str(release / "api/server.js"), str(config)], ""),
                    (2, release / "bin/blah2", [str(release / "bin/blah2"), "--config", str(config)], "3"),
                    (3, release / "bin/blah2-gpu-worker", [], "")):
                proc = proc_root / str(pid)
                (proc / "task" / str(pid)).mkdir(parents=True)
                (proc / "task" / str(pid) / "children").write_text(descendants)
                (proc / "cmdline").write_bytes(("\0".join(arguments) + "\0").encode())
                (proc / "environ").write_bytes(b"")
                (proc / "maps").write_text("")
                (proc / "stat").write_text(str(pid) + " (fixture) " + " ".join(["1"] * 20))
                (proc / "exe").symlink_to(executable)
                (proc / "cwd").symlink_to(release)
                (proc / "root").symlink_to("/")
            for pid, unit in enumerate(IDENTITY.UNITS, 1):
                units[unit].update(ActiveState="active", MainPID=str(pid),
                                   ExecMainStartTimestampMonotonic="1")
            with patch.object(IDENTITY, "Path", side_effect=lambda value:
                              proc_root if value == "/proc" else Path(value)):
                runtime = IDENTITY.preflight(release, config, units, check_immutable=False)
                worker = str(release / "bin/blah2-gpu-worker")
                self.assertEqual(runtime["runtimeChildren"][IDENTITY.UNITS[1]],
                                 [{"pid": 3, "path": worker, "startTicks": "1"}])
                self.assertEqual(runtime["runtimeModules"][IDENTITY.UNITS[1]][worker],
                                 pins["gpu_worker_sha256"])
                (proc_root / "1/environ").write_bytes(b"NODE_PATH=/old/code\0")
                with self.assertRaisesRegex(ValueError, "NODE_PATH"):
                    IDENTITY.preflight(release, config, units, check_immutable=False)
                (proc_root / "1/environ").write_bytes(b"")
                (proc_root / "3/exe").unlink()
                (proc_root / "3/exe").symlink_to(node)
                with self.assertRaisesRegex(ValueError, "child executable outside"):
                    IDENTITY.preflight(release, config, units, check_immutable=False)
            for values in units.values():
                values["ActiveState"] = "inactive"
            api = units["vectorwarp-api.service"]
            old = api["WorkingDirectory"]
            api["WorkingDirectory"] = str(root)
            with self.assertRaisesRegex(ValueError, "API entrypoint"):
                IDENTITY.preflight(release, config, units)
            api["WorkingDirectory"] = old
            for value in ("LD_LIBRARY_PATH=" + str(root), "LD_PRELOAD=/old/library.so",
                          "NODE_OPTIONS=--require=/old/bootstrap.js"):
                api["Environment"] = value
                with self.subTest(value=value), self.assertRaises(ValueError):
                    IDENTITY.preflight(release, config, units)

    def test_preflight_rejects_candidate_modes_unusable_by_service_users(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            release, config, _, units = self.fixture(root)
            self.assertTrue(IDENTITY.preflight(release, config, units, allow_legacy=True)["coherentServicePlan"])
            release.chmod(0o500)
            with self.assertRaisesRegex(ValueError, "traversable"):
                IDENTITY.preflight(release, config, units, allow_legacy=True)
            release.chmod(0o755)
            (release / "api/server.js").chmod(0o600)
            with self.assertRaisesRegex(ValueError, "readable"):
                IDENTITY.preflight(release, config, units, allow_legacy=True)
            (release / "api/server.js").chmod(0o644)
            (release / "bin/blah2").chmod(0o644)
            with self.assertRaisesRegex(ValueError, "executable"):
                IDENTITY.preflight(release, config, units, allow_legacy=True)
            (release / "bin/blah2").chmod(0o755)
            units["vectorwarp-processor.service"]["User"] = "vectorwarp-api"
            self.assertTrue(IDENTITY.preflight(release, config, units, allow_legacy=True)["coherentServicePlan"])

    def test_effective_mount_overrides_are_refused_before_service_activation(self):
        with tempfile.TemporaryDirectory() as temporary:
            release, config, _, units = self.fixture(Path(temporary))
            for unit in IDENTITY.UNITS:
                for key in ("BindPaths", "BindReadOnlyPaths", "RootDirectory", "RootImage"):
                    with self.subTest(unit=unit, key=key):
                        units[unit][key] = "/old/api/server.js:" + str(release / "api/server.js")
                        with self.assertRaisesRegex(ValueError, key):
                            IDENTITY.preflight(release, config, units, allow_legacy=True)
                        del units[unit][key]

    def test_coordinator_preflight_preserves_masked_processor_and_refuses_role_drift(self):
        with tempfile.TemporaryDirectory() as temporary:
            release, config, _, units = self.fixture(Path(temporary))
            units[IDENTITY.UNITS[0]]["Environment"] = "VECTORWARP_NODE_ROLE=coordinator"
            units[IDENTITY.UNITS[1]] = {"ActiveState": "inactive", "LoadState": "masked", "MainPID": "0"}
            result = IDENTITY.preflight(release, config, units, allow_legacy=True)
            self.assertEqual(result["nodeRole"], "coordinator")
            self.assertEqual(result["runtimeExecutables"], {})
            for state, pid in (("active", "4"), ("activating", "0"), ("inactive", "4")):
                units[IDENTITY.UNITS[1]].update(ActiveState=state, MainPID=pid)
                with self.assertRaisesRegex(ValueError, "must not run"):
                    IDENTITY.preflight(release, config, units, allow_legacy=True)
            units[IDENTITY.UNITS[1]].update(ActiveState="inactive", MainPID="0")
            units[IDENTITY.UNITS[0]]["Environment"] = "VECTORWARP_NODE_ROLE=invalid"
            with self.assertRaisesRegex(ValueError, "invalid cohort node role"):
                IDENTITY.preflight(release, config, units, allow_legacy=True)
            units[IDENTITY.UNITS[0]]["Environment"] = ""
            with self.assertRaisesRegex(ValueError, "unprivileged"):
                IDENTITY.preflight(release, config, units, allow_legacy=True)

    def test_coordinator_probe_measures_process_root_code_and_config(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            release, config, node, units = self.fixture(root)
            pins = IDENTITY.installed_hashes(release)
            (release / ".vectorwarp-build").write_text("".join(f"{k}={v}\n" for k, v in pins.items()))
            api = units[IDENTITY.UNITS[0]]
            api.update(Environment="VECTORWARP_NODE_ROLE=coordinator", ActiveState="active",
                       MainPID="1", ExecMainStartTimestampMonotonic="999999999999999999")
            units[IDENTITY.UNITS[1]] = {"ActiveState": "inactive", "MainPID": "0"}
            proc = root / "proc/1"
            (proc / "task/1").mkdir(parents=True)
            (proc / "task/1/children").write_text("")
            (proc / "cmdline").write_bytes(("\0".join(map(str, (node, release / "api/server.js", config))) + "\0").encode())
            (proc / "environ").write_bytes(b"VECTORWARP_NODE_ROLE=coordinator\0")
            (proc / "maps").write_text("")
            (proc / "exe").symlink_to(node)
            (proc / "cwd").symlink_to(release)
            namespace_release = proc / "root" / release.relative_to("/")
            shutil.copytree(release, namespace_release)
            namespace_config = proc / "root" / config.relative_to("/")
            shutil.copy2(config, namespace_config)
            with patch.object(IDENTITY, "service_units", return_value=units), \
                    patch.object(IDENTITY, "Path", side_effect=lambda value:
                        root / "proc" if value == "/proc" else Path(value)):
                result = IDENTITY.probe(release, config, root)
                self.assertEqual(set(result["runtimeExecutables"]), {IDENTITY.UNITS[0]})
                self.assertEqual(result["nodeRole"], "coordinator")
                (proc / "environ").write_bytes(b"")
                with self.assertRaisesRegex(ValueError, "node role differs"):
                    IDENTITY.probe(release, config, root)
                (proc / "environ").write_bytes(b"VECTORWARP_NODE_ROLE=coordinator\0")
                overlay = namespace_release / "api/server.js"
                overlay.write_text("old bind-mounted API")
                with self.assertRaisesRegex(ValueError, "process-root artifact differs"):
                    IDENTITY.probe(release, config, root)
                shutil.copy2(release / "api/server.js", overlay)
                extra = namespace_release / "api/foreign.js"
                extra.write_text("extra namespace code")
                with self.assertRaisesRegex(ValueError, "process-root artifact differs"):
                    IDENTITY.probe(release, config, root)
                extra.unlink()
                namespace_config.write_text("foreign configuration")
                with self.assertRaisesRegex(ValueError, "process-root configuration differs"):
                    IDENTITY.probe(release, config, root)

    def test_loaded_module_binds_disk_inode_and_rejects_other_cohort(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            release = root / "candidate"
            (release / "bin").mkdir(parents=True)
            module = release / "bin/libblah2-capture-core.so.1"
            module.write_bytes(b"native cohort")
            proc = root / "proc"
            proc.mkdir()
            (proc / "map_files").mkdir()
            info = module.stat()
            def write_map(path, inode=info.st_ino, device=None):
                major, minor = device or (os.major(info.st_dev), os.minor(info.st_dev))
                (proc / "maps").write_text(
                    f"1000-2000 r-xp 0 {major:x}:{minor:x} {inode} {path}\n")
            write_map(module)
            self.assertEqual(IDENTITY.loaded_modules(proc, release), {str(module): IDENTITY.file_hash(module)})
            write_map(module, info.st_ino + 1)
            with self.assertRaisesRegex(ValueError, "inode"):
                IDENTITY.loaded_modules(proc, release)
            os.link(module, proc / "map_files/1000-2000")
            write_map(module, device=(os.major(info.st_dev), os.minor(info.st_dev) + 1))
            self.assertEqual(IDENTITY.loaded_modules(proc, release),
                             {str(module): IDENTITY.file_hash(module)})
            old = root / module.name
            old.write_bytes(b"old cohort")
            write_map(old)
            with self.assertRaisesRegex(ValueError, "outside"):
                IDENTITY.loaded_modules(proc, release)

    def test_digest_binds_bytes_names_modes_and_symlink_targets(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            source = root / "source"
            source.write_text("first")
            initial = IDENTITY.artifact_hash(root)
            source.write_text("second")
            self.assertNotEqual(initial, IDENTITY.artifact_hash(root))
            source.write_text("first")
            self.assertEqual(initial, IDENTITY.artifact_hash(root))
            source.chmod(0o700)
            self.assertNotEqual(initial, IDENTITY.artifact_hash(root))
            renamed = root / "renamed"
            before = IDENTITY.artifact_hash(root)
            source.rename(renamed)
            self.assertNotEqual(before, IDENTITY.artifact_hash(root))
            link = root / "link"
            link.symlink_to("renamed")
            before = IDENTITY.artifact_hash(root)
            link.unlink()
            link.symlink_to("./renamed")
            self.assertNotEqual(before, IDENTITY.artifact_hash(root))

    def test_external_symlink_fails_closed(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary) / "artifact"
            root.mkdir()
            outside = Path(temporary) / "outside"
            outside.write_text("not part of artifact")
            (root / "external").symlink_to(outside)
            with self.assertRaises(ValueError):
                IDENTITY.artifact_hash(root)

    def test_empty_artifact_fails_closed(self):
        with tempfile.TemporaryDirectory() as temporary:
            with self.assertRaises(ValueError):
                IDENTITY.artifact_hash(Path(temporary))

    def test_in_place_api_replacement_after_startup_cannot_match_cached_code(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            source = root / "server.js"
            source.write_text("old cached API")
            before = max(root.stat().st_ctime_ns, source.stat().st_ctime_ns)
            IDENTITY.artifact_hash(root, latest_change_ns=before)
            source.write_text("replacement API")
            with self.assertRaisesRegex(ValueError, "after API/processor startup"):
                IDENTITY.artifact_hash(root, latest_change_ns=before)

    def test_unreadable_subtree_is_not_silently_omitted(self):
        with tempfile.TemporaryDirectory() as temporary, \
                patch.object(IDENTITY.os, "scandir", side_effect=PermissionError("unreadable")):
            with self.assertRaises(PermissionError):
                IDENTITY.artifact_hash(Path(temporary))

    def packaged_fixture(self, root):
        release, config, node, units = self.fixture(root)
        (release / ".vectorwarp-build").write_text("".join(
            f"{key}={value}\n" for key, value in IDENTITY.installed_hashes(release).items()))
        plan = root / "plan.json"
        plan.write_text('{"schema":"fixture-plan"}')
        for name, values in units.items():
            fragment = root / name
            fragment.write_text("[Service]\nUser=fixture\n")
            values.update(LoadState="loaded", NeedDaemonReload="no", FragmentPath=str(fragment),
                MainPID="0", Environment="VECTORWARP_REQUIRED_RADAR_PLAN=" + str(plan))
        document = {"revision": IDENTITY.file_hash(config), "radarPlan": {"qualification": "matched"},
            "causalFunnel": {"enabled": False, "epoch_id": "historical-disabled-prefix"},
            "recordingPolicies": {"trigger": {"enabled": True}, "retention": {"minimumFreeGb": 5}}}
        return release, config, node, units, plan, document

    def test_packaged_offline_receipt_binds_projected_cohort_without_selecting_it(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            release, config, node, units, plan, document = self.packaged_fixture(root)
            staged = root / "staged"
            shutil.copytree(release, staged)
            staged_config, staged_plan = root / "staged.yml", root / "staged-plan.json"
            shutil.copy2(config, staged_config)
            shutil.copy2(plan, staged_plan)
            (staged / "bin/libblah2-capture-core.so.1").write_text("exact capture module")
            with patch.object(IDENTITY, "service_units", return_value=units), \
                    patch.object(IDENTITY, "packaged_configuration", return_value=document) as reader:
                receipt = IDENTITY.packaged_preflight(staged, staged_config, staged_plan, release, config, plan)
            self.assertEqual(receipt["scope"], "staged-offline")
            self.assertFalse(receipt["runtimeAcceptance"])
            self.assertEqual(receipt["artifactSha256"], IDENTITY.artifact_hash(staged))
            self.assertEqual(receipt["configSha256"], IDENTITY.file_hash(staged_config))
            self.assertEqual(receipt["radarPlanSha256"], IDENTITY.file_hash(staged_plan))
            self.assertEqual(receipt["executables"][IDENTITY.UNITS[0]]["sha256"], IDENTITY.file_hash(node))
            self.assertIn("libblah2-capture-core.so.1", receipt["nativeFiles"])
            self.assertEqual(receipt["causalFunnel"]["mode"], "disabled")
            self.assertTrue(receipt["recordingPolicies"]["trigger"]["enabled"])
            self.assertEqual(reader.call_args.args[1:4], (staged, staged_config, staged_plan))
            self.assertEqual(receipt["effectiveUnitSha256"], IDENTITY.json_hash(IDENTITY.unit_plan_identity(units)))
            self.assertIn(str(release), units[IDENTITY.UNITS[0]]["WorkingDirectory"])

    def test_packaged_preflight_rejects_running_stale_unpinned_or_drifting_inputs(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            release, config, node, units, plan, document = self.packaged_fixture(root)
            for key, value, error in (("ActiveState", "active", "stopped"),
                    ("MainPID", "1", "stopped"), ("LoadState", "masked", "loaded"),
                    ("NeedDaemonReload", "yes", "daemon-reload"),
                    ("Environment", "", "exact required radar plan")):
                changed = copy.deepcopy(units)
                changed[IDENTITY.UNITS[1]][key] = value
                with self.subTest(key=key), patch.object(IDENTITY, "service_units", return_value=changed), \
                        self.assertRaisesRegex(ValueError, error):
                    IDENTITY.packaged_preflight(release, config, plan)
            for target in (config, plan, release / "api/server.js", node, Path(units[IDENTITY.UNITS[0]]["FragmentPath"])):
                original = target.read_bytes()
                def mutate(*args):
                    target.write_bytes(original + b"changed")
                    return document
                with self.subTest(target=target.name), patch.object(IDENTITY, "service_units", return_value=units), \
                        patch.object(IDENTITY, "packaged_configuration", side_effect=mutate), \
                        self.assertRaisesRegex(ValueError, "identity.*changed"):
                    IDENTITY.packaged_preflight(release, config, plan)
                target.write_bytes(original)
            with patch.object(IDENTITY, "service_units", return_value=units), \
                    patch.object(IDENTITY, "packaged_configuration", return_value={**document, "revision": "wrong"}), \
                    self.assertRaisesRegex(ValueError, "revision differs"):
                IDENTITY.packaged_preflight(release, config, plan)
            (release / "bin/blah2").write_text("other cohort")
            with patch.object(IDENTITY, "service_units", return_value=units), \
                    self.assertRaisesRegex(ValueError, "declared artifact hash"):
                IDENTITY.packaged_preflight(release, config, plan)

    def test_causal_namespace_rejects_historical_reused_nonempty_and_aliased_prefixes(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            epoch = "capture-5923dcc1-f4df-48b0-9806-58c176f9a8c0"
            directory = root / epoch
            options = {"enabled": True, "epoch_id": epoch, "path": str(directory)}
            receipt = IDENTITY.causal_namespace(options)
            self.assertEqual(receipt["mode"], "new-empty")
            self.assertTrue(receipt["createAfterPreflight"])
            self.assertFalse(directory.exists(), "offline preflight must not create capture directories")
            with self.assertRaisesRegex(ValueError, "UUIDv4"):
                IDENTITY.causal_namespace({**options, "epoch_id": "historical-capture"})
            history = root / (epoch + ".manifest.json")
            history.write_text("retained immutable history")
            with self.assertRaisesRegex(ValueError, "historical prefix"):
                IDENTITY.causal_namespace(options)
            history.unlink()
            directory.mkdir()
            with self.assertRaisesRegex(ValueError, "already exists"):
                IDENTITY.causal_namespace(options)
            (directory / "records.jsonl").write_text("retained data")
            with self.assertRaisesRegex(ValueError, "already exists"):
                IDENTITY.causal_namespace(options)
            alias = root / "alias"
            alias.symlink_to(directory)
            with self.assertRaisesRegex(ValueError, "epoch-named"):
                IDENTITY.causal_namespace({**options, "path": str(alias)})
            with self.assertRaisesRegex(ValueError, "boolean"):
                IDENTITY.causal_namespace({"enabled": "false"})
            with self.assertRaisesRegex(ValueError, "UUIDv4"):
                IDENTITY.causal_namespace({"enabled": False, "api_ingest_enabled": True})

    def test_effective_unit_identity_excludes_process_counters_but_pins_dropins(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            _, _, _, units, _, _ = self.packaged_fixture(root)
            units[IDENTITY.UNITS[0]]["After"] = "network-online.target sysinit.target system.slice"
            units[IDENTITY.UNITS[0]]["ExecStart"] = units[IDENTITY.UNITS[0]]["ExecStart"].replace(
                "pid=0", "start_time=[old start] ; stop_time=[old stop] ; pid=0 ; code=exited ; status=1/FAILURE")
            first = IDENTITY.unit_plan_identity(units)
            changed = copy.deepcopy(units)
            changed[IDENTITY.UNITS[0]].update(MainPID="123", NRestarts="3", ActiveState="active")
            changed[IDENTITY.UNITS[0]]["ExecStart"] = changed[IDENTITY.UNITS[0]]["ExecStart"].replace(
                "start_time=[old start] ; stop_time=[old stop] ; pid=0 ; code=exited ; status=1/FAILURE",
                "start_time=[n/a] ; stop_time=[n/a] ; pid=123 ; code=(null) ; status=0/0")
            changed[IDENTITY.UNITS[0]]["After"] = "system.slice network-online.target sysinit.target"
            self.assertEqual(first, IDENTITY.unit_plan_identity(changed))
            changed[IDENTITY.UNITS[0]]["After"] += " different.service"
            self.assertNotEqual(first, IDENTITY.unit_plan_identity(changed))
            changed[IDENTITY.UNITS[0]]["After"] = units[IDENTITY.UNITS[0]]["After"]
            dropin = root / "policy.conf"
            dropin.write_text("[Service]\nEnvironment=CAPTURE_POLICY=reviewed\n")
            changed[IDENTITY.UNITS[0]]["DropInPaths"] = str(dropin)
            self.assertNotEqual(first, IDENTITY.unit_plan_identity(changed))

    def test_packaged_startup_hashes_external_helpers_and_projected_candidate_scripts(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            release, _, node, units, _, _ = self.packaged_fixture(root)
            helper = root / "external-check.py"
            helper.write_text("external helper")
            script = release / "api/receiver-check.js"
            script.write_text("old candidate check")
            staged = root / "staged"
            shutil.copytree(release, staged)
            (staged / "api/receiver-check.js").write_text("reviewed staged candidate check")
            units[IDENTITY.UNITS[1]]["ExecCondition"] = (
                f"{{ path={node} ; argv[]={node} {script} {helper} ; ignore_errors=no ; pid=0 ; }}")
            hashes = IDENTITY.startup_files(units, release, staged)
            self.assertEqual(hashes[str(helper)], IDENTITY.file_hash(helper))
            self.assertEqual(hashes[str(staged / "api/receiver-check.js")],
                             IDENTITY.file_hash(staged / "api/receiver-check.js"))
            self.assertNotIn(str(script), hashes)
            helper.write_text("changed helper")
            self.assertNotEqual(hashes, IDENTITY.startup_files(units, release, staged))
            units[IDENTITY.UNITS[1]]["ExecCondition"] = "unparseable startup hook"
            with self.assertRaisesRegex(ValueError, "unverifiable"):
                IDENTITY.startup_files(units, release, staged)
            with self.assertRaisesRegex(ValueError, "unverifiable"):
                IDENTITY.unit_plan_identity(units)

    def test_packaged_default_activation_selector_cannot_change_during_preflight(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            release, config, _, units, plan, document = self.packaged_fixture(root)
            other = root / "other"
            shutil.copytree(release, other)
            selector = root / "current"
            selector.symlink_to(release)
            def switch(*args):
                selector.unlink()
                selector.symlink_to(other)
                return document
            with patch.object(IDENTITY, "service_units", return_value=units), \
                    patch.object(IDENTITY, "packaged_configuration", side_effect=switch), \
                    self.assertRaisesRegex(ValueError, "identity.*changed"):
                IDENTITY.packaged_preflight(selector, config, plan)


if __name__ == "__main__":
    unittest.main()
