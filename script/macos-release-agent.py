#!/usr/bin/env python3
"""Deterministic local Mac release worker; run from launchd, never GitHub Actions.

Complete explicitly promoted, soaked Linux drafts using reviewed Mac runtimes.
Signing and publication require current exact-source CI and signing-job evidence.
"""
import argparse
import errno
import fcntl
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import re
import runpy
import shutil
import socket
import subprocess
import sys
import tempfile
import urllib.error
import urllib.request

ROOT = Path(__file__).resolve().parents[1]
REPO = "mickeyslaven/blah2-VectorWarp"
BASE_URL = "https://mickeyslaven.github.io/blah2-VectorWarp/"
MIN_VERSION = (0, 1, 9)
ARCHES = ("arm64", "x86_64")
RELEASE_ASSETS = ("macos-release.json",)


def command(*args, cwd=None, capture=True, timeout=None):
    result = subprocess.run([str(item) for item in args], cwd=cwd, text=True,
                            capture_output=capture, check=True, timeout=timeout)
    return result.stdout.strip() if capture else ""


def json_command(*args, cwd=None):
    return json.loads(command(*args, cwd=cwd))


def digest(path):
    value = hashlib.sha256()
    with Path(path).open("rb") as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            value.update(block)
    return value.hexdigest()


def version(tag):
    match = re.fullmatch(r"v([0-9]+)\.([0-9]+)\.([0-9]+)", tag)
    return tuple(map(int, match.groups())) if match else None


def choose_release(releases):
    candidates = [entry for entry in releases if version(entry.get("tagName", "")) and
                  version(entry["tagName"]) > MIN_VERSION and not entry.get("isPrerelease")]
    return max(candidates, key=lambda entry: version(entry["tagName"])) if candidates else None


def reviewed_runs(tag, commit):
    gate = runpy.run_path(str(ROOT / "script/verify-release-ci.py"))
    gate['collect'](commit)
    try:
        mac = gate['collect'](commit, workflows=('macos-standalone.yml',), branch=tag)['workflows'][0]
    except ValueError as error:
        if f"no {tag} run for exact source" not in str(error):
            raise
        mac = gate['collect'](commit, workflows=('macos-standalone.yml',), branch='main')['workflows'][0]
    signed = gate['collect'](commit, workflows=('release-packages.yml',), branch=tag)['workflows'][0]
    jobs = json_command('gh', 'api', f"repos/{REPO}/actions/runs/{signed['runId']}/"
                        f"attempts/{signed['runAttempt']}/jobs?per_page=100")
    gate['require'](jobs.get('total_count') == len(jobs.get('jobs', [])) and sum(
        job.get('name') == 'Sign RPMs and create reviewable draft release' and
        job.get('status') == 'completed' and job.get('conclusion') == 'success' and
        job.get('head_sha') == commit and job.get('run_id') == signed['runId']
        for job in jobs.get('jobs', [])) == 1,
        'explicit soaked signing job is missing, skipped or incomplete')
    return {'linux_run': signed['runId'], 'mac_run': mac['runId']}


def config(path):
    value = json.loads(Path(path).read_text())
    required = {"checkout", "cache", "recipient_key", "recipient_certificate",
                "input_manifest", "current_notices", "application_identity",
                "installer_identity", "team_id", "notary_profile"}
    optional = {"public_sources", "auto_dispatch_downstream"}
    if (not required <= set(value) or set(value) - required - optional or
            value["team_id"] != "DJGHPX8T7R"):
        raise ValueError("invalid local agent configuration")
    if "auto_dispatch_downstream" in value and not isinstance(value["auto_dispatch_downstream"], bool):
        raise ValueError("auto_dispatch_downstream must be a boolean")
    for name in required - {"application_identity", "installer_identity", "team_id", "notary_profile", "input_manifest"}:
        value[name] = Path(value[name]).expanduser().resolve()
    # Preserve the final component: the review reader rejects symlinks.
    value["input_manifest"] = Path(value["input_manifest"]).expanduser().absolute()
    if "public_sources" in value:
        value["public_sources"] = Path(value["public_sources"]).expanduser().resolve()
    if not value["recipient_key"].is_file() or value["recipient_key"].stat().st_mode & 0o077:
        raise ValueError("recipient private key is missing or not owner-only")
    return value


