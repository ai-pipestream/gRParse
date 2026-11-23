"""eval/suites/acm_table: truth freezing, cell F1 and the wrong-column check."""

from __future__ import annotations

import json
import tempfile
from pathlib import Path

from suites.acm_table import cells, columns, run, truth
from suites.tests.fixtures import cell, doc, grid, table

VALUES = [["Model", "P", "R"], ["A", "0.91", "0.80"], ["B", "0.85", "0.77"], ["C", "0.70", "0.66"]]


def reference_doc() -> dict:
    return doc([], tables=[table((100, 100, 400, 200), grid(VALUES))])


def frozen_truth(reference: dict) -> list[dict]:
    return truth.tables_of(reference)


def test_truth_keeps_the_reference_cells_as_written() -> None:
    tables = frozen_truth(reference_doc())
    assert len(tables) == 1 and tables[0]["page"] == 1 and tables[0]["box"] == [0.1, 0.1, 0.4, 0.2]
    assert (tables[0]["num_rows"], tables[0]["num_cols"]) == (4, 3)
    assert tables[0]["cells"][4] == {"row": 1, "row_end": 2, "col": 1, "col_end": 2, "column_header": False,
                                     "row_header": False, "text": "0.91"}


def test_the_reference_scores_perfectly_against_its_own_truth() -> None:
    found = cells.document_cells(reference_doc(), frozen_truth(reference_doc()))
    assert found["content"] == [12, 0, 0] and found["position"] == [12, 0, 0]
    assert cells.f1(*found["position"])["f1"] == 1.0


def test_a_shifted_column_keeps_content_but_loses_position() -> None:
    shifted = [row[:1] + [""] + row[1:] for row in VALUES]  # an empty column pushes P and R right
    candidate = doc([], tables=[table((100, 100, 400, 200), grid(shifted))])
    found = cells.document_cells(candidate, frozen_truth(reference_doc()))
    assert found["content"] == [12, 0, 0]
    assert found["position"] == [4, 8, 8]


def test_typography_differences_in_cells_still_match() -> None:
    candidate_values = [row[:] for row in VALUES]
    candidate_values[0][0] = "Mod\ufffeel"
    candidate = doc([], tables=[table((100, 100, 400, 200), grid(candidate_values))])
    assert cells.document_cells(candidate, frozen_truth(reference_doc()))["position"] == [12, 0, 0]


def test_a_missed_table_is_all_misses_and_an_extra_table_all_extras() -> None:
    elsewhere = doc([], tables=[table((100, 600, 400, 700), grid([["x", "y"]], top=600))])
    found = cells.document_cells(elsewhere, frozen_truth(reference_doc()))
    assert found["content"] == [0, 12, 2] and found["unmatched_candidate_tables"] == 1
    assert found["tables"][0]["candidate_table"] is None


def test_wrong_column_flags_a_number_sitting_in_the_next_column() -> None:
    cells_ = grid(VALUES)
    misplaced = next(c for c in cells_ if c["text"] == "0.70")
    misplaced["bbox"]["l"] += 100
    misplaced["bbox"]["r"] += 100  # the P value of row 3 drawn over column R
    found = columns.wrong_columns(table((100, 100, 400, 200), cells_))
    assert found["checked"] == 6 and found["flagged"] == [[3, 1, 2, "0.70"]] and not found["boxes_consistent"]
    assert columns.wrong_columns(table((100, 100, 400, 200), grid(VALUES)))["flagged"] == []


def test_wrong_column_with_a_cut_checks_only_rows_past_it() -> None:
    cells_ = grid(VALUES)
    for c in cells_:
        if c["start_row_offset_idx"] == 1 and c["start_col_offset_idx"] == 1:
            c["bbox"]["l"] += 100
            c["bbox"]["r"] += 100
    found = columns.wrong_columns(table((100, 100, 400, 200), cells_), cut=2)
    assert found["checked"] == 4 and found["flagged"] == []


def test_a_spanning_cell_is_never_checked() -> None:
    spanning = [cell(0, 0, "2024", (100, 100, 400, 120), col_span=3)] + grid(VALUES[1:], top=120)
    assert columns.wrong_columns(table((100, 100, 400, 200), spanning))["checked"] == 6


def test_run_scores_a_folder_and_counts_a_missing_document() -> None:
    with tempfile.TemporaryDirectory() as name:
        root = Path(name)
        (root / "cand" / "sub").mkdir(parents=True)
        (root / "cand" / "sub" / "a.json").write_text(json.dumps(reference_doc()))
        tables = {"sub/a": frozen_truth(reference_doc()), "sub/b": frozen_truth(reference_doc())}
        results = run.score(root / "cand", tables)
        s = results["summary"]
        assert s["missing_candidate"] == 1 and s["truth_tables"] == 2 and s["matched_tables"] == 1
        assert (s["content"]["tp"], s["content"]["fn"], s["position"]["fn"]) == (12, 12, 12)
