"""The numbers a suite run is judged on, flattened for history and comparison.

Every suite parses its corpus through eval/corpus, so every run has the
per-file parse view: each document's class (the directory holding it), its
status and whether it is clean by the battery rule (failed no check outside
``BATTERY_IGNORED_CHECKS``). Suites with a scorer add headline scores, each
with the direction that counts as better, and per-file score columns.
"""

from __future__ import annotations

import sys
from dataclasses import dataclass
from pathlib import Path
from typing import Any

EVAL_DIR = Path(__file__).resolve().parents[1]
if str(EVAL_DIR) not in sys.path:
    sys.path.insert(0, str(EVAL_DIR))

from corpus.analyze import BATTERY_IGNORED_CHECKS, doc_class, is_clean  # noqa: E402


@dataclass(frozen=True)
class Metric:
    name: str
    value: float | int | None
    higher_is_better: bool


@dataclass(frozen=True)
class FileRow:
    relpath: str
    doc_class: str
    status: str
    clean: bool
    failed_checks: tuple[str, ...]


def file_rows(journal: list[dict[str, Any]]) -> list[FileRow]:
    """One row per document of an analyze.load_journal result (deduplicated, statuses normalised)."""
    return [FileRow(relpath=r["relpath"], doc_class=r.get("doc_class") or doc_class(r["relpath"]),
                    status=r["status"], clean=is_clean(r, BATTERY_IGNORED_CHECKS),
                    failed_checks=tuple(r["failed_checks"]))
            for r in journal]


def class_clean(rows: list[FileRow]) -> dict[str, dict[str, int]]:
    """class -> evaluated and clean counts; skipped documents are not evaluated."""
    out: dict[str, dict[str, int]] = {}
    for row in rows:
        if row.status == "skipped":
            continue
        entry = out.setdefault(row.doc_class, {"evaluated": 0, "clean": 0})
        entry["evaluated"] += 1
        entry["clean"] += row.clean
    return dict(sorted(out.items()))


def parse_metrics(rows: list[FileRow]) -> list[Metric]:
    evaluated = [r for r in rows if r.status != "skipped"]
    clean = sum(r.clean for r in evaluated)
    success = sum(r.status in ("success", "partial_success") for r in evaluated)
    n = len(evaluated)
    return [Metric("clean_rate", round(clean / n, 6) if n else None, True),
            Metric("success_rate", round(success / n, 6) if n else None, True)]


def score_metrics(suite: str, results: dict[str, Any]) -> list[Metric]:
    """Headline scores from a suite scorer's results.json; empty for a suite without a scorer."""
    s = results.get("summary") or {}
    if suite == "acm-text":
        return [Metric("reference_words_in_candidate", s.get("reference_words_in_candidate"), True),
                Metric("candidate_words_in_reference", s.get("candidate_words_in_reference"), True),
                Metric("paragraph_order", s.get("paragraph_order"), True),
                Metric("leaked_words", s.get("leaked_words"), False)]
    if suite == "acm-table":
        return [Metric("content_f1", (s.get("content") or {}).get("f1"), True),
                Metric("position_f1", (s.get("position") or {}).get("f1"), True),
                Metric("wrong_column_cells", (s.get("wrong_column") or {}).get("flagged_cells"), False)]
    if suite == "acm-formula":
        cand = s.get("candidate") or {}
        return [Metric("formula_exact_share", cand.get("exact_share"), True),
                Metric("formula_median_distance", cand.get("median_distance"), False),
                Metric("formula_coverage", cand.get("coverage"), True)]
    return []


def score_columns(suite: str, results: dict[str, Any]) -> tuple[list[str], dict[str, list[Any]]]:
    """Per-file score columns keyed by document key (relpath without extension)."""
    if suite == "acm-text":
        cols = ["recall", "precision", "leaked_words", "paragraph_order"]
        return cols, {d["doc"]: [d.get(c) for c in cols] for d in results.get("documents") or []}
    if suite == "acm-table":
        cols = ["tables", "matched", "content_f1", "position_f1", "wrong_column"]
        rows = {}
        for d in results.get("documents") or []:
            tables = d.get("tables") or []
            matched = [t for t in tables if t.get("candidate_table") is not None]
            f1s = [t["content"]["f1"] for t in matched if t["content"]["f1"] is not None]
            pos = [t["position"]["f1"] for t in matched if t["position"]["f1"] is not None]
            rows[d["doc"]] = [len(tables), len(matched), mean(f1s), mean(pos),
                              sum(len(c["flagged"]) for c in d.get("columns") or [])]
        return cols, rows
    if suite == "acm-formula":
        cols = ["formulas", "exact", "wins", "losses", "ties"]
        rows: dict[str, list[Any]] = {}
        for f in results.get("formulas") or []:
            row = rows.setdefault(f["doc"], [0, 0, 0, 0, 0])
            row[0] += 1
            row[1] += bool(f.get("candidate") and f["candidate"]["exact"])
            row[2] += f.get("outcome") == "win"
            row[3] += f.get("outcome") == "loss"
            row[4] += f.get("outcome") == "tie"
        return cols, rows
    return [], {}


def mean(values: list[float]) -> float | None:
    return round(sum(values) / len(values), 4) if values else None
