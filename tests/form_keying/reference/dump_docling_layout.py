"""Record what Docling's layout stage post-processes on each page with widgets.

    python dump_docling_layout.py real-pages-inputs.json real-layout-inputs.json form1.pdf form2.pdf

Runs Docling's PDF pipeline on each document and writes, for every page named
in real-pages-inputs.json (the pages with widgets, dump_docling_pages.py), a
page input for blocks_reference.py: the clusters the
layout model answered with (as LayoutPostprocessor receives them), the page's
text cells, and under "pipeline" the clusters postprocess() returned, which
build_blocks_fixture.py checks its replay against. Boxes are rounded to
0.001 pt and confidences to 0.00001, top-left origin.
"""

from __future__ import annotations

import json
import sys
from pathlib import Path

from docling.datamodel.base_models import InputFormat
from docling.datamodel.pipeline_options import PdfPipelineOptions
from docling.document_converter import DocumentConverter, PdfFormatOption
from docling.models.stages.layout import layout_postprocessing_model as stage

_pages: list[dict] = []
_document = ""
_wanted: set[int] = set()


def _box(box) -> list[float]:
    return [round(box.l, 3), round(box.t, 3), round(box.r, 3), round(box.b, 3)]


class _Recording(stage.LayoutPostprocessor):
    def __init__(self, page, clusters, options):
        super().__init__(page, clusters, options)
        self._page = page
        self._cells = list(page.cells)
        self._detections = [
            {"label": str(c.label.value), "confidence": round(float(c.confidence), 5), "box": _box(c.bbox)}
            for c in clusters
        ]
        if [c.id for c in clusters] != list(range(len(clusters))):
            raise SystemExit(f"{_document}: cluster ids are not the clusters' places in the list")

    def postprocess(self):
        result = super().postprocess()
        number = self._page.page_no  # one-based
        if number in _wanted:
            height = self._page.size.height
            place = {id(cell): at for at, cell in enumerate(self._cells)}
            _pages.append(
                {
                    "name": f"{_document}#{number}",
                    "page": [self._page.size.width, height],
                    "detections": self._detections,
                    "cells": [
                        {"index": at, "text": cell.text, "box": _box(cell.rect.to_bounding_box().to_top_left_origin(height))}
                        for at, cell in enumerate(self._cells)
                    ],
                    "pipeline": [
                        {
                            "id": cluster.id,
                            "label": str(cluster.label.value),
                            "box": _box(cluster.bbox),
                            "cells": sorted(place[id(cell)] for cell in cluster.cells),
                        }
                        for cluster in result
                    ],
                }
            )
        return result


def main() -> None:
    global _document, _wanted
    pages, out, documents = sys.argv[1], sys.argv[2], [Path(p) for p in sys.argv[3:]]
    wanted: dict[str, set[int]] = {}
    with open(pages, encoding="utf-8") as handle:
        for page in json.load(handle)["pages"]:
            name, number = page["name"].rsplit("#", 1)
            wanted.setdefault(name, set()).add(int(number))
    stage.LayoutPostprocessor = _Recording
    options = PdfPipelineOptions(do_ocr=False, extract_form_fields=True, form_field_keying="geometric")
    converter = DocumentConverter(format_options={InputFormat.PDF: PdfFormatOption(pipeline_options=options)})
    for path in documents:
        _document, _wanted = path.name, wanted.get(path.name, set())
        converter.convert(path)
    _pages.sort(key=lambda page: (page["name"].rsplit("#", 1)[0], int(page["name"].rsplit("#", 1)[1])))
    with open(out, "w", encoding="utf-8") as handle:
        json.dump({"pages": _pages}, handle, ensure_ascii=False)
    print(f"{len(_pages)} pages -> {out}")


if __name__ == "__main__":
    main()
