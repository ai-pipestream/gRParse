"""Wrong-column check: numeric cells whose box sits in another column.

Per table, the centre of each column is the median horizontal centre of its
numeric single-column cells (cell boxes, in the document's own units). A
numeric single-column cell is flagged when it sits more than SLACK units
nearer another column's centre than its own. With ``cut`` (a row index) the
centres come from the rows above the cut and only cells at or past the cut
are checked, which tells a decode that continued a table past a truncation
point whether its added cells landed in their columns.

A table whose cell boxes sit off their words can flag cells that hold the
right text; "boxes-consistent" means at most 10% of checked cells flag.
"""

from __future__ import annotations

import re
import statistics
from typing import Any

NUMBER = re.compile(r"\d")
SLACK = 8.0
CONSISTENT_SHARE = 0.10


def single(cell: dict[str, Any]) -> bool:
    return int(cell["end_col_offset_idx"]) - int(cell["start_col_offset_idx"]) == 1


def centre(cell: dict[str, Any]) -> float:
    return (float(cell["bbox"]["l"]) + float(cell["bbox"]["r"])) / 2


def numeric(cell: dict[str, Any]) -> bool:
    return single(cell) and bool(NUMBER.search(cell.get("text") or "")) and bool(cell.get("bbox"))


def column_centres(cells: list[dict[str, Any]]) -> dict[int, float]:
    by_col: dict[int, list[float]] = {}
    for cell in cells:
        if numeric(cell):
            by_col.setdefault(int(cell["start_col_offset_idx"]), []).append(centre(cell))
    return {col: statistics.median(xs) for col, xs in by_col.items()}


def wrong_columns(table: dict[str, Any], cut: int | None = None) -> dict[str, Any]:
    """checked, flagged (row, col, nearest col, text) and the boxes-consistent verdict for one table."""
    cells = (table.get("data") or {}).get("table_cells") or []
    if cut is None:
        basis, checked_cells = cells, cells
    else:
        basis = [c for c in cells if int(c["start_row_offset_idx"]) < cut]
        checked_cells = [c for c in cells if int(c["start_row_offset_idx"]) >= cut]
    centres = column_centres(basis)
    checked = [c for c in checked_cells if numeric(c)]
    flagged = []
    for cell in checked if centres else []:
        x, col = centre(cell), int(cell["start_col_offset_idx"])
        near = min(centres, key=lambda k: abs(centres[k] - x))
        if near != col and (col not in centres or abs(centres[col] - x) - abs(centres[near] - x) > SLACK):
            flagged.append([int(cell["start_row_offset_idx"]), col, near, (cell.get("text") or "")[:40]])
    share = len(flagged) / len(checked) if checked else 0.0
    return {"checked": len(checked), "flagged": flagged, "share": round(share, 4),
            "boxes_consistent": share <= CONSISTENT_SHARE}


def document_columns(doc: dict[str, Any], cuts: dict[int, int] | None = None) -> list[dict[str, Any]]:
    """One row per table that has numeric cells to check; cuts maps a table index to its cut row."""
    out = []
    for index, table in enumerate(doc.get("tables") or []):
        found = wrong_columns(table, (cuts or {}).get(index))
        if found["checked"]:
            out.append({"table": index, **found})
    return out
