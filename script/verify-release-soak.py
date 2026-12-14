#!/usr/bin/env python3
"""Promote existing CI packages, never rebuild a candidate after its live soak.

The protected release approver attests the supplied host evidence. This verifier
checks its consistency and binds it to independently downloaded CI package bytes;
it does not pretend an unsigned host JSON document is a remote attestation.
"""
from __future__ import annotations

import argparse
import hashlib
import importlib.util
import json
import math
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
REPOSITORY = "mickeyslaven/blah2-VectorWarp"


class SafeValidationError(ValueError):
    """Fixed-message validation error safe for public release logs."""


def module(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    value = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(value)
    return value


identity = module("soak_identity", ROOT / "tools/vectorwarp_soak_identity.py")
monitor = module("soak_monitor", ROOT / "tools/vectorwarp_two_node_soak.py")
artifact_plan = module("artifact_plan", ROOT / "script/artifact-plan.py")


def require(condition, message):
    if not condition:
        raise SafeValidationError(message)


def require_dict(value, message):
    require(isinstance(value, dict), message)
    return value


def read_json(path):
    require(path.stat().st_size <= 1024 * 1024, "oversized release evidence")
    return json.loads(path.read_text())


def candidate(run, source, run_id, current_run):
    require(re.fullmatch(r"[0-9a-f]{40}", source), "invalid source commit")
    require(re.fullmatch(r"[1-9][0-9]*", run_id or ""), "candidate run ID is required")
    require(run_id != current_run, "cannot promote a new build from the signing run")
    require(str(run.get("id")) == run_id and run.get("conclusion") == "success"
            and run.get("status") == "completed", "candidate run did not succeed")
    require(run.get("event") == "workflow_dispatch" and run.get("head_branch") == "main"
            and run.get("head_sha") == source, "candidate must be an explicit main build of this source")
    require(run.get("path") == ".github/workflows/release-packages.yml"
            and run.get("repository", {}).get("full_name") == REPOSITORY
            and run.get("head_repository", {}).get("full_name") == REPOSITORY,
            "candidate workflow or repository mismatch")
    require(type(run.get("run_attempt")) is int and run["run_attempt"] >= 1,
            "candidate attempt is missing")
    return {"id": run_id, "attempt": run["run_attempt"], "sourceCommit": source,
            "repository": REPOSITORY, "workflow": run["path"]}


def checked_number(value, name, minimum=0):
    require(type(value) in (int, float) and math.isfinite(value) and value >= minimum,
            f"invalid {name}")
    return value


def receipt(envelope, run, source, version=None):
    require_dict(envelope, "soak receipt must be a JSON object")
    raw = envelope.get("bindingJson")
    require(isinstance(raw, str) and len(raw.encode()) <= 32768, "exact bindingJson bytes required")
    with tempfile.TemporaryDirectory(prefix="vectorwarp-binding-") as directory:
        path = Path(directory) / "binding.json"
        path.write_bytes(raw.encode())
        try:
            binding = monitor.load_binding(str(path))
        except Exception:
            raise SafeValidationError("invalid reviewed release binding") from None
    require(binding["sourceCommit"] == source, "soak source mismatch")
    try:
        mode = monitor.acceptance_mode(binding)
    except Exception:
        raise SafeValidationError("invalid soak acceptance mode") from None
    if mode in (monitor.FUNCTIONAL_MODE, monitor.STEADY_STATE_MODE):
        require(binding["releaseVersion"] == version, "scoped authorization release version mismatch")
    require(str(binding.get("candidateRunId")) == run["id"]
            and binding.get("candidateRunAttempt") == run["attempt"], "soak candidate run mismatch")
    summary = require_dict(envelope.get("summary"), "unsupported soak summary")
    require(summary.get("schema") == 3, "unsupported soak summary")
    for key in ("releaseAccepted", "startupAccepted", "steadyStateAccepted", "latestHealthy"):
        require(summary.get(key) is True, f"soak requires {key}")
    require(summary.get("diagnosticWindow") is False, "diagnostic soak cannot qualify release")
    for key in ("latestFailures", "startupFailures"):
        require(summary.get(key) == [], f"soak has {key}")
    bound = require_dict(summary.get("releaseBinding"), "soak raw binding mismatch")
    require(bound.get("expected") == binding and bound.get("sha256") ==
            hashlib.sha256(raw.encode()).hexdigest(), "soak raw binding mismatch")
    for key, filename in (("monitorSha256", "vectorwarp_two_node_soak.py"),
                          ("probeSha256", "vectorwarp_soak_identity.py")):
        require(bound.get(key) == identity.file_hash(ROOT / "tools" / filename),
                "soak monitor/probe differs from frozen source")
    window = require_dict(summary.get("cleanWindow"), "clean window did not qualify")
    policy = require_dict(window.get("policy"), "clean window did not qualify")
    duration = checked_number(policy.get("cleanWindowSeconds"), "clean window", monitor.DEFAULT_CLEAN_WINDOW_SECONDS)
    gap = checked_number(policy.get("maximumSampleGapSeconds"), "sample gap", 1)
    require(gap <= 180, "soak observation gaps exceed release policy")
    clean = checked_number(window.get("cleanSeconds"), "clean duration", duration)
    last = checked_number(window.get("lastSampleEpoch"), "last sample")
    start = checked_number(window.get("cleanSinceEpoch"), "clean start")
    require(abs(last - start - clean) < 0.001, "inconsistent clean window")
    require(type(window.get("cleanSamples")) is int
            and window["cleanSamples"] >= math.ceil(clean / gap) + 1, "insufficient soak samples")
    require(window.get("startupAccepted") is True and window.get("steadyStateAccepted") is True
            and window.get("startupFailures") == [], "clean window did not qualify")
    latest = require_dict(summary.get("latest"), "latest soak sample did not qualify")
    require(latest.get("epoch") == last and latest.get("healthy") is True
            and latest.get("failures") == [], "latest soak sample did not qualify")
    latest_nodes = require_dict(latest.get("nodes"), "latest soak node set differs from the reviewed topology")
    require(set(latest_nodes) == set(binding["nodes"]),
            "latest soak node set differs from the reviewed topology")
    require(monitor.counter(latest.get("monitorFreeBytes")) and
            latest["monitorFreeBytes"] >= binding["monitorMinimumFreeBytes"],
            "latest monitor disk reserve did not qualify")
    regression = require_dict(latest.get("regressionEvidence"), "latest regression evaluation did not qualify")
    started_epoch = checked_number(summary.get("startedEpoch"), "cohort start")
    try:
        regression_failures = monitor.verify_regression(regression, bound, last, started_epoch)
    except Exception:
        raise SafeValidationError("latest regression evaluation did not qualify") from None
    require(not regression_failures, "latest regression evaluation did not qualify")
    for name, node in binding["nodes"].items():
        filename = node.get("packageFilename", "")
        require(re.fullmatch(r"vectorwarp[-_][A-Za-z0-9_.+-]+\.(deb|rpm)", filename),
                "soak package filename required")
        require(re.fullmatch(r"[0-9a-f]{64}", node.get("packageSha256", "")),
                "soak package SHA256 required")
        measured = require_dict(latest_nodes.get(name), "latest identity differs from soak binding")
        status = require_dict(measured.get("status"), "latest identity differs from soak binding")
        process = require_dict(measured.get("process"), "latest identity differs from soak binding")
        try:
            binding_failures = monitor.verify_binding(name, status, process, binding)
        except Exception:
            raise SafeValidationError("latest identity differs from soak binding") from None
        require(not binding_failures, "latest identity differs from soak binding")
    return binding


def unpack(package, destination):
    # These are authenticated same-source CI outputs. Never run package scripts.
    if package.suffix == ".deb":
        subprocess.run(["dpkg-deb", "--extract", str(package), str(destination)],
                       check=True, timeout=120, stdout=subprocess.DEVNULL)
    elif package.suffix == ".rpm":
        with tempfile.TemporaryFile() as archive:
            subprocess.run(["rpm2cpio", str(package)], stdout=archive, check=True, timeout=120)
            archive.seek(0)
            subprocess.run(["cpio", "--extract", "--make-directories", "--no-absolute-filenames",
                            "--quiet"], stdin=archive, cwd=destination, check=True, timeout=120)
    else:
        raise ValueError("unsupported candidate package")


def payload(package, source, version):
    with tempfile.TemporaryDirectory(prefix="vectorwarp-release-payload-") as directory:
        root = Path(directory)
        unpack(package.resolve(), root)
        release = root / "opt/vectorwarp/current"
        lines = (release / ".vectorwarp-build").read_text().splitlines()
        require(lines.count(f"source_commit={source}") == 1
                and sum(line.startswith("source_commit=") for line in lines) == 1
                and lines.count("source_clean=true") == 1
                and sum(line.startswith("source_clean=") for line in lines) == 1,
                "package is not a clean build of the frozen source")
        build = read_json(release / "BUILD-RECEIPT.json")
        require(build.get("sourceCommit") == source and build.get("version") == version,
                "package build receipt mismatch")
        return {"artifactSha256": identity.artifact_hash(release),
                "runtimeSha256": {
                    "vectorwarp-processor.service": identity.file_hash(release / "bin/blah2"),
                    "vectorwarp-api.service": identity.file_hash(root / "opt/vectorwarp/runtime/node/bin/node")}}


def inventory(packages, manifest, source, version):
    result = {}
    require(manifest.get("source_commit") == source and manifest.get("version") == version,
            "aggregate package source/version mismatch")
    for entry in manifest.get("packages", []):
        name = entry.get("filename", "")
        require(re.fullmatch(r"vectorwarp[-_][A-Za-z0-9_.+-]+\.(deb|rpm)", name)
                and name not in result, "invalid or duplicate package filename")
        package = packages / entry.get("repository_path", name)
        require(package.resolve().is_relative_to(packages.resolve()), "package escapes artifact directory")
        require(identity.file_hash(package) == entry["sha256"] and package.stat().st_size == entry["size"],
                "candidate package bytes differ from manifest")
        result[name] = {"packageSha256": entry["sha256"], **payload(package, source, version)}
    require(set(result) == artifact_plan.release_filenames(version),
            "promotion requires the complete exact package target matrix")
    return result


def bind_packages(binding, packages):
    for node in binding["nodes"].values():
        package = packages.get(node["packageFilename"], {})
        require(package.get("packageSha256") == node["packageSha256"], "candidate package changed")
        require(package.get("artifactSha256") == node["artifactSha256"],
                "installed tree was not the candidate package payload")
        for unit, digest in package["runtimeSha256"].items():
            require(node["runtimeExecutables"][unit]["sha256"] == digest,
                    "running executable was not supplied by candidate package")


def load_soak_receipt(event_path=None):
    raw_path = event_path if event_path is not None else os.environ.get("GITHUB_EVENT_PATH", "")
    require(isinstance(raw_path, (str, Path)) and str(raw_path) != "",
            "missing workflow event payload for soak receipt")
    target = Path(raw_path)
    require(target.is_file() and not target.is_symlink(),
            "missing workflow event payload for soak receipt")
    try:
        event = read_json(target)
    except SafeValidationError:
        raise
    except Exception:
        raise SafeValidationError("invalid workflow event JSON") from None
    inputs = event.get("inputs") if isinstance(event, dict) else None
    raw = inputs.get("soak_receipt") if isinstance(inputs, dict) else None
    require(isinstance(raw, str) and bool(raw.strip()), "missing soak_receipt input in workflow event payload")
    require(len(raw.encode("utf-8")) <= 65536, "oversized soak receipt")
    return raw


def parse_soak_receipt(raw):
    try:
        envelope = json.loads(raw)
    except Exception:
        raise SafeValidationError("invalid soak receipt JSON") from None
    return require_dict(envelope, "soak receipt must be a JSON object")


def run_private_stage(stage, action):
    try:
        return action()
    except SafeValidationError as exc:
        raise SystemExit(f"error[{stage}]: {exc}") from None
    except Exception:
        raise SystemExit(f"error[{stage}]: failed closed") from None


def public_soak_attestation(raw, envelope, binding):
    summary = envelope["summary"]
    bound, window = summary["releaseBinding"], summary["cleanWindow"]
    policy, regression = window["policy"], summary["latest"]["regressionEvidence"]
    mode = monitor.acceptance_mode(binding)
    attestation = {
        "schema": 1, "receiptSha256": hashlib.sha256(raw.encode("utf-8")).hexdigest(),
        "bindingSha256": bound["sha256"], "policySha256": binding["regressionPolicySha256"],
        "monitorSha256": bound["monitorSha256"], "probeSha256": bound["probeSha256"],
        "regressionEvidenceSha256": regression["evidenceSha256"], "evaluationMode": mode,
        "nodeCount": len(binding["nodes"]), "releaseAccepted": True, "startupAccepted": True,
        "steadyStateAccepted": True, "diagnosticWindow": False,
        "cleanWindowSeconds": policy["cleanWindowSeconds"], "cleanSeconds": window["cleanSeconds"],
        "cleanSamples": window["cleanSamples"], "maximumSampleGapSeconds": policy["maximumSampleGapSeconds"],
        "evaluationStartEpoch": regression["evaluationStartEpoch"],
        "evaluatedThroughEpoch": regression["evaluatedThroughEpoch"],
    }
    if mode == monitor.FUNCTIONAL_MODE:
        attestation.update(functionalAuthorizationSha256=binding["functionalAuthorizationSha256"],
                           passYieldNonRegression="not-evaluated")
    elif mode == monitor.STEADY_STATE_MODE:
        attestation.update(steadyStateAuthorizationSha256=binding["steadyStateAuthorizationSha256"],
                           passYieldNonRegression="not-evaluated", startupSpikesExcluded=True)
    return attestation


def signed_packages(before, after):
    require(before.keys() == after.keys(), "signed package set changed")
    result = {}
    for name, old in before.items():
        new = after[name]
        require(old["artifactSha256"] == new["artifactSha256"]
                and old["runtimeSha256"] == new["runtimeSha256"], "signing changed candidate payload")
        require(name.endswith(".rpm") or old["packageSha256"] == new["packageSha256"],
                "signing changed an immutable Debian package")
        result[name] = {**old, "signedPackageSha256": new["packageSha256"]}
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("mode", choices=("candidate", "verify", "signed"))
    parser.add_argument("--run", type=Path, default=Path("candidate-run.json"))
    parser.add_argument("--packages", type=Path, default=Path("packages"))
    parser.add_argument("--manifest", type=Path, default=Path("packages/package-manifest.json"))
    parser.add_argument("--output", type=Path, default=Path("release-soak-provenance.json"))
    args = parser.parse_args()
    if args.mode == "signed":
        result = read_json(args.output)
        actual = inventory(args.packages, read_json(args.manifest), result["source_commit"], result["version"])
        result["packages"] = signed_packages(result["packages"], actual)
    else:
        source, version = os.environ["GITHUB_SHA"], os.environ["VERSION"]
        run = candidate(read_json(args.run), source, os.environ.get("CANDIDATE_RUN_ID"),
                        os.environ["GITHUB_RUN_ID"])
        if args.mode == "candidate":
            print(json.dumps(run, sort_keys=True))
            return
        raw = run_private_stage("soak-receipt-load", load_soak_receipt)
        envelope = run_private_stage("soak-receipt-parse", lambda: parse_soak_receipt(raw))
        binding = run_private_stage("soak-receipt-validate", lambda: receipt(envelope, run, source, version))
        packages = inventory(args.packages, read_json(args.manifest), source, version)
        run_private_stage("package-binding", lambda: bind_packages(binding, packages))
        attestation = run_private_stage("soak-attestation", lambda: public_soak_attestation(raw, envelope, binding))
        result = {"schema": 1, "source_commit": source, "version": version,
                  "candidateRun": run, "soakAttestation": attestation, "packages": packages,
                  "authorization": "Explicit release-signing environment approval of host evidence"}
        print(json.dumps({
            "verified": True, "source_commit": source, "version": version,
            "receiptSha256": attestation["receiptSha256"],
            "bindingSha256": attestation["bindingSha256"],
            "evaluationMode": attestation["evaluationMode"],
        }, sort_keys=True))
    args.output.write_text(json.dumps(result, indent=2, sort_keys=True) + "\n")


if __name__ == "__main__":
    main()
