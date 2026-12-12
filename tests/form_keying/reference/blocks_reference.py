"""Docling's layout post-processing on one page input, as page_blocks() takes it.

A page input is

    {"name": .., "page": [width, height],
     "detections": [{"label": "text", "confidence": 0.93, "box": [l, t, r, b]}],
     "cells": [{"index": 0, "text": "Your first name", "box": [l, t, r, b]}]}

with every box in top-left coordinates. A detection's cluster id is its place
in the list. The answer is the flat list of layout clusters the form field
keying reads (keying.inputs.regions), each with the cluster that holds it.
"""

from __future__ import annotations

import types

from docling.datamodel.base_models import Cluster
from docling.datamodel.pipeline_options import LayoutOptions
from docling.models.stages.form_field.keying.inputs import regions
from docling.utils.layout_postprocessor import LayoutPostprocessor
from docling_core.types.doc import BoundingBox, CoordOrigin, DocItemLabel, Size
from docling_core.types.doc.page import BoundingRectangle, TextCell


def _box(values) -> BoundingBox:
    left, top, right, bottom = values
    return BoundingBox(l=left, t=top, r=right, b=bottom, coord_origin=CoordOrigin.TOPLEFT)


def _coords(box: BoundingBox) -> list[float]:
    return [box.l, box.t, box.r, box.b]


def clusters_for(page: dict) -> list[Cluster]:
    """What LayoutPostprocessor.postprocess() returns for the page input."""
    cells = [
        TextCell(
            index=cell["index"],
            text=cell["text"],
            orig=cell["text"],
            from_ocr=False,
            rect=BoundingRectangle.from_bounding_box(_box(cell["box"])),
        )
        for cell in page["cells"]
    ]
    raw = [
        Cluster(
            id=number,
            label=DocItemLabel(detection["label"]),
            confidence=detection["confidence"],
            bbox=_box(detection["box"]),
            cells=[],
        )
        for number, detection in enumerate(page["detections"])
    ]
    width, height = page["page"]
    # The post-processor reads three things of a page: its cells, its size, and
    # whether it has a parsed page to write the cells back to.
    stand_in = types.SimpleNamespace(cells=cells, size=Size(width=width, height=height), parsed_page=None)
    return LayoutPostprocessor(stand_in, raw, LayoutOptions()).postprocess()


def expected_for(page: dict) -> dict:
    flat = regions(clusters_for(page))
    parent = {child.id: cluster.id for cluster in flat for child in cluster.children}
    return {
        "regions": [
            {
                "id": cluster.id,
                "label": cluster.label.value,
                "box": _coords(cluster.bbox),
                "parent": parent.get(cluster.id),
                "cells": [
                    {"index": cell.index, "text": cell.text, "box": _coords(cell.rect.to_bounding_box())}
                    for cell in cluster.cells
                ],
            }
            for cluster in flat
        ]
    }
