#!/usr/bin/env python3
"""Validate CITATION.cff syntax, CFF 1.2.0 fields, Zenodo DOI sync, and tag version."""
from __future__ import annotations

import argparse
from datetime import date
import json
from pathlib import Path
import re
import subprocess
import sys

try:
    import yaml
except ImportError:
    yaml = None

ROOT = Path(__file__).resolve().parents[1]
VERSION_RE = re.compile(r"^[0-9]+\.[0-9]+\.[0-9]+$")
DATE_RE = re.compile(r"^[0-9]{4}-[0-9]{2}-[0-9]{2}$")
ZENODO_DOI_RE = re.compile(r"^10\.5281/zenodo\.[0-9]+$")
REPO_URL = "https://github.com/mickeyslaven/blah2-VectorWarp"


def _load_yaml(path: Path) -> object:
    text = path.read_text(encoding="utf-8")
    if yaml is not None:
        class UniqueLoader(yaml.SafeLoader):
            pass

        def _unique_mapping(loader, node, deep=False):
            mapping = {}
            for key_node, value_node in node.value:
                key = loader.construct_object(key_node, deep=deep)
                if key in mapping:
                    raise ValueError(f"CITATION.cff: duplicate key {key!r}")
                mapping[key] = loader.construct_object(value_node, deep=deep)
            return mapping

        UniqueLoader.add_constructor(yaml.resolver.BaseResolver.DEFAULT_MAPPING_TAG, _unique_mapping)
        return yaml.load(text, Loader=UniqueLoader)

    js_yaml = ROOT / "api/node_modules/js-yaml"
    if js_yaml.exists():
        proc = subprocess.run(
            ["node", "-e",
             "const yaml=require(process.argv[1]),fs=require('fs');"
             "console.log(JSON.stringify(yaml.load(fs.readFileSync(process.argv[2],'utf8'))));",
             str(js_yaml), str(path)],
            capture_output=True, text=True)
        if proc.returncode != 0:
            raise ValueError(proc.stderr.strip() or "Failed to parse YAML via js-yaml")
        return json.loads(proc.stdout)
    raise ValueError("PyYAML is required to parse CITATION.cff")


def require(condition: bool, message: str) -> None:
    if not condition:
        raise ValueError(message)


def validate_author(author: object, index: int) -> None:
    require(isinstance(author, dict), f"CITATION.cff: authors[{index}] must be a mapping")
    has_person = bool(isinstance(author.get("family-names"), str) and author["family-names"].strip()
                      and isinstance(author.get("given-names"), str) and author["given-names"].strip())
    has_entity = bool(isinstance(author.get("name"), str) and author["name"].strip())
    require(has_person or has_entity,
            f"CITATION.cff: authors[{index}] requires given-names/family-names or name")


def validate_citation(citation_path: Path, readme_path: Path, expected_tag: str | None = None) -> dict:
    require(citation_path.is_file(), f"Missing {citation_path}")
    data = _load_yaml(citation_path)
    require(isinstance(data, dict), "CITATION.cff must be a YAML mapping")

    require(str(data.get("cff-version")) == "1.2.0", "CITATION.cff: cff-version must be '1.2.0'")
    for key in ("title", "message", "repository-code", "license"):
        require(isinstance(data.get(key), str) and bool(data[key].strip()),
                f"CITATION.cff: missing or empty required field {key!r}")
    require(data["repository-code"] == REPO_URL,
            f"CITATION.cff: repository-code must be {REPO_URL}")
    require(data["license"] == "MIT", "CITATION.cff: license must be 'MIT'")

    authors = data.get("authors")
    require(isinstance(authors, list) and len(authors) > 0, "CITATION.cff: authors must be a non-empty list")
    for idx, author in enumerate(authors):
        validate_author(author, idx)

    version = data.get("version")
    require(isinstance(version, str) and bool(VERSION_RE.fullmatch(version)),
            "CITATION.cff: version must be a semantic version string (MAJOR.MINOR.PATCH)")

    raw_date = data.get("date-released")
    if isinstance(raw_date, date):
        date_str = raw_date.isoformat()
    else:
        require(isinstance(raw_date, str) and bool(DATE_RE.fullmatch(raw_date)),
                "CITATION.cff: date-released must be a YYYY-MM-DD date")
        date.fromisoformat(raw_date)
        date_str = raw_date

    dois: list[str] = []
    if "doi" in data and data["doi"] is not None:
        require(isinstance(data["doi"], str) and bool(ZENODO_DOI_RE.fullmatch(data["doi"])),
                "CITATION.cff: doi must match 10.5281/zenodo.<id>")
        dois.append(data["doi"])

    identifiers = data.get("identifiers")
    if identifiers is not None:
        require(isinstance(identifiers, list), "CITATION.cff: identifiers must be a list")
        for idx, entry in enumerate(identifiers):
            require(isinstance(entry, dict), f"CITATION.cff: identifiers[{idx}] must be a mapping")
            if entry.get("type") == "doi":
                val = entry.get("value")
                require(isinstance(val, str) and bool(ZENODO_DOI_RE.fullmatch(val)),
                        f"CITATION.cff: identifiers[{idx}].value must match 10.5281/zenodo.<id>")
                dois.append(val)

    if dois:
        require(readme_path.is_file(), f"Missing {readme_path} for DOI consistency check")
        readme_text = readme_path.read_text(encoding="utf-8")
        for doi in dois:
            require(doi in readme_text,
                    f"README.md must reference populated CITATION.cff DOI {doi}")

    if expected_tag is not None:
        require(expected_tag.startswith("v") and bool(VERSION_RE.fullmatch(expected_tag[1:])),
                f"Expected release tag must match vMAJOR.MINOR.PATCH, got {expected_tag!r}")
        tag_version = expected_tag[1:]
        require(version == tag_version,
                f"CITATION.cff version ({version}) does not match release tag ({expected_tag})")

    return {"version": version, "date_released": date_str, "dois": dois}


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Validate CITATION.cff and Zenodo DOI consistency.")
    parser.add_argument("--citation", type=Path, default=ROOT / "CITATION.cff")
    parser.add_argument("--readme", type=Path, default=ROOT / "README.md")
    parser.add_argument("--tag", default=None, help="Immutable release tag (vMAJOR.MINOR.PATCH) to match")
    args = parser.parse_args(argv)
    try:
        result = validate_citation(args.citation, args.readme, args.tag)
    except Exception as exc:
        if isinstance(exc, (ValueError, OSError)) or (yaml is not None and isinstance(exc, yaml.YAMLError)):
            print(f"Citation check failed: {exc}", file=sys.stderr)
            return 1
        raise
    doi_note = f" doi={','.join(result['dois'])}" if result["dois"] else " doi=pending-first-zenodo-release"
    tag_note = f" tag={args.tag}" if args.tag else ""
    print(f"Citation metadata valid: version={result['version']} date-released={result['date_released']}{doi_note}{tag_note}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
