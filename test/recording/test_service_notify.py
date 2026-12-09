#!/usr/bin/env python3
"""Verify zero-dependency sd_notify (NOTIFY_SOCKET) delivery and no-op safety in blah2."""
import argparse
import importlib.util
import json
import os
from pathlib import Path
import signal
import socket
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[2]
_REPLAY_SPEC = importlib.util.spec_from_file_location(
    "processor_replay_test", ROOT / "test/recording/processor_replay_test.py"
)
REPLAY = importlib.util.module_from_spec(_REPLAY_SPEC)
_REPLAY_SPEC.loader.exec_module(REPLAY)


def run_case(binary, env_override, loop=False, wait_watchdog=False):
    with tempfile.TemporaryDirectory(prefix="vw-notify-") as tmp:
        tmp_path = Path(tmp)
        iq_path = tmp_path / "sample.blah2iq"
        cfg_path = tmp_path / "config.yml"
        REPLAY.write_blah2iq(iq_path, 2, 2000000, 204640000, frames=3)
        sinks = REPLAY.SinkGroup()
        status = REPLAY.StatusServer()
        sinks.start()
        status.start()
        sock = None
        sock_path = env_override.get("NOTIFY_SOCKET")
        proc = None
        try:
            cfg = REPLAY.config("Usrp", 2, iq_path, status.port, sinks.ports(), loop=loop)
            cfg_path.write_text(json.dumps(cfg))
            env = REPLAY.replay_env()
            env.pop("NOTIFY_SOCKET", None)
            for k, v in env_override.items():
                if v is None:
                    env.pop(k, None)
                else:
                    env[k] = v

            if wait_watchdog and sock_path:
                sock = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
                sock.bind(sock_path)
                sock.settimeout(0.25)

            proc = subprocess.Popen(
                [str(binary), "-c", str(cfg_path)],
                env=env,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
            )
            messages = []
            if wait_watchdog:
                deadline = time.monotonic() + 12.0
                ready_at = None
                watchdog_at = None
                while time.monotonic() < deadline:
                    if proc.poll() is not None:
                        break
                    try:
                        data = sock.recv(4096)
                        messages.append(data)
                        if data == b"READY=1" and ready_at is None:
                            ready_at = time.monotonic()
                        if data == b"WATCHDOG=1" and watchdog_at is None:
                            watchdog_at = time.monotonic()
                            break
                    except socket.timeout:
                        pass
                proc.send_signal(signal.SIGTERM)
                stdout, stderr = proc.communicate(timeout=10)
                assert proc.returncode == 0, f"SIGTERM exit {proc.returncode}: {stderr}"
                assert b"READY=1" in messages, f"Missing READY=1 datagram; got {messages}"
                assert b"WATCHDOG=1" in messages, f"Missing WATCHDOG=1 datagram; got {messages}"
                assert watchdog_at is not None and ready_at is not None
                assert 4.0 <= (watchdog_at - ready_at) <= 9.0, (
                    f"WATCHDOG=1 interval out of expected 5s cadence: {watchdog_at - ready_at:.2f}s"
                )
            else:
                deadline = time.monotonic() + 15.0
                while time.monotonic() < deadline:
                    if proc.poll() is not None or REPLAY.SESSION.completed_status(status.snapshot()):
                        break
                    time.sleep(0.05)
                if proc.poll() is None:
                    proc.send_signal(signal.SIGTERM)
                stdout, stderr = proc.communicate(timeout=10)
                assert proc.returncode == 0, f"Case {env_override} failed ({proc.returncode}): {stderr}"
            return messages
        finally:
            if proc is not None and proc.poll() is None:
                proc.kill()
                proc.wait(timeout=5)
            if sock is not None:
                sock.close()
            if wait_watchdog and sock_path and os.path.exists(sock_path):
                os.unlink(sock_path)
            sinks.close()
            status.close()


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--binary", default=str(ROOT / "bin/blah2"))
    args = parser.parse_args()
    binary = Path(args.binary).resolve()
    assert binary.is_file(), f"Missing binary: {binary}"

    # 1) Real AF_UNIX SOCK_DGRAM delivery (short path for macOS 104-byte sun_path limit)
    sock_path = f"/tmp/vw-notify-{os.getpid()}.sock"
    if os.path.exists(sock_path):
        os.unlink(sock_path)
    msgs = run_case(binary, {"NOTIFY_SOCKET": sock_path}, loop=True, wait_watchdog=True)
    print(f"PASS real NOTIFY_SOCKET delivery: {[m.decode() for m in msgs]}")

    # 2) Clean no-op edge cases
    for label, env_val in [
        ("unset", None),
        ("empty", ""),
        ("missing-path", "/tmp/vw-nonexistent-notify-socket-xyz"),
        ("relative-path", "relative/notify.sock"),
        ("overlong-path", "/" + ("a" * 120)),
    ]:
        run_case(binary, {"NOTIFY_SOCKET": env_val}, loop=False, wait_watchdog=False)
        print(f"PASS no-op edge case: {label}")

    print("ALL service notify tests passed.")


if __name__ == "__main__":
    main()
