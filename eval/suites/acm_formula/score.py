"""Score formula LaTeX against frozen arXiv truth, candidate and reference side by side.

Each truth formula is looked up in a side's document by box: the formula
item on the same page whose box overlaps the truth box most, at IoU 0.5 or
more. Its text goes through latex_norm.math_from_reply (a reply wrapped in
prose or fences gives its display block) and then latex_norm.score: exact
token match after normalisation and token edit distance (0 identical, 1
nothing shared). A side with no formula there has no score for that formula
(coverage counts it).

Per formula the candidate wins when its distance is lower than the
reference's, loses when higher, ties when equal. A side with no score loses
to a side that has one; when neither has one the formula is skipped.
"""

from __future__ import annotations

import statistics
import sys
from pathlib import Path
from typing import Any

EVAL_DIR = Path(__file__).resolve().parents[2]
if str(EVAL_DIR) not in sys.path:
    sys.path.insert(0, str(EVAL_DIR))

from suites.acm_formula import latex_norm  # noqa: E402
from suites.geometry import first_page_box, iou  # noqa: E402

MATCH_IOU = 0.5


def formula_at(doc: dict[str, Any] | None, page: int, box: tuple[float, float, float, float]) -> dict[str, Any] | None:
    if not doc:
        return None
    best, best_iou = None, MATCH_IOU
    for item in doc.get("texts") or []:
        if item.get("label") != "formula":
            continue
        located = first_page_box(doc, item)
        if located and located[0] == page and (score := iou(located[1], box)) >= best_iou:
            best, best_iou = item, score
    return best


def side_score(truth: str, item: dict[str, Any] | None) -> dict[str, Any] | None:
    if item is None:
        return None
    latex = latex_norm.math_from_reply(item.get("text") or "")
    distance, exact = latex_norm.score(truth, latex)
    return {"latex": latex, "distance": round(distance, 4), "exact": exact}


def outcome(candidate: dict[str, Any] | None, reference: dict[str, Any] | None) -> str | None:
    if candidate is None and reference is None:
        return None
    if reference is None:
        return "win"
    if candidate is None:
        return "loss"
    if candidate["distance"] < reference["distance"]:
        return "win"
    return "loss" if candidate["distance"] > reference["distance"] else "tie"


def score_formulas(formulas: list[dict[str, Any]], candidate: dict[str, dict | None],
                   reference: dict[str, dict | None]) -> list[dict[str, Any]]:
    """One row per truth formula; candidate and reference map a doc key to its document (None if absent)."""
    rows = []
    for f in formulas:
        box = tuple(f["box"])
        cand = side_score(f["truth"], formula_at(candidate.get(f["doc"]), f["page"], box))
        ref = side_score(f["truth"], formula_at(reference.get(f["doc"]), f["page"], box))
        rows.append({"id": f["id"], "doc": f["doc"], "page": f["page"], "truth": f["truth"],
                     "candidate": cand, "reference": ref, "outcome": outcome(cand, ref)})
    return rows


def side_summary(rows: list[dict[str, Any]], side: str) -> dict[str, Any]:
    got = [r[side] for r in rows if r[side] is not None]
    distances = [g["distance"] for g in got]
    return {"scored": len(got), "coverage": round(len(got) / len(rows), 4) if rows else None,
            "exact": sum(g["exact"] for g in got),
            "exact_share": round(sum(g["exact"] for g in got) / len(rows), 4) if rows else None,
            "median_distance": round(statistics.median(distances), 4) if distances else None,
            "mean_distance": round(statistics.mean(distances), 4) if distances else None}


def summary(rows: list[dict[str, Any]]) -> dict[str, Any]:
    outcomes = [r["outcome"] for r in rows]
    return {"formulas": len(rows), "candidate": side_summary(rows, "candidate"),
            "reference": side_summary(rows, "reference"),
            "wins": outcomes.count("win"), "losses": outcomes.count("loss"), "ties": outcomes.count("tie"),
            "neither": outcomes.count(None)}