def notify(message):
    body = message[:180].replace("\n", " ")
    subprocess.run(["osascript", "-e", "display notification " + json.dumps(body) +
                    ' with title "VectorWarp Mac release"'], capture_output=True)


def state_file(cache, tag):
    root = cache / tag
    root.mkdir(parents=True, exist_ok=True)
    return root / "state.json"


def read_state(path, commit):
    if path.exists():
        data = json.loads(path.read_text())
        if data.get("commit") != commit:
            raise ValueError("local release state belongs to another commit")
        return data
    return {"commit": commit, "stage": "new"}


def save_state(path, data):
    path.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.NamedTemporaryFile(mode="w", dir=path.parent, prefix=".state-",
                                     delete=False) as stream:
        temporary = Path(stream.name)
        os.chmod(temporary, 0o600)
        json.dump(data, stream, sort_keys=True, indent=2)
        stream.write("\n")
    os.replace(temporary, path)


def health_file(config_path):
    return Path(config_path).parent / "health.json"


def read_health(path):
    if not path.exists():
        return {}
    data = json.loads(path.read_text())
    if not isinstance(data, dict):
        raise ValueError("local release health state is invalid")
    return data


def error_detail(error):
    """Return diagnostic text for classification; callers must redact it for display."""
    if isinstance(error, (subprocess.CalledProcessError, subprocess.TimeoutExpired)):
        value = error.stderr or getattr(error, "stdout", None) or error.output or "command failed"
    elif isinstance(error, urllib.error.URLError):
        value = str(error.reason)
    else:
        value = str(error)
    if isinstance(value, bytes):
        value = value.decode("utf-8", "replace")
    return " ".join(value.split())


def operation_label(error):
    command = getattr(error, "cmd", None)
    if not isinstance(command, (list, tuple)) or not command:
        return "command"
    parts = [Path(str(item)).name if index == 0 else str(item)
             for index, item in enumerate(command[:2])]
    return " ".join(parts)


def error_text(error):
    """Return bounded diagnostics without command lines or URL credentials."""
    value = error_detail(error)
    value = re.sub(r"\b[a-z][a-z0-9+.-]*://\S+", "<URL>", value, flags=re.IGNORECASE)
    if value == "command failed":
        value += " (" + operation_label(error) + ")"
    return " ".join(value.split())[:300]


def is_network_command(command):
    if not isinstance(command, (list, tuple)) or not command:
        return False
    executable = Path(str(command[0])).name
    return (executable in {"git", "gh"} or
            executable == "xcrun" and len(command) > 1 and command[1] == "notarytool")


def is_transient_network_error(error):
    text = error_detail(error).lower()
    if (re.search(r"\b(?:401|403)\b", text) or
            any(word in text for word in ("authentication", "permission denied",
                                         "unauthorized", "forbidden", "bad credentials"))):
        return False
    if isinstance(error, subprocess.TimeoutExpired):
        return is_network_command(error.cmd)
    if isinstance(error, urllib.error.URLError):
        reason = error.reason
        if isinstance(reason, (TimeoutError, socket.timeout)):
            return True
        if isinstance(reason, OSError):
            return (reason.errno in NETWORK_ERRNOS or
                    isinstance(reason, socket.gaierror) and reason.errno in GAI_ERRNOS)
        return False
    if isinstance(error, socket.gaierror):
        return error.errno in GAI_ERRNOS
    if isinstance(error, OSError) and not isinstance(error, subprocess.CalledProcessError):
        return error.errno in NETWORK_ERRNOS
    return (isinstance(error, subprocess.CalledProcessError) and
            is_network_command(error.cmd) and
            any(signal in text for signal in NETWORK_SIGNALS))


NETWORK_ERRNOS = {errno.ETIMEDOUT, errno.ECONNRESET, errno.ENETUNREACH, errno.EHOSTUNREACH}
GAI_ERRNOS = {getattr(socket, "EAI_AGAIN", None), getattr(socket, "EAI_NONAME", None)} - {None}
NETWORK_SIGNALS = ("i/o timeout", "connection timed out", "connection timeout",
                   "network is unreachable", "host is unreachable", "connection reset",
                   "temporary failure in name resolution", "could not resolve host",
                   "name or service not known", "nodename nor servname", "no route to host",
                   "operation timed out")


def release_list():
    return json_command("gh", "release", "list", "--limit", "100", "--json",
                        "tagName,isDraft,isPrerelease")


