"""A frozen corpus, a parse run and scorer results on disk, for the history and compare tests."""

from __future__ import annotations

import json
from pathlib import Path
from typing import Any

from suites import frozen


def journal_line(relpath: str, failed: tuple[str, ...] = (), status: str = "success") -> dict[str, Any]:
    return {"relpath": relpath, "sha256": "a" * 64, "size_bytes": 10, "ext": relpath.rsplit(".", 1)[-1],
            "family": "pdf", "doctype": "pdf", "parser_type": "cv", "status": status, "raw_status": status.upper(),
            "rpc_error": None, "elapsed_ms": 12.0, "page_count": 1, "warnings_count": 0,
            "checks": {c: "fail" for c in failed}, "failed_checks": list(failed), "output_sha256": "b" * 64,
            "artifact_md": None, "artifact_json": f"outputs/aa/{relpath}.json", "counts": {}, "collectors": [],
            "failures": [], "skipped": ""}


def corpus(root: Path, files: list[str]) -> Path:
    folder = root / "corpus" / "v1"
    for rel in files:
        (folder / "docs" / rel).parent.mkdir(parents=True, exist_ok=True)
        (folder / "docs" / rel).write_bytes(rel.encode())
    frozen.write_manifest(folder, "demo", 1)
    return folder


def parse_run(root: Path, name: str, lines: list[dict[str, Any]], commit: str = "c" * 40,
              started: str = "2026-11-23T01:00:00.000Z") -> Path:
    folder = root / name
    folder.mkdir(parents=True)
    (folder / "results.jsonl").write_text("".join(json.dumps(line) + "\n" for line in lines))
    run = {"grparse": {"commit": commit, "source": "image label"}, "started_at": started,
           "finished_at": started, "corpus": {"sha256": "d" * 64},
           "stack": {"services": {"grparse": {"image": "pipestreamai/grparse:latest", "image_id": "sha256:" + "1" * 64,
                                              "repo_digests": ["pipestreamai/grparse@sha256:" + "2" * 64],
                                              "revision": commit}}}}
    (folder / "run.json").write_text(json.dumps(run))
    return folder


def score_dir(root: Path, name: str, summary: dict[str, Any], documents: list[dict[str, Any]]) -> Path:
    folder = root / name
    folder.mkdir(parents=True)
    (folder / "results.json").write_text(json.dumps({"summary": summary, "documents": documents}))
    (folder / "run.json").write_text(json.dumps({"schema": "grparse.eval.suite-run/1"}))
    return folder
