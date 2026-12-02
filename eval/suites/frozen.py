#!/usr/bin/env python3
"""Frozen, versioned eval corpora: write, verify and identify them.

    python3 eval/suites/frozen.py manifest <suite>/v1 --suite acm-text --version 1 [--source TEXT ...]
    python3 eval/suites/frozen.py verify <suite>/v1

A frozen corpus is a directory (``<root>/eval/<suite>/v<N>/``) holding
``docs/`` (the inputs), ``truth/`` and ``docling/<serve version>/`` where the
suite has them, plus two files written here:

- ``manifest.tsv``: one ``relpath<TAB>size<TAB>sha256`` line per file, sorted,
  the exact format eval/corpus writes as ``corpus-manifest.tsv``
- ``corpus.json``: the suite name and version, the corpus identity (sha256 of
  manifest.tsv's text, file count, bytes) and where the files came from

``verify`` rehashes every file and fails on a missing, extra or changed file.
Runs read ``corpus.json`` through :func:`load_identity`, which refuses a
manifest whose text no longer hashes to the recorded identity.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import sys
from collections.abc import Sequence
from dataclasses import replace
from datetime import UTC, datetime
from pathlib import Path
from typing import Any

EVAL_DIR = Path(__file__).resolve().parents[1]
if str(EVAL_DIR) not in sys.path:
    sys.path.insert(0, str(EVAL_DIR))

from corpus.provenance import CorpusFile, corpus_identity  # noqa: E402
from corpus.run_manifest import CorpusIdentity  # noqa: E402

MANIFEST = "manifest.tsv"
CORPUS_JSON = "corpus.json"
SCHEMA = "grparse.eval.frozen-corpus/1"
CHUNK = 1 << 20


class FrozenCorpusError(RuntimeError):
    """A frozen corpus does not match its own manifest."""


def sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as handle:
        while chunk := handle.read(CHUNK):
            digest.update(chunk)
    return digest.hexdigest()


def corpus_files(root: Path) -> list[Path]:
    """Every regular file under root except the two files this module writes."""
    return sorted(p for p in root.rglob("*") if p.is_file() and p.relative_to(root).as_posix() not in (MANIFEST, CORPUS_JSON))


def hash_tree(root: Path) -> list[CorpusFile]:
    return [CorpusFile(relpath=p.relative_to(root).as_posix(), size_bytes=p.stat().st_size, sha256=sha256_file(p))
            for p in corpus_files(root)]


def read_manifest(root: Path) -> list[CorpusFile]:
    rows = []
    for number, line in enumerate((root / MANIFEST).read_text(encoding="utf-8").splitlines(), 1):
        parts = line.split("\t")
        if len(parts) != 3 or not parts[1].isdigit() or len(parts[2]) != 64:
            raise FrozenCorpusError(f"{root / MANIFEST}:{number}: not relpath<TAB>size<TAB>sha256")
        rows.append(CorpusFile(relpath=parts[0], size_bytes=int(parts[1]), sha256=parts[2]))
    return rows


def write_manifest(root: Path, suite: str, version: int, sources: Sequence[str] = ()) -> CorpusIdentity:
    files = hash_tree(root)
    if not files:
        raise FrozenCorpusError(f"{root}: no files to freeze")
    identity, text = corpus_identity(files)
    identity = replace(identity, manifest=MANIFEST)
    (root / MANIFEST).write_text(text, encoding="utf-8")
    record = {"schema": SCHEMA, "suite": suite, "version": version, "corpus": identity.to_json(),
              "frozen_at": datetime.now(UTC).strftime("%Y-%m-%dT%H:%M:%SZ"), "sources": list(sources)}
    (root / CORPUS_JSON).write_text(json.dumps(record, indent=1, ensure_ascii=False) + "\n", encoding="utf-8")
    return identity


def load_identity(root: Path) -> dict[str, Any]:
    """corpus.json, after checking manifest.tsv still hashes to the identity it records."""
    record = json.loads((root / CORPUS_JSON).read_text(encoding="utf-8"))
    if record.get("schema") != SCHEMA:
        raise FrozenCorpusError(f"{root / CORPUS_JSON}: schema {record.get('schema')!r}, expected {SCHEMA}")
    identity, _ = corpus_identity(read_manifest(root))
    if identity.sha256 != record["corpus"]["sha256"]:
        raise FrozenCorpusError(f"{root}: manifest.tsv hashes to {identity.sha256}, "
                                f"corpus.json records {record['corpus']['sha256']}")
    return record


def verify(root: Path) -> list[str]:
    """Problems found rehashing every file against manifest.tsv; empty when the copy is intact."""
    load_identity(root)
    expected = {f.relpath: f for f in read_manifest(root)}
    actual = {f.relpath: f for f in hash_tree(root)}
    problems = [f"missing: {rel}" for rel in sorted(set(expected) - set(actual))]
    problems += [f"not in manifest: {rel}" for rel in sorted(set(actual) - set(expected))]
    problems += [f"changed: {rel}" for rel in sorted(set(expected) & set(actual)) if expected[rel] != actual[rel]]
    return problems


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = parser.add_subparsers(dest="command", required=True)
    make = sub.add_parser("manifest", help="hash every file and write manifest.tsv and corpus.json")
    make.add_argument("root", type=Path)
    make.add_argument("--suite", required=True)
    make.add_argument("--version", type=int, required=True)
    make.add_argument("--source", action="append", default=[], help="where the files came from (repeatable)")
    check = sub.add_parser("verify", help="rehash every file against manifest.tsv")
    check.add_argument("root", type=Path)
    args = parser.parse_args(argv)
    if args.command == "manifest":
        identity = write_manifest(args.root, args.suite, args.version, args.source)
        print(f"{args.suite} v{args.version}: {identity.files} files, {identity.bytes} bytes, corpus {identity.sha256}")
        return 0
    problems = verify(args.root)
    for problem in problems:
        print(problem)
    record = json.loads((args.root / CORPUS_JSON).read_text(encoding="utf-8"))
    corpus = record["corpus"]
    print(f"{record['suite']} v{record['version']}: {corpus['files']} files, corpus {corpus['sha256']}: "
          + ("FAILED" if problems else "verified"))
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
