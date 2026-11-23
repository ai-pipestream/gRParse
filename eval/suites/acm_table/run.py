#!/usr/bin/env python3
"""Score a candidate run on the acm-table suite: cell F1 against truth and the wrong-column check.

    python3 eval/suites/acm_table/run.py --corpus /mnt/nas-corpus/eval/acm-table/v1 \\
        --candidate out/acm-table/grparse --out out/acm-table/score [--grparse-commit SHA]

Truth is the corpus's truth/tables.json (the reference tables' cells as
written, see truth.py). Passing the corpus's own docling/<version>/ folder as
the candidate must score F1 1.0, which checks the scorer against its truth.
Writes results.json and run.json.
"""

from __future__ import annotations

import argparse
import sys
from pathlib import Path

EVAL_DIR = Path(__file__).resolve().parents[2]
if str(EVAL_DIR) not in sys.path:
    sys.path.insert(0, str(EVAL_DIR))

from corpus.provenance import utc_now  # noqa: E402

from suites import runs  # noqa: E402
from suites.acm_table import cells, columns, truth  # noqa: E402

SUITE = "acm-table"


def score(candidate: Path, tables: dict[str, list[dict]]) -> dict:
    content, position = [0, 0, 0], [0, 0, 0]
    docs, missing, checked, flagged, failing = [], [], 0, 0, 0
    truth_tables = matched = extra_tables = 0
    for key in sorted(tables):
        doc = runs.read_json(candidate / f"{key}.json")
        truth_tables += len(tables[key])
        if doc is None:
            missing.append(key)
            misses = sum(1 for t in tables[key] for c in t["cells"] if cells.cell_text(c["text"]))
            content[1] += misses
            position[1] += misses
            continue
        found = cells.document_cells(doc, tables[key])
        content = [a + b for a, b in zip(content, found["content"])]
        position = [a + b for a, b in zip(position, found["position"])]
        matched += sum(1 for row in found["tables"] if row["candidate_table"] is not None)
        extra_tables += found["unmatched_candidate_tables"]
        column_rows = columns.document_columns(doc)
        checked += sum(r["checked"] for r in column_rows)
        flagged += sum(len(r["flagged"]) for r in column_rows)
        failing += sum(1 for r in column_rows if not r["boxes_consistent"])
        docs.append({"doc": key, "tables": found["tables"], "columns": column_rows})
    summary = {
        "documents": len(tables), "missing_candidate": len(missing), "truth_tables": truth_tables,
        "matched_tables": matched, "unmatched_candidate_tables": extra_tables,
        "content": {"tp": content[0], "fn": content[1], "fp": content[2], **cells.f1(*content)},
        "position": {"tp": position[0], "fn": position[1], "fp": position[2], **cells.f1(*position)},
        "wrong_column": {"checked_cells": checked, "flagged_cells": flagged,
                         "tables_over_10_percent": failing},
    }
    return {"suite": SUITE, "summary": summary, "documents": docs, "missing_candidate": missing}


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    runs.add_common_args(parser)
    parser.add_argument("--truth", type=Path, help="truth/tables.json outside a frozen corpus")
    args = parser.parse_args(argv)
    started = utc_now()
    truth_path = args.truth or (args.corpus / "truth" / "tables.json" if args.corpus else None)
    if truth_path is None:
        raise SystemExit("--corpus or --truth is required")
    results = score(args.candidate, truth.load(truth_path))
    record = runs.run_record(SUITE, args.corpus, args.candidate, truth_path, args.grparse_commit, started)
    runs.write_outputs(args.out, record, results)
    s = results["summary"]
    print(f"{SUITE}: {s['matched_tables']}/{s['truth_tables']} truth tables matched, content F1 {s['content']['f1']}, "
          f"position F1 {s['position']['f1']}, wrong-column {s['wrong_column']['flagged_cells']}/"
          f"{s['wrong_column']['checked_cells']} cells")
    return 0


if __name__ == "__main__":
    sys.exit(main())
