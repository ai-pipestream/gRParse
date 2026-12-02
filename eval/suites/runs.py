"""What every suite run shares: finding documents and recording run.json.

Documents are Docling-dialect JSON files keyed by their path relative to a
directory with ``.json`` in place of the input's extension, so the candidate
for ``docs/a/b.pdf`` is ``<candidate>/a/b.json`` and its reference is
``docling/<version>/a/b.json``. A preview run folder (``manifest.json`` plus
``docs/<id>/ours.json`` and ``docling.json``) is read as well.

``run.json`` beside a suite's results records the suite and corpus identity
(checked against manifest.tsv), the candidate and reference, the gRParse
commit when given (never guessed), the eval harness commit and the host,
with the helpers eval/corpus uses for its own run.json.
"""

from __future__ import annotations

import json
import os
import sys
from collections.abc import Iterator
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

EVAL_DIR = Path(__file__).resolve().parents[1]
if str(EVAL_DIR) not in sys.path:
    sys.path.insert(0, str(EVAL_DIR))

from corpus.provenance import harness_provenance, host_provenance, utc_now  # noqa: E402

from suites import frozen  # noqa: E402

SCHEMA = "grparse.eval.suite-run/1"
REPO = EVAL_DIR.parent


@dataclass(frozen=True)
class DocPair:
    key: str
    candidate: dict[str, Any]
    reference: dict[str, Any]


@dataclass
class Loaded:
    pairs: list[DocPair] = field(default_factory=list)
    missing_candidate: list[str] = field(default_factory=list)
    missing_reference: list[str] = field(default_factory=list)
    unreadable: list[str] = field(default_factory=list)


def read_json(path: Path) -> dict[str, Any] | None:
    try:
        data = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return None
    return data if isinstance(data, dict) else None


def json_keys(root: Path) -> set[str]:
    return {p.relative_to(root).with_suffix("").as_posix() for p in root.rglob("*.json")
            if not p.name.endswith(".meta.json")}


def load_dirs(candidate: Path, reference: Path, keys: set[str] | None = None) -> Loaded:
    """Pairs every reference document with the candidate document at the same key."""
    out = Loaded()
    wanted = sorted(keys if keys is not None else json_keys(reference))
    for key in wanted:
        ref_path, cand_path = reference / f"{key}.json", candidate / f"{key}.json"
        if not ref_path.is_file():
            out.missing_reference.append(key)
            continue
        if not cand_path.is_file():
            out.missing_candidate.append(key)
            continue
        ref, cand = read_json(ref_path), read_json(cand_path)
        if ref is None or cand is None:
            out.unreadable.append(key)
            continue
        out.pairs.append(DocPair(key, cand, ref))
    return out


def load_preview(root: Path) -> Loaded:
    """A preview run: manifest.json names each document, docs/<id>/ holds both sides."""
    out = Loaded()
    for meta in json.loads((root / "manifest.json").read_text(encoding="utf-8"))["documents"]:
        if not meta.get("id"):
            continue
        folder, key = root / "docs" / meta["id"], Path(meta.get("path") or meta.get("name") or meta["id"]).stem
        cand, ref = read_json(folder / "ours.json"), read_json(folder / "docling.json")
        if cand is None:
            out.missing_candidate.append(key)
        elif ref is None:
            out.missing_reference.append(key)
        else:
            out.pairs.append(DocPair(key, cand, ref))
    return out


def iter_documents(root: Path) -> Iterator[tuple[str, dict[str, Any]]]:
    for key in sorted(json_keys(root)):
        doc = read_json(root / f"{key}.json")
        if doc is not None:
            yield key, doc


def doc_keys(corpus: Path) -> set[str]:
    """Keys of a frozen corpus's inputs: docs/ relpaths without their extension."""
    docs = corpus / "docs"
    return {p.relative_to(docs).with_suffix("").as_posix() for p in docs.rglob("*") if p.is_file()}


def reference_dir(corpus: Path, version: str | None) -> Path:
    """docling/<version>/ of a frozen corpus; the only one when no version is named."""
    root = corpus / "docling"
    versions = sorted(p.name for p in root.iterdir() if p.is_dir()) if root.is_dir() else []
    if version:
        if version not in versions:
            raise SystemExit(f"{root}: no reference {version!r} (have {', '.join(versions) or 'none'})")
        return root / version
    if len(versions) != 1:
        raise SystemExit(f"{root}: name the reference with --reference (have {', '.join(versions) or 'none'})")
    return root / versions[0]


def run_record(suite: str, corpus: Path | None, candidate: Path, reference: Path | None,
               grparse_commit: str | None, started_at: str) -> dict[str, Any]:
    harness, host = harness_provenance(REPO), host_provenance()
    record: dict[str, Any] = {
        "schema": SCHEMA, "suite": suite, "started_at": started_at, "finished_at": utc_now(),
        "candidate": str(candidate), "reference": str(reference) if reference else None,
        "grparse": {"commit": grparse_commit,
                    "source": "--grparse-commit" if grparse_commit else "not recorded: no --grparse-commit"},
        "harness": {"commit": harness.commit, "eval_dirty": harness.eval_dirty},
        "host": {"hostname": host.hostname, "platform": host.platform, "python": host.python},
        "corpus": None,
    }
    if corpus is not None:
        frozen_record = frozen.load_identity(corpus)
        record["corpus"] = {"path": str(corpus), "suite": frozen_record["suite"],
                            "version": frozen_record["version"], **frozen_record["corpus"]}
    return record


def write_outputs(out: Path, record: dict[str, Any], results: dict[str, Any]) -> None:
    out.mkdir(parents=True, exist_ok=True)
    for name, data in (("results.json", results), ("run.json", record)):
        tmp = out / f".{name}.tmp.{os.getpid()}"
        tmp.write_text(json.dumps(data, indent=1, sort_keys=True, ensure_ascii=False) + "\n", encoding="utf-8")
        os.replace(tmp, out / name)


def add_common_args(parser: Any) -> None:
    parser.add_argument("--corpus", type=Path, help="the frozen corpus folder (<root>/eval/<suite>/v<N>)")
    parser.add_argument("--candidate", type=Path, required=True,
                        help="candidate JSON folder: one <relpath>.json per input under docs/")
    parser.add_argument("--reference", help="docling/<version> to compare against (default: the only one)")
    parser.add_argument("--reference-dir", type=Path, help="a reference JSON folder outside a frozen corpus")
    parser.add_argument("--out", type=Path, required=True, help="folder for results.json and run.json")
    parser.add_argument("--grparse-commit", help="the gRParse commit that produced the candidate")


def resolve_reference(args: Any) -> Path:
    if args.reference_dir:
        return args.reference_dir
    if args.corpus is None:
        raise SystemExit("--corpus or --reference-dir is required")
    return reference_dir(args.corpus, args.reference)


def unpaired(loaded: Loaded) -> dict[str, list[str]]:
    return {"missing_candidate": loaded.missing_candidate, "missing_reference": loaded.missing_reference,
            "unreadable": loaded.unreadable}