def release_detail(tag):
    return json_command("gh", "release", "view", tag, "--json",
                        "tagName,isDraft,isPrerelease,assets")


def trusted_tag(checkout, tag):
    command("git", "-C", checkout, "fetch", "--no-tags", "origin", "main",
            "refs/tags/" + tag + ":refs/tags/" + tag)
    commit = command("git", "-C", checkout, "rev-parse", "refs/tags/" + tag + "^{commit}")
    main = command("git", "-C", checkout, "rev-parse", "refs/remotes/origin/main")
    subprocess.run(["git", "-C", str(checkout), "merge-base", "--is-ancestor", commit, main],
                   check=True, capture_output=True)
    return commit


def required_linux_assets(detail, tag):
    names = {entry["name"] for entry in detail["assets"]}
    number = tag[1:]
    artifact_plan = runpy.run_path(str(ROOT / "script/artifact-plan.py"))
    expected = artifact_plan["release_filenames"](number)
    expected.update(("SHA256SUMS", "SHA256SUMS.asc", "package-manifest.json"))
    if version(tag) > MIN_VERSION:
        expected.update(("release-ci-provenance.json", "release-soak-provenance.json"))
    if not expected <= names:
        raise ValueError(f"{tag} lacks the complete Linux draft")


def artifact_names(run_id):
    data = json_command("gh", "api", f"repos/{REPO}/actions/runs/{run_id}/artifacts")
    return {entry["name"] for entry in data.get("artifacts", []) if not entry.get("expired")}


def resolve_promoted_mac_run(tag, commit, run_id, expected):
    names = artifact_names(run_id)
    if expected <= names:
        return run_id, None
    promotion = {f"standalone-tag-promotion-{arch}" for arch in ARCHES}
    if promotion <= names:
        gate = runpy.run_path(str(ROOT / "script/verify-release-ci.py"))
        main_mac = gate["collect"](commit, workflows=("macos-standalone.yml",), branch="main")["workflows"][0]
        main_run_id = main_mac["runId"]
        if expected <= artifact_names(main_run_id):
            return main_run_id, run_id
    raise ValueError("successful hosted Mac run lacks encrypted runtimes or diagnostics")


def check_candidate(settings):
    entry = choose_release(release_list())
    if not entry:
        return None
    tag = entry["tagName"]
    detail = release_detail(tag)
    names = {asset["name"] for asset in detail["assets"]}
    if (not detail["isDraft"] and
            {f"vectorwarp-{tag[1:]}-macos-universal.pkg",
             f"vectorwarp-{tag[1:]}-macos-corresponding-source.tar.gz",
             "macos-release.json"} <= names):
        state = settings["cache"] / tag / "state.json"
        if not state.exists() or json.loads(state.read_text()).get("stage") == "complete":
            return None
    required_linux_assets(detail, tag)
    commit = trusted_tag(settings["checkout"], tag)
    runs = reviewed_runs(tag, commit)
    expected = {f"standalone-encrypted-{arch}-{commit}" for arch in ARCHES}
    expected.update(f"standalone-runtime-diagnostics-{arch}" for arch in ARCHES)
    mac_run, mac_tag_run = resolve_promoted_mac_run(tag, commit, runs["mac_run"], expected)
    result = {"tag": tag, "commit": commit, "linux_run": runs["linux_run"],
              "mac_run": mac_run, "draft": detail["isDraft"]}
    if mac_tag_run is not None:
        result["mac_tag_run"] = mac_tag_run
    return result


def ensure_checkout(settings, candidate, work):
    source = work / "source"
    if not source.exists():
        command("git", "-C", settings["checkout"], "worktree", "add", "--detach",
                source, candidate["commit"])
    if command("git", "-C", source, "rev-parse", "HEAD") != candidate["commit"]:
        raise ValueError("candidate source checkout identity changed")
    return source


