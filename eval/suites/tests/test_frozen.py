"""eval/suites/frozen.py: manifest format, corpus identity and verification of a copy."""

from __future__ import annotations

import hashlib
import json
import tempfile
from pathlib import Path

from suites import frozen


def make_tree(root: Path) -> None:
    (root / "docs" / "a").mkdir(parents=True)
    (root / "docs" / "a" / "one.pdf").write_bytes(b"%PDF-1 one")
    (root / "truth").mkdir()
    (root / "truth" / "t.json").write_text('{"x": 1}')


def test_manifest_is_the_corpus_runner_format_and_hashes_to_the_identity() -> None:
    with tempfile.TemporaryDirectory() as name:
        root = Path(name)
        make_tree(root)
        identity = frozen.write_manifest(root, "demo", 1, ["here"])
        lines = (root / frozen.MANIFEST).read_text().splitlines()
        assert lines == sorted(lines) and len(lines) == 2
        rel, size, sha = lines[0].split("\t")
        assert rel == "docs/a/one.pdf" and size == "10" and sha == hashlib.sha256(b"%PDF-1 one").hexdigest()
        text = (root / frozen.MANIFEST).read_text()
        assert identity.sha256 == hashlib.sha256(text.encode()).hexdigest()
        record = json.loads((root / frozen.CORPUS_JSON).read_text())
        assert record["suite"] == "demo" and record["corpus"]["files"] == 2 and record["corpus"]["manifest"] == "manifest.tsv"
        assert frozen.verify(root) == []


def test_verify_names_changed_missing_and_extra_files() -> None:
    with tempfile.TemporaryDirectory() as name:
        root = Path(name)
        make_tree(root)
        frozen.write_manifest(root, "demo", 1)
        (root / "truth" / "t.json").write_text('{"x": 2}')
        (root / "docs" / "extra.pdf").write_bytes(b"x")
        (root / "docs" / "a" / "one.pdf").unlink()
        assert frozen.verify(root) == ["missing: docs/a/one.pdf", "not in manifest: docs/extra.pdf",
                                       "changed: truth/t.json"]


def test_an_edited_manifest_no_longer_matches_its_identity() -> None:
    with tempfile.TemporaryDirectory() as name:
        root = Path(name)
        make_tree(root)
        frozen.write_manifest(root, "demo", 1)
        manifest = root / frozen.MANIFEST
        manifest.write_text(manifest.read_text().replace("\t10\t", "\t11\t"))
        try:
            frozen.load_identity(root)
        except frozen.FrozenCorpusError as error:
            assert "hashes to" in str(error)
        else:
            raise AssertionError("an edited manifest was accepted")
