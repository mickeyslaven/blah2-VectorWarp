#!/usr/bin/env python3
"""Relocated module faults; no vendor libraries, devices or services are used."""
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile


def main():
    binary, core, fixtures = map(Path, sys.argv[1:4])
    cr8_compiled_binary = Path(sys.argv[4]) if len(sys.argv) > 4 else None
    fixtures = fixtures.resolve()
    cases = 0
    with tempfile.TemporaryDirectory(prefix="vectorwarp-receiver-modules-") as temporary:
        root = Path(temporary)
        def run(name, mode="load", module=None, expected=42):
            nonlocal cases
            directory = root / name
            directory.mkdir()
            executable = directory / "testReceiverModule"
            shutil.copy2(binary, executable)
            # Preserve the SONAME, but intentionally omit all vendor SDKs.
            shutil.copy2(core, directory / "libblah2-capture-core.so.1")
            if module == "malformed":
                (directory / "blah2-receiver-usrp.so").write_bytes(b"not an ELF module")
            elif module:
                filename = "blah2-receiver-rspduo.so" if mode in ("rspduo-legacy", "rspduo-health") else "blah2-receiver-usrp.so"
                shutil.copy2(fixtures / (module + ".so"), directory / filename)
            # Loading a selected USRP must not eagerly load the other adapter.
            shutil.copy2(fixtures / "hackrf.so", directory / "blah2-receiver-hackrf.so")
            event_file = directory / "events"
            env = dict(os.environ, BLAH2_RECEIVER_TEST_EVENTS=str(event_file))
            env.pop("LD_LIBRARY_PATH", None)
            result = subprocess.run([str(executable), mode], cwd=directory,
                                    env=env, text=True, capture_output=True, timeout=10)
            assert result.returncode == expected, (name, result.returncode, result.stdout, result.stderr)
            events = event_file.read_text().splitlines() if event_file.exists() else []
            if mode != "status" and module != "hackrf":
                assert not any(event.startswith("HackRF:") for event in events), (name, events)
            cases += 1
            return result.stdout, events

        text, events = run("valid", module="valid", expected=0)
        assert events == ["Usrp:" + step for step in (
            "loaded", "created", "started", "processed", "stopped", "destroyed", "unloaded")], events
        assert "shared IQ interface passed" in text
        text, events = run("rspduo-legacy", mode="rspduo-legacy", module="rspduoLegacy", expected=0)
        assert events == ["RspDuo:" + step for step in (
            "loaded", "created", "started", "processed", "stopped", "destroyed", "unloaded")], events
        assert "shared IQ interface passed" in text
        text, events = run("rspduo-health", mode="rspduo-health", module="rspduoHealth", expected=0)
        assert events == ["RspDuo:" + step for step in (
            "loaded", "created", "started", "processed", "stopped", "destroyed", "unloaded")], events
        assert "shared IQ interface passed" in text
        text, events = run("missing")
        assert "could not load" in text and "No other receiver was selected" in text and not events
        text, events = run("malformed", module="malformed")
        assert "could not load" in text and not events
        text, events = run("no-entry", module="libreceiver-fixture-runtime")
        assert "no supported factory entry point" in text
        assert events == ["runtime:loaded", "runtime:unloaded"]
        text, events = run("bad-abi", module="badAbi")
        assert "ABI/cohort mismatch" in text and events == ["Usrp:loaded", "Usrp:unloaded"]
        text, events = run("bad-cohort", module="badCohort")
        assert "ABI/cohort mismatch" in text and events == ["Usrp:loaded", "Usrp:unloaded"]
        text, events = run("wrong-receiver", module="hackrf")
        assert "ABI/cohort mismatch" in text  # Refuse even a valid sibling adapter.
        text, events = run("factory-error", module="createError")
        assert "fixture creation refused" in text and events == ["Usrp:loaded", "Usrp:unloaded"]
        text, events = run("runtime-missing", module="missingRuntime")
        assert "receiver-fixture-runtime" in text and "could not load" in text and not events
        text, events = run("unknown", mode="unknown", module="valid")
        assert "Unknown receiver type" in text and not events
        text, events = run("invalid-config", mode="invalid-config", module="valid")
        assert "Invalid receiver module configuration" in text and not events
        text, events = run("status", mode="status", module="valid", expected=0)
        status = json.loads(text)
        assert status["schema"] == 1 and status["hardwareProbed"] is False
        receivers = {item["receiver"]: item for item in status["receivers"]}
        assert set(receivers) == {"Kraken", "Usrp", "HackRF", "RspDuo", "Cr8", "NetworkIQ"}
        assert receivers["NetworkIQ"]["compiled"] and not receivers["NetworkIQ"]["moduleLoadable"]
        assert receivers["Kraken"] == dict(receiver="Kraken", compiled=True, builtIn=True,
                                          moduleLoadable=True, localBuildable=False, error="")
        assert receivers["Usrp"]["moduleLoadable"] and receivers["HackRF"]["moduleLoadable"]
        assert not receivers["RspDuo"]["moduleLoadable"] and receivers["RspDuo"]["compiled"]
        assert not receivers["Cr8"]["moduleLoadable"] and not receivers["Cr8"]["compiled"]
        assert "Cr8 adapter was not compiled into this build." in receivers["Cr8"]["error"]
        assert "Dragon Labs CR-8 (8 channels) -- experimental support." in receivers["Cr8"]["error"]
        assert "Please contact the VectorWarp developers if you encounter any issues." in receivers["Cr8"]["error"]
        # This fixture contains only compiled sibling modules; no local source
        # kit is staged. Keep every receiver's false capability explicit.
        assert all(receivers[name]["localBuildable"] is False
                   for name in receivers)
        assert all(len(item["error"]) <= 240 and all(32 <= ord(c) <= 126 for c in item["error"])
                   for item in status["receivers"])
        assert all(event.endswith((":loaded", ":unloaded")) for event in events), events

        def local_runtime(name, kind="valid", mode="local-runtime", expected=42):
            nonlocal cases
            directory = root / name
            directory.mkdir()
            executable = directory / "testReceiverModule"
            shutil.copy2(binary, executable)
            shutil.copy2(core, directory / "libblah2-capture-core.so.1")
            module = directory / "adapter.so"
            shutil.copy2(fixtures / "missingRuntime.so", module)
            private = directory / "local-vendor"
            private.mkdir()
            # Mirror the vendor's versioned file with a different ABI SONAME.
            runtime = private / "libreceiver-fixture-runtime.so.3.15"
            if kind not in ("missing", "fifo", "malformed", "symlink"):
                shutil.copy2(fixtures / "libreceiver-fixture-runtime.so", runtime)
                runtime.chmod(0o666 if kind == "writable" else 0o600)
            elif kind == "fifo": os.mkfifo(runtime)
            elif kind == "malformed": runtime.write_bytes(b"not an ELF library")
            elif kind == "symlink": runtime.symlink_to(fixtures / "libreceiver-fixture-runtime.so")
            if kind == "missing-adapter": module.unlink()
            event_file = directory / "events"
            env = dict(os.environ, BLAH2_RECEIVER_TEST_EVENTS=str(event_file))
            env.pop("LD_LIBRARY_PATH", None)
            result = subprocess.run([str(executable), mode, str(module), str(runtime)],
                cwd=directory, env=env, text=True, capture_output=True, timeout=10)
            assert result.returncode == expected, (name, result.returncode, result.stdout, result.stderr)
            events = event_file.read_text().splitlines() if event_file.exists() else []
            cases += 1
            return result.stdout, events

        text, events = local_runtime("local-sdk", expected=0)
        assert events == ["runtime:loaded"] + ["Usrp:" + step for step in (
            "loaded", "created", "started", "processed", "stopped", "destroyed", "unloaded")] + ["runtime:unloaded"], events
        for kind in ("missing", "writable", "fifo", "malformed", "symlink", "missing-adapter"):
            text, events = local_runtime("local-sdk-" + kind, kind=kind)
            assert not events, (kind, events)
        text, events = local_runtime("wrong-owner", mode="wrong-owner")
        assert "trusted owner" in text and not events
        text, events = local_runtime("no-fallback", mode="no-fallback")
        assert "receiver-fixture-runtime" in text and not events

        if cr8_compiled_binary is not None:
            for case_name, stage_missing_dep in (
                ("cr8-compiled-missing-module", False),
                ("cr8-compiled-missing-dependency", True),
            ):
                long_dir = root / case_name / "/".join(["long-relocated-prefix"] * 8)
                long_dir.mkdir(parents=True)
                assert len(str(long_dir)) > 200, len(str(long_dir))
                executable = long_dir / "testReceiverModuleCr8Compiled"
                shutil.copy2(cr8_compiled_binary, executable)
                shutil.copy2(core, long_dir / "libblah2-capture-core.so.1")
                if stage_missing_dep:
                    shutil.copy2(fixtures / "missingRuntime.so", long_dir / "blah2-receiver-cr8.so")
                event_file = long_dir / "events"
                env = dict(os.environ, BLAH2_RECEIVER_TEST_EVENTS=str(event_file))
                env.pop("LD_LIBRARY_PATH", None)
                result = subprocess.run([str(executable), "status"], cwd=long_dir,
                                        env=env, text=True, capture_output=True, timeout=10)
                assert result.returncode == 0, (case_name, result.returncode, result.stdout, result.stderr)
                events = event_file.read_text().splitlines() if event_file.exists() else []
                assert not events, (case_name, events)
                status = json.loads(result.stdout)
                assert status["schema"] == 1 and status["hardwareProbed"] is False
                receivers = {item["receiver"]: item for item in status["receivers"]}
                assert receivers["Cr8"]["compiled"] is True and not receivers["Cr8"]["moduleLoadable"]
                assert "Dragon Labs CR-8 (8 channels) -- experimental support." in receivers["Cr8"]["error"], receivers["Cr8"]
                assert "Please contact the VectorWarp developers if you encounter any issues." in receivers["Cr8"]["error"], receivers["Cr8"]
                assert all(len(item["error"]) <= 240 and all(32 <= ord(c) <= 126 for c in item["error"])
                           for item in status["receivers"])
                cases += 1
    print(f"Receiver module isolation: {cases} relocated ABI/runtime/lifetime/read-only cases passed; no hardware opened.")


if __name__ == "__main__":
    main()