def reuse_local_transfer_cache(candidate, arch, encrypted, cache_root=None):
    """Reuse a SHA-256-verified local .cms runtime built on this same Mac."""
    root = Path(cache_root) if cache_root is not None else (Path.home() / ".cache/vectorwarp-standalone-transfer")
    local_dir = root / str(candidate["mac_run"]) / arch
    cms = local_dir / f"standalone-{arch}.cms"
    meta_path = local_dir / f"standalone-{arch}.transfer.json"
    if not (cms.is_file() and meta_path.is_file()) or cms.is_symlink() or meta_path.is_symlink():
        return False
    try:
        meta = json.loads(meta_path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError):
        return False
    if (meta.get("source_id") != candidate["commit"] or
            meta.get("arch") != arch or
            str((meta.get("ci") or {}).get("github_run_id")) != str(candidate["mac_run"]) or
            meta.get("ciphertext_sha256") != digest(cms)):
        return False
    encrypted.mkdir(parents=True, exist_ok=True)
    shutil.copy2(cms, encrypted / cms.name)
    shutil.copy2(meta_path, encrypted / meta_path.name)
    return True


def download_and_decrypt(settings, candidate, work):
    runtimes = {}
    diagnostics = {}
    for arch in ARCHES:
        root = work / "ci" / arch
        root.mkdir(parents=True, exist_ok=True)
        encrypted = root / "encrypted"
        diagnostic = root / "diagnostic"
        if not (encrypted / f"standalone-{arch}.cms").is_file() or not (
                encrypted / f"standalone-{arch}.transfer.json").is_file():
            if not reuse_local_transfer_cache(candidate, arch, encrypted):
                command("gh", "run", "download", str(candidate["mac_run"]), "--name",
                        f"standalone-encrypted-{arch}-{candidate['commit']}", "--dir", encrypted)
        if not (diagnostic / "standalone-provenance/inventory.json").is_file() or not (
                diagnostic / "standalone-provenance/header-input-versions.txt").is_file() or not (
                diagnostic / "standalone-provenance/cpp-httplib-formula.rb").is_file() or not (
                diagnostic / f"macos-source-closure-{arch}.tar.gz").is_file():
            command("gh", "run", "download", str(candidate["mac_run"]), "--name",
                    f"standalone-runtime-diagnostics-{arch}", "--dir", diagnostic)
        runtime = root / "runtime"
        if not runtime.exists():
            temporary = root / "runtime-pending"
            if temporary.exists():
                shutil.rmtree(temporary)
            command(sys.executable, work / "source/script/transfer-macos-runtime.py", "decrypt",
                    "--input", encrypted / f"standalone-{arch}.cms",
                    "--metadata", encrypted / f"standalone-{arch}.transfer.json",
                    "--key", settings["recipient_key"],
                    "--certificate", settings["recipient_certificate"],
                    "--output", temporary, "--expected-source-id", candidate["commit"],
                    "--expected-arch", arch, "--expected-run-id", str(candidate["mac_run"]))
            os.replace(temporary, runtime)
        audit = json_command(sys.executable, work / "source/script/package-macos-standalone.py",
                             "audit", "--runtime", runtime)
        if audit.get("source_id") != candidate["commit"] or audit.get("arch") != arch:
            raise ValueError("decrypted runtime no longer matches trusted candidate")
        runtimes[arch] = runtime
        diagnostics[arch] = diagnostic / "standalone-provenance"
    return runtimes, diagnostics


def prepare_inputs(settings, candidate, work, source, runtimes, diagnostics):
    output = work / "release-inputs"
    # Reviewed main supplies tooling; runtime/source remain pinned to the tag.
    helper_path = settings["checkout"] / "script/prepare-macos-release-inputs.py"
    spec = importlib.util.spec_from_file_location("release_input_preparation", helper_path)
    helper = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(helper)
    values = {"checkout": source, "version": candidate["tag"][1:], "output": output,
              "notices": settings["current_notices"],
              "input_manifest": settings["input_manifest"],
              "sources": settings.get("public_sources"),
              "run_id": str(candidate.get("mac_run", "0"))}
    for arch in ARCHES:
        values[arch] = runtimes[arch]
        values[arch + "_inventory"] = diagnostics[arch] / "inventory.json"
        values[arch + "_header_versions"] = diagnostics[arch] / "header-input-versions.txt"
        values[arch + "_cpp_formula"] = diagnostics[arch] / "cpp-httplib-formula.rb"
        values[arch + "_closure"] = diagnostics[arch].parent / f"macos-source-closure-{arch}.tar.gz"
    args = argparse.Namespace(**values)
    # A cached directory must never turn into an alternate path around review
    # or dependency checks, including when the configured receipt changes.
    verified_runtimes, source_id, review = helper.verify_inputs(args)
    if source_id != candidate["commit"]:
        raise ValueError("release input source differs from candidate")
    expected_review = review["metadata"]
    if not output.exists():
        helper.prepare(args)
    receipt = json.loads((output / "receipt.json").read_text())
    archive = output / f"vectorwarp-{args.version}-macos-corresponding-source.tar.gz"
    if (output.is_symlink() or archive.is_symlink() or not archive.is_file() or
            receipt.get("schema") != 2 or receipt.get("version") != args.version or
            receipt.get("source_archive") != archive.name or
            receipt.get("source_archive_size") != archive.stat().st_size or
            receipt.get("input_review") != expected_review or
            receipt["source_id"] != candidate["commit"] or
            receipt["source_archive_sha256"] != digest(archive) or
            receipt["notices_sha256"] != digest(output / "notices/notices.json")):
        raise ValueError("release input receipt differs from staged source or notices")
    helper.package.validated_notices(output / "notices",
            {arch: json.loads((runtime / "standalone.json").read_text())
             for arch, runtime in verified_runtimes.items()}, verified_runtimes)
    reviews = {"input_review": expected_review}
    return output, archive, reviews


