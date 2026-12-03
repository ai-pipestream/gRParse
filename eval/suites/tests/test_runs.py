"""eval/suites/runs.py: pairing documents by relative path and the run.json record."""

from __future__ import annotations

import json
import tempfile
from pathlib import Path

from suites import frozen, runs


def write(path: Path, data: object) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(data))


def test_documents_pair_by_relative_path_and_report_what_is_missing() -> None:
    with tempfile.TemporaryDirectory() as name:
        root = Path(name)
        write(root / "ref" / "a" / "one.json", {"texts": []})
        write(root / "ref" / "a" / "one.meta.json", {"status": "ok"})
        write(root / "ref" / "two.json", {"texts": []})
        write(root / "cand" / "a" / "one.json", {"texts": [1]})
        (root / "ref" / "bad.json").write_text("{")
        (root / "cand" / "bad.json").write_text("{}")
        loaded = runs.load_dirs(root / "cand", root / "ref")
        assert [p.key for p in loaded.pairs] == ["a/one"] and loaded.pairs[0].candidate == {"texts": [1]}
        assert loaded.missing_candidate == ["two"] and loaded.unreadable == ["bad"]


def test_reference_dir_needs_a_name_when_there_are_several() -> None:
    with tempfile.TemporaryDirectory() as name:
        root = Path(name)
        (root / "docling" / "1.36.0").mkdir(parents=True)
        assert runs.reference_dir(root, None) == root / "docling" / "1.36.0"
        (root / "docling" / "1.37.0").mkdir()
        try:
            runs.reference_dir(root, None)
        except SystemExit as error:
            assert "1.36.0, 1.37.0" in str(error)
        else:
            raise AssertionError("an ambiguous reference was accepted")
        assert runs.reference_dir(root, "1.37.0") == root / "docling" / "1.37.0"


def test_run_record_carries_the_frozen_corpus_identity() -> None:
    with tempfile.TemporaryDirectory() as name:
        corpus = Path(name) / "v1"
        write(corpus / "docs" / "a.pdf", {})
        identity = frozen.write_manifest(corpus, "demo", 1)
        record = runs.run_record("demo", corpus, Path("cand"), None, None, "2026-01-01T00:00:00.000Z")
        assert record["corpus"]["sha256"] == identity.sha256 and record["corpus"]["version"] == 1
        assert record["grparse"]["commit"] is None and "not recorded" in record["grparse"]["source"]
        assert runs.doc_keys(corpus) == {"a"}
