#!/usr/bin/env python3
import hashlib
from io import BytesIO
from pathlib import Path
import subprocess
import sys
import tarfile
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[2]
SCRIPT = ROOT / "script/package-homebrew-release.py"
COMMIT = "a" * 40
VERSION = "0.1.7"
REVISION = "351"
URL = f"https://github.com/mickeyslaven/blah2-VectorWarp/archive/{COMMIT}.tar.gz"


class HomebrewReleaseTest(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory()
        self.root = Path(self.temporary.name)
        self.archive = self.root / "source.tar.gz"
        self.write_archive()

    def tearDown(self):
        self.temporary.cleanup()

    def write_archive(self, extra=None, extra_data=b"blocked\n"):
        prefix = f"blah2-VectorWarp-{COMMIT}"
        with tarfile.open(self.archive, "w:gz") as archive:
            for name in ("vectorwarp.rb.in", "vectorwarp-heimdall.rb.in"):
                data = (ROOT / "Formula" / name).read_bytes()
                member = tarfile.TarInfo(f"{prefix}/Formula/{name}")
                member.size = len(data)
                archive.addfile(member, BytesIO(data))
            data = b"# source\n"
            member = tarfile.TarInfo(f"{prefix}/README.md")
            member.size = len(data)
            archive.addfile(member, BytesIO(data))
            if extra:
                member = tarfile.TarInfo(f"{prefix}/{extra}")
                member.size = len(extra_data)
                archive.addfile(member, BytesIO(extra_data))

    def command(self, *extra, check=True):
        return subprocess.run([sys.executable, str(SCRIPT), "--source-archive", str(self.archive),
                               "--source-url", URL, "--version", VERSION, "--revision", REVISION, *extra],
                              text=True, capture_output=True, check=check)

    def test_renders_public_formulas_and_receipt(self):
        output = self.root / "tap"
        self.command("--output-tap-dir", str(output))
        checksum = hashlib.sha256(self.archive.read_bytes()).hexdigest()
        app = (output / "Formula/vectorwarp.rb").read_text()
        companion = (output / "Formula/vectorwarp-heimdall.rb").read_text()
        self.assertIn(URL, app)
        self.assertIn(f'sourceCommit: "{COMMIT}"', app)
        self.assertNotIn("@SOURCE_COMMIT@", app)
        self.assertIn(f'version "{VERSION}"', app)
        self.assertIn(f'revision {REVISION}', app)
        self.assertIn(f'version "{VERSION}"', companion)
        self.assertIn(f'sha256 "{checksum}"', app)
        self.assertIn('depends_on "mickeyslaven/vectorwarp/vectorwarp-heimdall"', app)
        self.assertNotIn('depends_on "node@24"', app)
        self.assertIn('depends_on arch: :arm64', app)
        self.assertIn('depends_on arch: :arm64', companion)
        self.assertIn('resource "node-runtime"', app)
        self.assertIn('node-v24.22.1-darwin-arm64.tar.gz', app)
        self.assertIn('89c682593d76cd44233fa53b1563264e7de9cbb189cad169135c5b4fadfbc0a7', app)
        self.assertNotIn('node-v24.22.1-darwin-x64.tar.gz', app)
        self.assertIn('VECTORWARP_MACOS_NODE: opt_libexec/"runtime/node/bin/node"', app)
        self.assertNotIn("vectorwarp/local", app)
        self.assertNotIn("for VectorWarp development", companion)
        manifest = (output / "homebrew-release.json").read_text()
        self.assertIn(COMMIT, manifest)
        self.assertIn(checksum, manifest)

    def test_accepts_the_complete_current_git_archive_layout(self):
        prefix = f"blah2-VectorWarp-{COMMIT}/"
        subprocess.run(["git", "archive", "--format=tar.gz", f"--prefix={prefix}",
                        f"--output={self.archive}", "HEAD"], cwd=ROOT, check=True)
        with tarfile.open(self.archive, "r:gz") as archive:
            result_prefix = f"{prefix}results/"
            self.assertFalse(any(member.name.startswith(result_prefix) for member in archive.getmembers()))
        output = self.root / "current-tree"
        self.command("--output-tap-dir", str(output))
        self.assertTrue((output / "homebrew-release.json").is_file())

    def test_accepts_public_third_party_notices(self):
        self.write_archive("THIRD_PARTY_NOTICES.md", b"# Third-party notices\n")
        output = self.root / "third-party-notices"
        self.command("--output-tap-dir", str(output))
        self.assertTrue((output / "homebrew-release.json").is_file())

    def test_accepts_current_architecture_contract(self):
        self.write_archive("AGENTS.md", (ROOT / "AGENTS.md").read_bytes())
        output = self.root / "architecture-contract"
        self.command("--output-tap-dir", str(output))
        self.assertTrue((output / "homebrew-release.json").is_file())

    def test_accepts_public_runtime_and_tool_sources(self):
        for path in (
            "runtime/vectorwarp-example.service",
            "tools/ReplayInspect.cpp",
        ):
            with self.subTest(path=path):
                self.write_archive(path, b"// public source\n")
                output = self.root / path.split("/", 1)[0]
                self.command("--output-tap-dir", str(output))
                self.assertTrue((output / "homebrew-release.json").is_file())

    def test_public_core_header_is_allowed_without_admitting_private_or_binary_paths(self):
        header = ROOT / "core/GpuReferenceSpectrum.private.h"
        self.write_archive("core/GpuReferenceSpectrum.private.h", header.read_bytes())
        output = self.root / "public-core"
        self.command("--output-tap-dir", str(output))
        self.assertTrue((output / "homebrew-release.json").is_file())
        for forbidden in ("private/core/secret.h", "core/../private/secret.h", "core/candidate.so"):
            with self.subTest(path=forbidden):
                self.write_archive(forbidden)
                result = self.command("--output-tap-dir", str(self.root / "forbidden"), check=False)
                self.assertNotEqual(result.returncode, 0)

    def test_only_the_public_report_relay_service_is_allowed(self):
        output = self.root / "report-relay"
        self.write_archive("services/report-relay/src/index.js", b"export default {};\n")
        self.command("--output-tap-dir", str(output))
        self.assertTrue((output / "homebrew-release.json").is_file())
        for forbidden in (
            "services/other-service/index.js",
            "services/report-relay/.dev.vars",
            "services/report-relay/.env",
            "services/report-relay/.wrangler/state.json",
            "services/report-relay/node_modules/package/index.js",
            "services/report-relay/private/key.txt",
            "services/report-relay/secrets/token.txt",
        ):
            with self.subTest(path=forbidden):
                self.write_archive(forbidden)
                result = self.command("--output-tap-dir", str(self.root / "forbidden-service"), check=False)
                self.assertNotEqual(result.returncode, 0)

    def test_rejects_unpinned_urls_private_members_and_bad_revision(self):
        for bad_url in ("file:///tmp/source.tar.gz", URL.replace("https://", "http://"),
                        URL.replace(COMMIT, "main"), URL + "?x=1"):
            result = self.command("--source-url", bad_url, "--output-tap-dir", str(self.root / "bad"), check=False)
            self.assertNotEqual(result.returncode, 0, bad_url)
        self.write_archive("private/secret.txt")
        result = self.command("--output-tap-dir", str(self.root / "private"), check=False)
        self.assertNotEqual(result.returncode, 0)
        self.write_archive("results/operational-telemetry.json", b'{"lat":40.0,"lon":-80.0}\n')
        result = self.command("--output-tap-dir", str(self.root / "results"), check=False)
        self.assertNotEqual(result.returncode, 0)
        result = self.command("--revision", "0", "--output-tap-dir", str(self.root / "revision"), check=False)
        self.assertNotEqual(result.returncode, 0)


if __name__ == "__main__":
    unittest.main()