def sign_package(settings, candidate, work, source, runtimes, inputs):
    assembled = work / "assembled"
    if not assembled.exists():
        pending = work / "assembled-pending"
        if pending.exists():
            shutil.rmtree(pending)
        command(sys.executable, source / "script/package-macos-standalone.py", "assemble",
                "--arm64", runtimes["arm64"], "--x86_64", runtimes["x86_64"],
                "--notices-dir", inputs / "notices", "--version", candidate["tag"][1:],
                "--output", pending)
        os.replace(pending, assembled)
    signed = work / "signed"
    if not signed.exists():
        pending = work / "signed-pending"
        if pending.exists():
            shutil.rmtree(pending)
        command(sys.executable, source / "script/sign-macos-standalone.py", "--app",
                assembled / "VectorWarp.app", "--output", pending, "--developer-id",
                "--application-identity", settings["application_identity"],
                "--installer-identity", settings["installer_identity"],
                "--team-id", settings["team_id"])
        os.replace(pending, signed)
    package = signed / "VectorWarp-signed.pkg"
    if not package.is_file():
        raise ValueError("signed installer missing")
    signature = command("pkgutil", "--check-signature", package)
    if "Developer ID Installer" not in signature or settings["team_id"] not in signature:
        raise ValueError("installer signature does not match the configured team")
    return package


def notarize(settings, package, state, state_path):
    submission = state.get("notary_submission_id")
    if not submission:
        result = json_command("xcrun", "notarytool", "submit", package,
                              "--keychain-profile", settings["notary_profile"],
                              "--output-format", "json")
        submission = result.get("id")
        if not isinstance(submission, str) or not re.fullmatch(r"[0-9a-f-]{36}", submission):
            raise ValueError("Apple did not return a valid notarization submission ID")
        state["notary_submission_id"] = submission
        save_state(state_path, state)
    result = json_command("xcrun", "notarytool", "info", submission,
                          "--keychain-profile", settings["notary_profile"],
                          "--output-format", "json")
    if result.get("status") == "In Progress":
        return None
    if result.get("status") != "Accepted":
        raise ValueError("Apple notarization was not accepted: " + str(result.get("status")))
    if not state.get("stapled"):
        command("xcrun", "stapler", "staple", package)
        state["stapled"] = True
        save_state(state_path, state)
    command("xcrun", "stapler", "validate", package)
    result = subprocess.run(["spctl", "--assess", "--type", "install", "--verbose=4", str(package)],
                            capture_output=True, text=True, check=True)
    assessment = result.stdout + result.stderr
    if "Notarized Developer ID" not in assessment:
        raise ValueError("Gatekeeper did not accept a Notarized Developer ID installer")
    return submission


