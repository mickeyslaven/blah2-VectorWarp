#!/usr/bin/env python3
"""End-to-end live binary test for NetworkIQ (blah2 + blah2-iq-send) with zero RF hardware."""
import argparse
import http.server
import json
from pathlib import Path
import platform
import socket
import subprocess
import sys
import tempfile
import threading
import time

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "test/recording"))
from processor_replay_test import PORT_NAMES, config as replay_config, write_blah2iq  # noqa: E402


def free_port():
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def check_core_does_not_link_libzmq(binary: Path):
    cmd = ["otool", "-L", str(binary)] if platform.system() == "Darwin" else ["ldd", str(binary)]
    output = subprocess.check_output(cmd, text=True)
    if "libzmq" in output:
        raise AssertionError(f"Core blah2 must not link libzmq directly:\n{output}")


def check_receiver_status(binary: Path):
    report = json.loads(subprocess.check_output([str(binary), "--receiver-status"], text=True))
    by_name = {item["receiver"]: item for item in report.get("receivers", [])}
    net = by_name.get("NetworkIQ")
    if not net or not net.get("compiled") or not net.get("moduleLoadable"):
        raise AssertionError(f"NetworkIQ must be compiled and moduleLoadable: {report}")


def check_sender_usage(sender: Path):
    proc = subprocess.run([str(sender)], text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=15)
    if proc.returncode == 0 or "Usage:" not in proc.stdout:
        raise AssertionError(f"Expected blah2-iq-send usage failure, got rc={proc.returncode}: {proc.stdout!r}")


class TelemetryCollector:
    """Minimal loopback HTTP + TCP collector matching blah2's output sockets."""

    def __init__(self):
        self.lock = threading.Lock()
        self.statuses = []
        self.frames = 0
        self.stop_event = threading.Event()
        collector = self

        class Handler(http.server.BaseHTTPRequestHandler):
            def do_POST(self):
                length = int(self.headers.get("Content-Length", "0"))
                body = self.rfile.read(length)
                if self.path == "/api/processor/status":
                    try:
                        parsed = json.loads(body.decode("utf-8"))
                        with collector.lock:
                            collector.statuses.append(parsed)
                    except ValueError:
                        pass
                self.send_response(200)
                self.end_headers()
                self.wfile.write(b"{}")

            def do_GET(self):
                self.send_response(200)
                self.end_headers()
                self.wfile.write(b'{"recording":false,"revision":0}')

            def log_message(self, *_args):
                pass

        self.http = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        self.api_port = self.http.server_address[1]
        self.http_thread = threading.Thread(target=self.http.serve_forever, daemon=True)
        self.http_thread.start()

        self.tcp_sockets = []
        self.tcp_ports = {}
        self.tcp_threads = []
        for name in PORT_NAMES:
            sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            sock.bind(("127.0.0.1", 0))
            sock.listen(4)
            sock.settimeout(0.2)
            self.tcp_sockets.append(sock)
            self.tcp_ports[name] = sock.getsockname()[1]
            t = threading.Thread(target=self._accept_loop, args=(sock, name), daemon=True)
            t.start()
            self.tcp_threads.append(t)

    def _accept_loop(self, sock, name):
        while not self.stop_event.is_set():
            try:
                conn, _ = sock.accept()
            except socket.timeout:
                continue
            except OSError:
                break
            conn.settimeout(0.2)
            buf = ""
            decoder = json.JSONDecoder()
            with conn:
                while not self.stop_event.is_set():
                    try:
                        chunk = conn.recv(65536)
                        if not chunk:
                            break
                        if name == "timestamp":
                            buf += chunk.decode("utf-8", errors="replace")
                            pos = 0
                            while pos < len(buf):
                                while pos < len(buf) and buf[pos].isspace():
                                    pos += 1
                                if pos >= len(buf):
                                    break
                                try:
                                    obj, end = decoder.raw_decode(buf, pos)
                                except json.JSONDecodeError:
                                    break
                                if isinstance(obj, dict) and "timestamp" in obj:
                                    with self.lock:
                                        self.frames += 1
                                pos = end
                            if pos:
                                buf = buf[pos:]
                    except socket.timeout:
                        continue
                    except OSError:
                        break

    def wait_status(self, predicate, description, timeout=20.0):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            with self.lock:
                for item in reversed(self.statuses):
                    if predicate(item):
                        return item
            time.sleep(0.1)
        with self.lock:
            tail = self.statuses[-3:]
        raise AssertionError(f"Timed out waiting for {description}; last statuses={tail}")

    def wait_frames(self, minimum=1, timeout=20.0):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            with self.lock:
                if self.frames >= minimum:
                    return self.frames
            time.sleep(0.1)
        raise AssertionError(f"Timed out waiting for >= {minimum} live radar frames; got {self.frames}")

    def close(self):
        self.stop_event.set()
        self.http.shutdown()
        self.http.server_close()
        for sock in self.tcp_sockets:
            try:
                sock.close()
            except OSError:
                pass


