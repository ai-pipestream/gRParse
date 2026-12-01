"""Cell F1 of a candidate's tables against frozen truth tables.

Tables pair one to one per page by box (IoU 0.5, page fractions). For each
pair two multisets are compared:

- content: the folded text of every non-empty cell
- position: (row, column, folded text) of every non-empty cell, so a value
  in the wrong row or column counts as both a miss and an extra

A truth table with no candidate table adds all its cells as misses; a
candidate table with no truth table adds all its cells as extras. F1 is
computed from the summed counts (micro average over cells).
"""

from __future__ import annotations

import sys
from collections import Counter, defaultdict
from pathlib import Path
from typing import Any

EVAL_DIR = Path(__file__).resolve().parents[2]
if str(EVAL_DIR) not in sys.path:
    sys.path.insert(0, str(EVAL_DIR))

from suites.geometry import first_page_box, match_one_to_one  # noqa: E402
from suites.typography import cell_text  # noqa: E402


def truth_cells(table: dict[str, Any]) -> tuple[Counter[str], Counter[tuple[int, int, str]]]:
    content: Counter[str] = Counter()
    position: Counter[tuple[int, int, str]] = Counter()
    for cell in table["cells"]:
        text = cell_text(cell["text"])
        if text:
            content[text] += 1
            position[(cell["row"], cell["col"], text)] += 1
    return content, position


def candidate_cells(table: dict[str, Any]) -> tuple[Counter[str], Counter[tuple[int, int, str]]]:
    content: Counter[str] = Counter()
    position: Counter[tuple[int, int, str]] = Counter()
    for cell in (table.get("data") or {}).get("table_cells") or []:
        text = cell_text(cell.get("text") or "")
        if text:
            content[text] += 1
            position[(int(cell.get("start_row_offset_idx") or 0), int(cell.get("start_col_offset_idx") or 0), text)] += 1
    return content, position


def counts(truth: Counter, got: Counter) -> list[int]:
    hit = sum((truth & got).values())
    return [hit, sum(truth.values()) - hit, sum(got.values()) - hit]


def f1(tp: int, fn: int, fp: int) -> dict[str, float | None]:
    precision = tp / (tp + fp) if tp + fp else None
    recall = tp / (tp + fn) if tp + fn else None
    score = 2 * tp / (2 * tp + fp + fn) if tp + fp + fn else None
    return {"precision": round(precision, 4) if precision is not None else None,
            "recall": round(recall, 4) if recall is not None else None,
            "f1": round(score, 4) if score is not None else None}


def document_cells(doc: dict[str, Any], truth: list[dict[str, Any]]) -> dict[str, Any]:
    """Per-table rows and summed [tp, fn, fp] for content and position over one document."""
    located = [(i, first_page_box(doc, t)) for i, t in enumerate(doc.get("tables") or [])]
    candidates = defaultdict(list)
    for index, found in located:
        if found is not None:
            candidates[found[0]].append((index, found[1]))
    truths = defaultdict(list)
    for index, table in enumerate(truth):
        truths[table["page"]].append((index, tuple(table["box"])))
    content, position, rows = [0, 0, 0], [0, 0, 0], []
    matched_candidates: set[int] = set()
    for page, wanted in truths.items():
        have = candidates.get(page, [])
        pairs = match_one_to_one([b for _, b in wanted], [b for _, b in have])
        for w, (t_index, _) in enumerate(wanted):
            t_content, t_position = truth_cells(truth[t_index])
            if w in pairs:
                c_index = have[pairs[w]][0]
                matched_candidates.add(c_index)
                c_content, c_position = candidate_cells(doc["tables"][c_index])
            else:
                c_index, c_content, c_position = None, Counter(), Counter()
            table_content, table_position = counts(t_content, c_content), counts(t_position, c_position)
            content = [a + b for a, b in zip(content, table_content)]
            position = [a + b for a, b in zip(position, table_position)]
            data = doc["tables"][c_index]["data"] if c_index is not None else {}
            rows.append({"truth_table": t_index, "candidate_table": c_index, "page": page,
                         "truth_shape": [truth[t_index]["num_rows"], truth[t_index]["num_cols"]],
                         "candidate_shape": [data.get("num_rows"), data.get("num_cols")] if data else None,
                         "content": f1(*table_content), "position": f1(*table_position)})
    for index, _ in located:
        if index not in matched_candidates:
            extra_content, extra_position = candidate_cells(doc["tables"][index])
            content[2] += sum(extra_content.values())
            position[2] += sum(extra_position.values())
    return {"tables": rows, "content": content, "position": position,
            "unmatched_candidate_tables": len(located) - len(matched_candidates)}
