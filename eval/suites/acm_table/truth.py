#!/usr/bin/env python3
"""Table truth for the acm-table suite: every reference table's cells, frozen to one JSON file.

    python3 eval/suites/acm_table/truth.py <reference_json_dir> <truth/tables.json>

Per document (keyed by relpath without extension) and per table: the page,
the table box (page fractions, top-left origin), the grid shape and every
cell with its row and column span, header flags and text as the reference
wrote it. Documents without a table are left out. The suite never edits
this text; folding for comparison happens when scoring.
"""

from __future__ import annotations

import json
import sys
from pathlib import Path
from typing import Any

EVAL_DIR = Path(__file__).resolve().parents[2]
if str(EVAL_DIR) not in sys.path:
    sys.path.insert(0, str(EVAL_DIR))

from suites import runs  # noqa: E402
from suites.geometry import first_page_box  # noqa: E402

SCHEMA = "grparse.eval.acm-table-truth/1"


def cell_record(cell: dict[str, Any]) -> dict[str, Any]:
    return {"row": int(cell.get("start_row_offset_idx") or 0), "row_end": int(cell.get("end_row_offset_idx") or 0),
            "col": int(cell.get("start_col_offset_idx") or 0), "col_end": int(cell.get("end_col_offset_idx") or 0),
            "column_header": bool(cell.get("column_header")), "row_header": bool(cell.get("row_header")),
            "text": cell.get("text") or ""}


def tables_of(doc: dict[str, Any]) -> list[dict[str, Any]]:
    out = []
    for table in doc.get("tables") or []:
        located = first_page_box(doc, table)
        data = table.get("data") or {}
        if located is None:
            continue
        out.append({"self_ref": table.get("self_ref"), "page": located[0], "box": [round(v, 6) for v in located[1]],
                    "num_rows": int(data.get("num_rows") or 0), "num_cols": int(data.get("num_cols") or 0),
                    "cells": [cell_record(c) for c in data.get("table_cells") or []]})
    return out


def build(reference: Path) -> dict[str, Any]:
    documents = {}
    for key, doc in runs.iter_documents(reference):
        tables = tables_of(doc)
        if tables:
            documents[key] = tables
    return {"schema": SCHEMA, "documents": documents}


def load(path: Path) -> dict[str, list[dict[str, Any]]]:
    data = json.loads(path.read_text(encoding="utf-8"))
    if data.get("schema") != SCHEMA:
        raise SystemExit(f"{path}: schema {data.get('schema')!r}, expected {SCHEMA}")
    return data["documents"]


def main(argv: list[str] | None = None) -> int:
    argv = sys.argv[1:] if argv is None else argv
    if len(argv) != 2:
        print(__doc__, file=sys.stderr)
        return 2
    truth = build(Path(argv[0]))
    Path(argv[1]).parent.mkdir(parents=True, exist_ok=True)
    Path(argv[1]).write_text(json.dumps(truth, indent=1, ensure_ascii=False) + "\n", encoding="utf-8")
    tables = sum(len(t) for t in truth["documents"].values())
    cells = sum(len(t["cells"]) for ts in truth["documents"].values() for t in ts)
    print(f"{len(truth['documents'])} documents, {tables} tables, {cells} cells")
    return 0


if __name__ == "__main__":
    sys.exit(main())
