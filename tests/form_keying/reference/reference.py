"""Run docling's geometric form field keying on page inputs and record the result.

The page inputs are plain JSON (see README.md): widgets, layout regions with
their text cells (flat, a child naming its parent), detected table cells and
printed rules, every box in top-left page coordinates. ``expected_for`` passes one page to
``docling.models.stages.form_field.keying.assign`` and returns everything
the C++ port is compared with: the values, key texts, candidates with their
features, the selection, the table slots, the integer program docling
handed to scipy (costs, rows, bounds), and what the form field stage plans to
do with the page (plan_reference.py).

Needs docling-slim, docling-core, scipy and numpy; no model files.
"""

from __future__ import annotations

import math
import time
from typing import Any

import scipy.optimize
from docling.datamodel.base_models import Cluster
from docling.models.stages.form_field.keying import assign
from docling.models.stages.form_field.keying import inputs as keying_inputs
from docling.models.stages.form_field.keying import regions as flat_regions
from docling_core.types.doc import BoundingBox, CoordOrigin, DocItemLabel, TableCell
from docling_core.types.doc.page import BoundingRectangle, PdfWidget, TextCell
from plan_reference import plan_for


def _box(coords: list[float]) -> BoundingBox:
    left, top, right, bottom = coords
    return BoundingBox(l=left, t=top, r=right, b=bottom, coord_origin=CoordOrigin.TOPLEFT)


def _rect(coords: list[float]) -> BoundingRectangle:
    return BoundingRectangle.from_bounding_box(_box(coords))


def _coords(box: BoundingBox) -> list[float]:
    return [box.l, box.t, box.r, box.b]


def docling_page(page: dict[str, Any]):
    """The page as the arguments of ``assign``."""
    widgets = [
        PdfWidget(
            index=i,
            rect=_rect(w["box"]),
            widget_text=w.get("text"),
            widget_field_name=w.get("name"),
            widget_field_type=w.get("type"),
            widget_field_flags=w.get("flags", 0),
        )
        for i, w in enumerate(page["widgets"])
    ]
    by_id = {
        r["id"]: Cluster(
            id=r["id"],
            label=DocItemLabel(r["label"]),
            bbox=_box(r["box"]),
            cells=[
                TextCell(
                    index=c["index"],
                    rect=_rect(c["box"]),
                    text=c["text"],
                    orig=c["text"],
                    from_ocr=False,
                )
                for c in r["cells"]
            ],
        )
        for r in page["regions"]
    }
    # The layout's own shape: the page's clusters, each holding its children.
    clusters = []
    for r in page["regions"]:
        parent = r.get("parent")
        if parent is None:
            clusters.append(by_id[r["id"]])
        else:
            by_id[parent].children.append(by_id[r["id"]])
    table_cells = {
        t["id"]: [
            TableCell(
                bbox=None if c["box"] is None else _box(c["box"]),
                row_span=c["rows"][1] - c["rows"][0],
                col_span=c["cols"][1] - c["cols"][0],
                start_row_offset_idx=c["rows"][0],
                end_row_offset_idx=c["rows"][1],
                start_col_offset_idx=c["cols"][0],
                end_col_offset_idx=c["cols"][1],
                text=c["text"],
            )
            for c in t["cells"]
        ]
        for t in page["tables"]
    }
    rules = [_box(r) for r in page.get("rules", [])]
    return widgets, clusters, table_cells, page["page_height"], rules


def _scope(scope) -> list[int | None]:
    return [scope.table, scope.cell]


def _finite(value: float) -> float | None:
    return None if math.isinf(value) else float(value)


# How long each solver call took, for watching the distance to docling's
# 10 second limit: a page that reaches it is keyed differently on a slower
# machine and cannot be a reference.
solve_seconds: list[float] = []


def expected_for(page: dict[str, Any]) -> dict[str, Any]:
    """Docling's assignment for the page, and the integer program behind it."""
    widgets, clusters, table_cells, height, rules = docling_page(page)
    model: dict[str, Any] | None = None
    real_milp = scipy.optimize.milp

    def recording_milp(c, *, integrality, bounds, constraints, options):
        nonlocal model
        matrix = constraints.A.tocsr()
        rows = []
        for r in range(matrix.shape[0]):
            start, end = matrix.indptr[r], matrix.indptr[r + 1]
            pairs = sorted(zip(matrix.indices[start:end].tolist(), matrix.data[start:end].tolist()))
            rows.append([[int(col), float(v)] for col, v in pairs])
        started = time.perf_counter()
        result = real_milp(c, integrality=integrality, bounds=bounds, constraints=constraints, options=dict(options))
        solve_seconds.append(time.perf_counter() - started)
        model = {
            "costs": [float(v) for v in c],
            "rows": rows,
            "lower": [_finite(v) for v in constraints.lb],
            "upper": [_finite(v) for v in constraints.ub],
            "status": int(result.status),
            "x": None if result.x is None else [float(v) for v in result.x],
        }
        return result

    scipy.optimize.milp = recording_milp
    try:
        assignment = assign(widgets, clusters, table_cells, height, rules)
    finally:
        scipy.optimize.milp = real_milp
    read = keying_inputs.inputs(widgets, flat_regions(clusters), table_cells, height)
    index_of = {id(w): i for i, w in enumerate(widgets)}
    return {
        "status": assignment.solver_status,
        "h": read.h,
        "values": [
            {"widget": index_of[id(v.native)], "box": _coords(v.bbox), "scope": _scope(v.scope)}
            for v in assignment.values
        ],
        "key_texts": [
            {
                "text": k.text,
                "box": _coords(k.bbox),
                "atoms": list(k.atoms),
                "scope": _scope(k.scope),
                "label": None if k.layout_label is None else k.layout_label.value,
                "fragment": bool(k.fragment),
                "stack": bool(k.stack),
            }
            for k in assignment.key_texts
        ],
        "candidates": [
            {
                "members": list(c.members),
                "key": c.key,
                "kind": c.kind,
                "features": [[name, float(value)] for name, value in c.features.items()],
                "cost": float(c.cost),
                "side": c.side,
                "hint": c.hint,
            }
            for c in assignment.candidates
        ],
        "selected": list(assignment.selected),
        "slots": [[i, s.table, list(s.rows), list(s.columns), s.key] for i, s in sorted(assignment.slots.items())],
        "sources": [
            [atom, sorted([list(pair) for pair in found])] for atom, found in sorted(assignment.sources.items())
        ],
        "painted": sorted([list(pair) for pair in assignment.painted_cells]),
        "model": model,
        "plan": plan_for(assignment, docling_page(page)[1]),
    }
