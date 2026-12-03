"""Tiny Docling-dialect documents for the suite tests: one or two 1000x1000 pages, top-left boxes."""

from __future__ import annotations

from typing import Any

Box = tuple[float, float, float, float]


def prov(box: Box, page: int = 1, charspan: list[int] | None = None) -> dict[str, Any]:
    left, top, right, bottom = box
    out = {"page_no": page, "bbox": {"l": left, "t": top, "r": right, "b": bottom, "coord_origin": "TOPLEFT"}}
    if charspan is not None:
        out["charspan"] = charspan
    return out


def text_item(label: str, text: str, box: Box, parent: str = "#/body", page: int = 1,
              ref: str = "") -> dict[str, Any]:
    return {"label": label, "text": text, "orig": text, "parent": {"$ref": parent}, "self_ref": ref,
            "prov": [prov(box, page)]}


def cell(row: int, col: int, text: str, box: Box | None = None, col_span: int = 1) -> dict[str, Any]:
    out: dict[str, Any] = {"start_row_offset_idx": row, "end_row_offset_idx": row + 1,
                           "start_col_offset_idx": col, "end_col_offset_idx": col + col_span, "text": text}
    if box is not None:
        out["bbox"] = {"l": box[0], "t": box[1], "r": box[2], "b": box[3], "coord_origin": "TOPLEFT"}
    return out


def table(box: Box, cells: list[dict[str, Any]], page: int = 1) -> dict[str, Any]:
    rows = max((c["end_row_offset_idx"] for c in cells), default=0)
    cols = max((c["end_col_offset_idx"] for c in cells), default=0)
    return {"label": "table", "self_ref": "#/tables/0", "prov": [prov(box, page)],
            "data": {"num_rows": rows, "num_cols": cols, "table_cells": cells}}


def doc(texts: list[dict[str, Any]], tables: list[dict[str, Any]] | None = None,
        pictures: list[dict[str, Any]] | None = None, pages: int = 1) -> dict[str, Any]:
    return {"pages": {str(n): {"size": {"width": 1000, "height": 1000}, "page_no": n} for n in range(1, pages + 1)},
            "texts": texts, "tables": tables or [], "pictures": pictures or []}


def grid(values: list[list[str]], left: float = 100, top: float = 100, width: float = 100,
         height: float = 20) -> list[dict[str, Any]]:
    """A table's cells laid out on a regular grid, every cell boxed."""
    return [cell(r, c, text, (left + c * width, top + r * height, left + (c + 1) * width - 10, top + (r + 1) * height - 2))
            for r, row in enumerate(values) for c, text in enumerate(row)]
