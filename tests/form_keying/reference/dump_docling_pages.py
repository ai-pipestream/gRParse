"""Dump the keying inputs of real PDF forms, as docling's own pipeline builds them.

    python dump_docling_pages.py real-pages-inputs.json form1.pdf form2.pdf ...
    python dump_docling_pages.py --documents out-dir real-pages-inputs.json form1.pdf ...

Runs docling's full PDF pipeline (layout and table models, so this needs the
whole docling install and its model files, not the slim one the synthetic
fixtures get by with) with form_field_keying="geometric", and records what the
form field stage hands to keying.assign on every page that has widgets: the
widgets, the layout clusters with their text cells (flat, a child naming its
parent), the detected table cells
and the printed rules, all in top-left coordinates as the C++ port takes them.

Beside each page it keeps what the pipeline's own call answered (status,
selection, chosen key texts) under "pipeline"; build_fixture.py replays the
dumped page through assign again and refuses to write a fixture if the two
disagree, so a dump that lost something cannot become a reference. With
--documents it also writes each converted DoclingDocument as
<out-dir>/<pdf name>.docling.json, for comparing whole parses.
"""

from __future__ import annotations

import json
import sys
import threading
from pathlib import Path
from typing import Any

from docling.datamodel.base_models import InputFormat
from docling.datamodel.pipeline_options import PdfPipelineOptions
from docling.document_converter import DocumentConverter, PdfFormatOption
from docling.models.stages.form_field import form_field_model
from docling.models.stages.form_field.keying.inputs import regions

_current = threading.local()
_pages: list[dict[str, Any]] = []
_lock = threading.Lock()
_original_stage_assign = form_field_model._assign
_original_assign = form_field_model.assign


def _coords(box) -> list[float]:
    return [box.l, box.t, box.r, box.b]


def _top_left(rect, page_height: float) -> list[float]:
    # The conversion keying.inputs applies, so the replay starts from the
    # same numbers.
    return _coords(rect.to_bounding_box().to_top_left_origin(page_height))


def _page_inputs(widgets, clusters, table_cells, page_height, rules) -> dict[str, Any]:
    flat = regions(clusters)
    parent = {child.id: cluster.id for cluster in flat for child in cluster.children}
    return {
        "page_height": page_height,
        "widgets": [
            {
                "box": _top_left(w.rect, page_height),
                "text": w.widget_text,
                "name": w.widget_field_name,
                "type": w.widget_field_type,
                "flags": w.widget_field_flags,
            }
            for w in widgets
        ],
        "regions": [
            {
                "id": cluster.id,
                "label": cluster.label.value,
                "box": _coords(cluster.bbox),
                "parent": parent.get(cluster.id),
                "cells": [
                    {
                        "index": cell.index,
                        "text": cell.text,
                        "box": _top_left(cell.rect, page_height),
                    }
                    for cell in cluster.cells
                ],
            }
            for cluster in flat
        ],
        "tables": [
            {
                "id": table_id,
                "cells": [
                    {
                        "box": None if cell.bbox is None else _coords(cell.bbox.to_top_left_origin(page_height)),
                        "rows": [cell.start_row_offset_idx, cell.end_row_offset_idx],
                        "cols": [cell.start_col_offset_idx, cell.end_col_offset_idx],
                        "text": cell.text,
                    }
                    for cell in cells
                ],
            }
            for table_id, cells in table_cells.items()
        ],
        "rules": [_coords(rule) for rule in rules or []],
    }


def _recording_assign(widgets, clusters, table_cells, page_height, rules=None):
    assignment = _original_assign(widgets, clusters, table_cells, page_height, rules)
    page = _page_inputs(widgets, clusters, table_cells, page_height, rules)
    page["name"] = getattr(_current, "name", "page")
    page["pipeline"] = {
        "status": assignment.solver_status,
        "selected": sorted(assignment.selected),
        "keys": [assignment.key_texts[assignment.candidates[i].key].text for i in sorted(assignment.selected)],
    }
    with _lock:
        _pages.append(page)
    return assignment


def _recording_stage_assign(page, trees=None):
    _current.name = f"{_current_document()}#{page.page_no}"
    return _original_stage_assign(page, trees)


_document = "document"


def _current_document() -> str:
    return _document


def main() -> None:
    global _document
    arguments = sys.argv[1:]
    documents: Path | None = None
    if arguments[:1] == ["--documents"] and len(arguments) > 1:
        documents = Path(arguments[1])
        documents.mkdir(parents=True, exist_ok=True)
        arguments = arguments[2:]
    if len(arguments) < 2:
        raise SystemExit(__doc__)
    out, paths = arguments[0], [Path(p) for p in arguments[1:]]
    form_field_model.assign = _recording_assign
    form_field_model._assign = _recording_stage_assign
    options = PdfPipelineOptions(do_ocr=False, extract_form_fields=True, form_field_keying="geometric")
    converter = DocumentConverter(format_options={InputFormat.PDF: PdfFormatOption(pipeline_options=options)})
    for path in paths:
        _document = path.name
        before = len(_pages)
        result = converter.convert(path)
        if documents is not None:
            result.document.save_as_json(documents / f"{path.name}.docling.json")
        print(f"{path.name}: {len(_pages) - before} pages with widgets", file=sys.stderr)
    _pages.sort(key=lambda page: (page["name"].rsplit("#", 1)[0], int(page["name"].rsplit("#", 1)[1])))
    with open(out, "w", encoding="utf-8") as handle:
        json.dump({"pages": _pages}, handle, ensure_ascii=False, separators=(",", ":"))
        handle.write("\n")
    print(f"{len(_pages)} pages -> {out}", file=sys.stderr)


if __name__ == "__main__":
    main()