def release_files(settings, candidate, work, package, archive, submission, reviews=None):
    staging = work / "upload"
    staging.mkdir(exist_ok=True)
    version_text = candidate["tag"][1:]
    pkg_target = staging / f"vectorwarp-{version_text}-macos-universal.pkg"
    source_target = staging / f"vectorwarp-{version_text}-macos-corresponding-source.tar.gz"
    for source, target in ((package, pkg_target), (archive, source_target)):
        if not target.exists():
            os.link(source, target)
        if target.stat().st_size != source.stat().st_size or digest(target) != digest(source):
            raise ValueError("staged release asset differs from its verified input")
    receipt = {"schema": 1, "version": version_text, "publication_commit": candidate["commit"],
               "runtime_source_id": candidate["commit"], "filename": pkg_target.name,
               "sha256": digest(pkg_target), "size": pkg_target.stat().st_size,
               "source_archive": {"filename": source_target.name, "sha256": digest(source_target),
                                  "size": source_target.stat().st_size},
               "apple_team_id": settings["team_id"], "notary_status": "Accepted",
               "notary_submission_id": submission, "gatekeeper": "Notarized Developer ID"}
    for name, review in (reviews or {}).items():
        if review is not None:
            receipt[name] = review
    receipt_path = staging / "macos-release.json"
    encoded = json.dumps(receipt, sort_keys=True, indent=2) + "\n"
    if receipt_path.exists() and receipt_path.read_text() != encoded:
        raise ValueError("existing local release receipt differs")
    if not receipt_path.exists():
        receipt_path.write_text(encoded)
    return (pkg_target, source_target, receipt_path)


def upload_and_publish(candidate, assets):
    tag = candidate["tag"]
    current = reviewed_runs(tag, candidate['commit'])
    expected_mac_run = candidate.get("mac_tag_run", candidate["mac_run"])
    if current != {"linux_run": candidate["linux_run"], "mac_run": expected_mac_run}:
        raise ValueError('reviewed release runs changed before publication')
    if candidate.get("mac_tag_run") is not None:
        expected = {f"standalone-encrypted-{arch}-{candidate['commit']}" for arch in ARCHES}
        expected.update(f"standalone-runtime-diagnostics-{arch}" for arch in ARCHES)
        resolved_mac, _ = resolve_promoted_mac_run(tag, candidate["commit"], current["mac_run"], expected)
        if resolved_mac != candidate["mac_run"]:
            raise ValueError('reviewed release runs changed before publication')
    detail = release_detail(tag)
    required_linux_assets(detail, tag)
    remote = {entry["name"]: entry for entry in detail["assets"]}
    for path in assets:
        item = remote.get(path.name)
        if item is None:
            if not detail["isDraft"]:
                raise ValueError("release is already public without complete Mac assets")
            command("gh", "release", "upload", tag, path)
            detail = release_detail(tag)
            remote = {entry["name"]: entry for entry in detail["assets"]}
            item = remote.get(path.name)
        if (not item or item.get("digest") != "sha256:" + digest(path) or
                item.get("size") != path.stat().st_size):
            raise ValueError("remote release asset digest/size mismatch: " + path.name)
    if detail["isDraft"]:
        command("gh", "release", "edit", tag, "--draft=false")


def verify_public(tag):
    page = urllib.request.urlopen(BASE_URL + "index.html?release=" + tag, timeout=20).read().decode()
    manifest = json.loads(urllib.request.urlopen(
        BASE_URL + "repository-manifest.json?release=" + tag, timeout=20).read())
    pkg = f"vectorwarp-{tag[1:]}-macos-universal.pkg"
    source = f"vectorwarp-{tag[1:]}-macos-corresponding-source.tar.gz"
    macos = manifest.get("macos_package", {})
    return (manifest.get("version") == tag[1:] and macos.get("version") == tag[1:] and
            macos.get("filename") == pkg and
            macos.get("source_archive", {}).get("filename") == source and
            pkg in page and source in page)


def dispatch_post_release_workflows(settings, candidate, state, state_path):
    """Automatically dispatch APT/DNF Pages and Homebrew publish in parallel after release."""
    tag, commit = candidate["tag"], candidate["commit"]
    version_text = tag[1:]
    if not state.get("pages_dispatched"):
        command(
            "gh", "workflow", "run", "publish-package-repository.yml",
            "--repo", REPO, "--ref", "main",
            "-f", f"tag={tag}", "-f", f"release_sha={commit}", "-f", "publish=true",
        )
        state["pages_dispatched"] = True
        save_state(state_path, state)
    if not state.get("homebrew_dispatched"):
        checkout = settings.get("checkout")
        can_dispatch_brew = False
        if checkout is not None:
            main_sha = command("git", "-C", checkout, "rev-parse", "refs/remotes/origin/main")
            brew_wf = Path(checkout) / ".github/workflows/homebrew.yml"
            pins = re.findall(r"(?m)^\s*HOMEBREW_VERSION:\s*(\S+)\s*$", brew_wf.read_text(encoding="utf-8")) if brew_wf.is_file() else []
            can_dispatch_brew = (main_sha == commit and bool(pins) and all(p == version_text for p in pins))
        if can_dispatch_brew:
            command(
                "gh", "workflow", "run", "homebrew.yml",
                "--repo", REPO, "--ref", "main",
                "-f", "publish=true",
            )
            state["homebrew_dispatched"] = True
            save_state(state_path, state)
    state["downstream_pending"] = False
    save_state(state_path, state)