def build_config(replay_file: Path, ports: dict, api_port: int, endpoint: str):
    cfg = replay_config("NetworkIQ", 2, replay_file, api_port, ports)
    cfg["capture"]["device"]["endpoint"] = endpoint
    cfg["capture"]["replay"]["state"] = False
    cfg["capture"]["replay"]["loop"] = False
    cfg["capture"]["replay"]["file"] = ""
    return cfg


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", type=Path, required=True)
    parser.add_argument("--sender", type=Path, required=True)
    args = parser.parse_args()
    binary = args.binary.resolve()
    sender = args.sender.resolve()

    check_core_does_not_link_libzmq(binary)
    check_receiver_status(binary)
    check_sender_usage(sender)

    fs, fc = 2000000, 204640000
    with tempfile.TemporaryDirectory(prefix="vectorwarp-networkiq-live-") as tmp_str:
        tmp = Path(tmp_str)
        replay_file = tmp / "fixture.blah2iq"
        # 50 * 0.02s = 1.0s continuous IQ (50 CPIs at cpi=0.02s) before loop epoch rewind.
        write_blah2iq(replay_file, 2, fs, fc, frames=50)

        # 1) Live waiting -> vwiq:// streaming -> frames -> disconnect -> waiting.
        collector = TelemetryCollector()
        zmq_port = free_port()
        endpoint = f"vwiq://127.0.0.1:{zmq_port}/ciprove"
        cfg_path = tmp / "receiver.yml"
        cfg_path.write_text(json.dumps(build_config(replay_file, collector.tcp_ports, collector.api_port, endpoint)))
        sender_cfg = tmp / "sender.yml"
        sender_cfg.write_text(json.dumps({
            "capture": {
                "fs": fs,
                "fc": fc,
                "device": {"type": "Usrp"},
                "replay": {"state": True, "file": str(replay_file), "loop": True},
            }
        }))
        proc = subprocess.Popen([str(binary), "--config", str(cfg_path)],
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        sender_proc = None
        try:
            waiting = collector.wait_status(
                lambda s: s.get("receiver") == "NetworkIQ" and s.get("state") == "live"
                and isinstance(s.get("receiverHealth"), dict)
                and s["receiverHealth"].get("receiving") is False,
                "initial NetworkIQ waiting status",
            )
            assert waiting["receiverHealth"]["format"] == "vwiq", waiting
            assert waiting["receiverHealth"]["station"] == "ciprove", waiting

            sender_proc = subprocess.Popen(
                [str(sender), str(sender_cfg), endpoint],
                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
            )
            streaming = collector.wait_status(
                lambda s: s.get("receiver") == "NetworkIQ" and s.get("state") == "live"
                and isinstance(s.get("receiverHealth"), dict)
                and s["receiverHealth"].get("receiving") is True,
                "live NetworkIQ receiving status",
            )
            # Replay-mode blah2-iq-send sets flags=0 (no RF hardware clock continuity).
            assert streaming["receiverHealth"]["timing"] == "unverified", streaming
            frames = collector.wait_frames(minimum=1, timeout=20.0)
            assert frames >= 1

            sender_proc.terminate()
            sender_proc.wait(timeout=10)
            sender_proc = None

            collector.wait_status(
                lambda s: s.get("receiver") == "NetworkIQ" and s.get("state") == "live"
                and isinstance(s.get("receiverHealth"), dict)
                and s["receiverHealth"].get("receiving") is False
                and s["receiverHealth"].get("discontinuities", 0) >= 1,
                "post-disconnect waiting status",
            )
        finally:
            if sender_proc is not None and sender_proc.poll() is None:
                sender_proc.kill()
                sender_proc.wait(timeout=5)
            proc.terminate()
            try:
                proc.wait(timeout=10)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait(timeout=5)
            collector.close()

        # 2) Port-busy failure must report processor state=='error' cleanly.
        busy_collector = TelemetryCollector()
        blocker = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        blocker.bind(("127.0.0.1", 0))
        blocker.listen(1)
        busy_port = blocker.getsockname()[1]
        busy_cfg = tmp / "busy.yml"
        busy_cfg.write_text(json.dumps(build_config(
            replay_file, busy_collector.tcp_ports, busy_collector.api_port, f"gnuradio://127.0.0.1:{busy_port}"
        )))
        busy_proc = subprocess.Popen([str(binary), "--config", str(busy_cfg)],
                                     stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        try:
            err_status = busy_collector.wait_status(
                lambda s: s.get("receiver") == "NetworkIQ" and s.get("state") == "error"
                and "port busy" in s.get("error", "").lower(),
                "NetworkIQ port-busy error status",
            )
            assert "port busy" in err_status["error"].lower(), err_status
        finally:
            blocker.close()
            if busy_proc.poll() is None:
                busy_proc.terminate()
                try:
                    busy_proc.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    busy_proc.kill()
                    busy_proc.wait(timeout=5)
            busy_collector.close()

    print(json.dumps({"passed": True, "receiver": "NetworkIQ", "liveFrames": frames}))


if __name__ == "__main__":
    main()
