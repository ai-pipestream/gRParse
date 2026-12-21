"""What docling's form field stage plans for a page, given the keying's answer.

``plan_for`` runs the stage's own planning steps (the field items, their
placement in table cells, paragraphs and form regions, and the layout
clusters that lose text to keys or only repeat a value) on a stand-in page
that holds nothing but the layout clusters, and returns them as plain data.
"""

from __future__ import annotations

from types import SimpleNamespace
from typing import Any

from docling.models.stages.form_field import form_field_model as stage


def _coords(box) -> list[float] | None:
    return None if box is None else [box.l, box.t, box.r, box.b]


def plan_for(assignment, clusters: list) -> dict[str, Any]:
    """``clusters`` are a fresh copy of the page's layout; they are edited."""
    page = SimpleNamespace(
        predictions=SimpleNamespace(layout=SimpleNamespace(clusters=list(clusters)), tablestructure=None),
        size=SimpleNamespace(height=0.0),
    )
    model = stage.PdfFormFieldModel
    values = [model._normalize_widget(v.native, v.bbox) for v in assignment.values]
    sources, unsure = stage._atom_sources(assignment)
    units = stage._build_units(assignment, values)
    in_cells, rest = stage._cell_units(units, assignment)
    hosts = stage._inline_hosts(rest, assignment, sources, page, unsure)
    placed = stage._place(rest, hosts, assignment, page)
    host_ids = {host.id for host in hosts.values()}
    keep = unsure | stage._table_children(page) | host_ids
    dropped, trimmed = stage._consumed_clusters(units, sources, assignment, page, keep)

    def unit_of(item) -> int:
        found = [k for k, unit in enumerate(units) if unit.item is item]
        if not found:
            found = [k for k, unit in enumerate(units) if unit.item == item]
        if len(found) != 1:
            raise RuntimeError(f"a placed field item matches {len(found)} units")
        return found[0]

    # The edits the stage commits, in its order; what the last one removes
    # are the clusters that only repeat a widget's value.
    model._drop_clusters(page, dropped)
    model._trim_clusters(page, trimmed)
    before = {cluster.id for cluster in page.predictions.layout.clusters}
    model._suppress_duplicate_text(page, values, keep=frozenset(host_ids))
    duplicates = before - {cluster.id for cluster in page.predictions.layout.clusters}

    return {
        "units": [
            {
                "key_text": unit.item.key_text,
                "key_box": _coords(unit.item.key_bbox),
                "values": list(unit.positions),
                "hint_text": unit.item.hint_text,
                "consumes": unit.consumed is not None,
            }
            for unit in units
        ],
        "table_cells": [
            [
                table,
                [cell.start_row_offset_idx, cell.end_row_offset_idx],
                [cell.start_col_offset_idx, cell.end_col_offset_idx],
                [unit_of(item) for item in cell.items],
            ]
            for table, cells in in_cells.items()
            for cell in cells
        ],
        "inline": sorted([host, unit_of(item)] for host, item in placed.inline_items.items()),
        "forms": [[form, [unit_of(item) for item in items]] for form, items in placed.form_items.items()],
        "loose": [unit_of(item) for item in placed.loose_items],
        "hosts": sorted(host_ids),
        "dropped": sorted(dropped),
        "trimmed": [[cluster, sorted(cells)] for cluster, cells in sorted(trimmed.items())],
        "duplicates": sorted(duplicates),
    }