def process(settings, candidate):
    tag, commit = candidate["tag"], candidate["commit"]
    path = state_file(settings["cache"], tag)
    state = read_state(path, commit)
    if state.get("stage") == "complete":
        return "complete"
    if state.get("stage") != "published":
        if "waiting" in candidate:
            return "waiting for " + candidate["waiting"]
        work = path.parent
        source = ensure_checkout(settings, candidate, work)
        runtimes, diagnostics = download_and_decrypt(settings, candidate, work)
        inputs, archive, review = prepare_inputs(settings, candidate, work, source, runtimes, diagnostics)
        pkg = sign_package(settings, candidate, work, source, runtimes, inputs)
        submission = notarize(settings, pkg, state, path)
        if not submission:
            return "waiting for Apple notarization"
        assets = release_files(settings, candidate, work, pkg, archive, submission, review)
        upload_and_publish(candidate, assets)
        state["stage"] = "published"
        if settings.get("auto_dispatch_downstream", True):
            state["downstream_pending"] = True
        save_state(path, state)
    if state.get("downstream_pending"):
        dispatch_post_release_workflows(settings, candidate, state, path)
    if verify_public(tag):
        state["stage"] = "complete"
        save_state(path, state)
        return "complete"
    return "waiting for public Pages deployment"


def run_config(config_path, check):
    health_path = health_file(config_path)
    try:
        settings = config(config_path)
        if not check:
            if command("git", "-C", settings["checkout"], "status", "--porcelain"):
                raise ValueError("agent checkout has local changes; refusing to update trusted main")
            command("git", "-C", settings["checkout"],
                    "-c", "http.lowSpeedLimit=1", "-c", "http.lowSpeedTime=30",
                    "pull", "--ff-only", "origin", "main", timeout=60)
        settings["cache"].mkdir(parents=True, mode=0o700, exist_ok=True)
        if settings["cache"].stat().st_mode & 0o077:
            raise ValueError("release cache is not owner-only")
        lock = settings["cache"] / "agent.lock"
        with lock.open("a+") as stream:
            try:
                fcntl.flock(stream, fcntl.LOCK_EX | fcntl.LOCK_NB)
            except BlockingIOError:
                print("another local release-agent run is active")
                return 0
            candidate = check_candidate(settings)
            if not candidate:
                print("no new release candidate")
            elif check:
                print(json.dumps(candidate, sort_keys=True))
            else:
                result = process(settings, candidate)
                print(candidate["tag"] + ": " + result)
                if result == "complete":
                    notify(candidate["tag"] + " Mac release and public download verified")
        if not check:
            save_state(health_path, {})
        return 0
    except (OSError, ValueError, KeyError, subprocess.CalledProcessError,
            subprocess.TimeoutExpired, urllib.error.URLError) as error:
        summary = error_text(error)
        if check:
            print("macos-release-agent: " + summary, file=sys.stderr)
            return 1
        try:
            health = read_health(health_path)
        except (OSError, ValueError):
            # Replace only this auxiliary state; it must not hide the release
            # failure that caused this invocation to need attention.
            health = {}
        if is_transient_network_error(error):
            health["retrying"] = summary
            save_state(health_path, health)
            print("macos-release-agent: transient network failure; retrying: " + summary,
                  file=sys.stderr)
            return 0
        health.pop("retrying", None)
        changed = health.get("last_notified_error") != summary
        if changed:
            health["last_notified_error"] = summary
        save_state(health_path, health)
        if changed:
            notify("Mac release needs attention: " + summary)
        print("macos-release-agent: " + summary, file=sys.stderr)
        return 1


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--config", type=Path, required=True)
    parser.add_argument("--check", action="store_true", help="read-only candidate report")
    args = parser.parse_args(argv)
    return run_config(args.config, args.check)


if __name__ == "__main__":
    raise SystemExit(main())
