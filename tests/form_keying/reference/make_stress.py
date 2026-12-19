"""Pages nobody would draw, for the parity fixtures of the geometric keying.

soup_page throws boxes and odd texts on a coarse grid, so that ties, shared
cells, overlaps and degenerate boxes come up far more often than on a form.
crowded_page sits at docling's page size limits. nested_page puts a form page's
blocks inside form regions, key-value regions and tables, the way a layout
model nests them. All are a function of the seed alone, like
make_synthetic.synthetic_page.
"""

from __future__ import annotations

import random
from typing import Any

from make_synthetic import Page, synthetic_page, table

SOUP_LABELS = [
    "text",
    "text",
    "text",
    "list_item",
    "section_header",
    "caption",
    "footnote",
    "page_header",
    "page_footer",
    "title",
    "form",
    "key_value_region",
    "picture",
    "checkbox_selected",
    "checkbox_unselected",
    "formula",
    "code",
]
SOUP_TEXTS = [
    "Name",
    "Date of birth",
    "Total",
    "12",
    "$",
    "Yes",
    "No",
    "Amount due now",
    "  padded  ",
    " ",
    "a",
    "(b)",
    "Zip code",
    "\U0001d400lpha",
    "3.",
    "x",
    "Signature of the taxpayer",
    "",
    "\t",
    "line\nbreak",
    "é",
    "١٢٣",
    "ß9",
]


def soup_page(seed: int) -> dict[str, Any]:
    """Boxes thrown on a coarse grid: overlaps, containment and exact ties.

    Not a form anyone would print. It reaches the branches tidy forms do not:
    text inside widgets, widgets inside text, degenerate boxes, one cell in
    several blocks, tables over free text, rules everywhere.
    """
    rng = random.Random(1_000_003 * seed + 17)
    step = rng.choice([5.0, 5.0, 10.0, 2.5])
    span = rng.choice([150.0, 300.0, 500.0])

    def coordinate() -> float:
        return 20.0 + step * rng.randint(0, int(span / step))

    def any_box(max_width: float, max_height: float) -> list[float]:
        left, top = coordinate(), coordinate()
        width = step * rng.randint(0, max(1, int(max_width / step)))
        height = step * rng.randint(0, max(1, int(max_height / step)))
        if rng.random() < 0.9:
            width, height = max(width, step), max(height, step)
        return [left, top, left + width, top + height]

    widgets = []
    for _ in range(rng.randint(0, 22)):
        check = rng.random() < 0.4
        box = any_box(15.0, 15.0) if check else any_box(120.0, 20.0)
        if check and rng.random() < 0.7:
            box[2], box[3] = box[0] + 10.0, box[1] + 10.0
        widgets.append(
            {
                "box": box,
                "text": rng.choice([None, None, "Name", "12", "Yes", ""]),
                "name": rng.choice([None, None, "a", "b", "grp"]),
                "type": "/Btn" if check else rng.choice(["/Tx", "/Tx", "/Ch", "/Sig", None]),
                "flags": rng.choice([0, 0, 0, 1 << 16, 1 << 15, 3]),
            }
        )
    regions: list[dict[str, Any]] = []
    tables = []
    rules = []
    index = 0
    shared: list[dict[str, Any]] = []
    for _ in range(rng.randint(0, 30)):
        cells = []
        left, top = coordinate(), coordinate()
        for k in range(rng.randint(0, 5)):
            index += 1
            width = step * rng.randint(1, 12)
            if rng.random() < 0.6:
                box = [left, top + k * 10.0, left + width, top + k * 10.0 + 10.0]
            elif rng.random() < 0.5:
                box = [left + k * 30.0, top, left + k * 30.0 + 25.0, top + 10.0]
            else:
                box = any_box(80.0, 15.0)
            cell = {"index": rng.choice([index, index, index, 1]), "text": rng.choice(SOUP_TEXTS), "box": box}
            cells.append(cell)
            shared.append(cell)
        if shared and rng.random() < 0.15:
            cells.append(dict(rng.choice(shared)))
        if cells and rng.random() < 0.8:
            box = [
                min(c["box"][0] for c in cells),
                min(c["box"][1] for c in cells),
                max(c["box"][2] for c in cells),
                max(c["box"][3] for c in cells),
            ]
            if rng.random() < 0.3:
                box = [box[0] - step, box[1] - step, box[2] + step * 3, box[3] + step]
        else:
            box = any_box(200.0, 60.0)
        regions.append({"id": len(regions), "label": rng.choice(SOUP_LABELS), "box": box, "cells": cells})
    for _ in range(rng.choice([0, 0, 1, 1, 2])):
        left, top = coordinate(), coordinate()
        rows, columns = rng.randint(1, 4), rng.randint(1, 4)
        cw, rh = step * rng.randint(4, 12), step * rng.randint(2, 6)
        table_id = len(regions)
        regions.append(
            {
                "id": table_id,
                "label": rng.choice(["table", "document_index"]),
                "box": [left, top, left + columns * cw, top + rows * rh],
                "cells": [],
            }
        )
        cells = []
        for r in range(rows):
            for c in range(columns):
                if rng.random() < 0.25:
                    continue
                x, y = left + c * cw, top + r * rh
                kind = rng.random()
                if kind < 0.4:
                    box = [x, y, x + cw, y + rh]
                elif kind < 0.8:
                    box = [x + step, y, x + step * 3, y + min(rh, 10.0)]
                elif kind < 0.9:
                    box = None
                else:
                    box = any_box(60.0, 20.0)
                cells.append(
                    {
                        "box": box,
                        "rows": [r, r + rng.choice([1, 1, 1, 2])],
                        "cols": [c, c + rng.choice([1, 1, 1, 2])],
                        "text": rng.choice(SOUP_TEXTS),
                    }
                )
                if rng.random() < 0.5:
                    inset = rng.choice([0.0, 1.0, step])
                    widgets.append(
                        {
                            "box": [x + inset, y + inset, x + cw - inset, y + rh - inset]
                            if rng.random() < 0.6
                            else [x + cw - 12.0, y + 2.0, x + cw - 2.0, y + 12.0],
                            "text": rng.choice([None, "Total", "12"]),
                            "name": None,
                            "type": rng.choice(["/Tx", "/Btn"]),
                            "flags": 0,
                        }
                    )
        if rng.random() < 0.8:
            tables.append({"id": table_id, "cells": cells})
        if rng.random() < 0.7:
            for r in range(rows + 1):
                if rng.random() < 0.85:
                    rules.append([left, top + r * rh - 0.5, left + columns * cw, top + r * rh + 0.5])
            for c in range(columns + 1):
                if rng.random() < 0.85:
                    rules.append([left + c * cw - 0.5, top, left + c * cw + 0.5, top + rows * rh])
    for _ in range(rng.choice([0, 0, 3])):
        rules.append(any_box(200.0, 3.0) if rng.random() < 0.5 else any_box(3.0, 200.0))
    rng.shuffle(widgets)
    return {
        "name": f"soup-{seed}",
        "page_height": 792.0,
        "widgets": widgets,
        "regions": regions,
        "tables": tables,
        "rules": rules,
    }


def crowded_page(seed: int) -> dict[str, Any]:
    """A page at docling's size limits, by seed modulo 4: a dense grid still
    solved, more candidates than the limit, more key texts than the limit,
    more value and key text pairs than the limit."""
    rng = random.Random(7_000_003 * seed + 5)
    page = Page(rng)
    kind = seed % 4
    if kind == 0:
        for r in range(34):
            for c in range(12):
                x, y = 20.0 + c * 48.0, 30.0 + r * 22.0
                page.label(page.words(1, 1), x, y, "text")
                page.text(page.box(x, y + page.line, 40.0, page.line + 2), None)
    elif kind == 1:
        # A label above and a label to the left of every box: two candidates
        # and more per value.
        page.line, page.snap = 8.0, 0.5
        for r in range(34 + seed // 4 % 3):
            for c in range(8):
                x, y = 20.0 + c * 70.0, 30.0 + r * 22.0
                page.label(page.words(1, 1), x + 22.0, y, "text")
                page.label("ab", x, y + 9.0, "text")
                page.text(page.box(x + 22.0, y + 9.0, 40.0, 10.0), None)
    else:
        rows, words = (12, 1100) if kind == 2 else (67, 1500)
        for r in range(rows):
            for c in range(6):
                x, y = 20.0 + c * 48.0, 30.0 + r * 11.0
                page.text(page.box(x, y, 40.0, 9.0), None)
        cells = [
            page.cell(
                f"w{k}",
                [300.0 + (k % 60) * 4.0, 400.0 + (k // 60) * 6.0, 303.0 + (k % 60) * 4.0, 405.0 + (k // 60) * 6.0],
            )
            for k in range(words)
        ]
        for k in range(0, len(cells), 2):
            page.region("text", cells[k : k + 2])
    table(page, page.height - 150.0)
    return {
        "name": f"crowded-{seed}",
        "page_height": page.height,
        "widgets": page.widgets,
        "regions": page.regions,
        "tables": page.tables,
        "rules": page.rules,
    }


def _inside(inner: list[float], outer: list[float]) -> bool:
    return outer[0] <= inner[0] and outer[1] <= inner[1] and inner[2] <= outer[2] and inner[3] <= outer[3]


def nested_page(seed: int) -> dict[str, Any]:
    """A form-like page whose blocks are children of container regions.

    Horizontal bands of the page become form or key-value regions that own
    the blocks inside them; some containers also list their children's cells
    as their own, as a layout model does, so one cell has two sources. Blocks
    inside a table region become the table's children.
    """
    page = synthetic_page(seed)
    rng = random.Random(9_000_011 * seed + 3)
    regions = page["regions"]
    width = max([r["box"][2] for r in regions] + [w["box"][2] for w in page["widgets"]] + [100.0]) + 10.0
    for region in regions:
        if region["label"] in ("table", "document_index"):
            for child in regions:
                if (
                    child is not region
                    and "parent" not in child
                    and child["label"]
                    not in (
                        "table",
                        "document_index",
                    )
                ):
                    if _inside(child["box"], region["box"]) and rng.random() < 0.8:
                        child["parent"] = region["id"]
    top = 20.0
    next_id = max([r["id"] for r in regions], default=-1) + 1
    while top < page["page_height"] - 60.0:
        height = rng.choice([60.0, 90.0, 140.0, 220.0])
        if rng.random() < 0.6:
            box = [rng.choice([0.0, 20.0, 150.0]), top, width, top + height]
            label = rng.choice(["form", "form", "key_value_region"])
            children = [r for r in regions if "parent" not in r and _inside(r["box"], box) and rng.random() < 0.9]
            cells = [dict(c) for r in children for c in r["cells"]] if rng.random() < 0.3 else []
            for child in children:
                child["parent"] = next_id
            regions.append({"id": next_id, "label": label, "box": box, "cells": cells})
            next_id += 1
            if label == "form" and rng.random() < 0.3:
                # A second form over part of the first, to make the choice between them matter.
                inner = [box[0], top, (box[0] + width) / 2.0, top + height / 2.0]
                regions.append({"id": next_id, "label": "form", "box": inner, "cells": []})
                next_id += 1
        top += height + rng.choice([0.0, 10.0, 30.0])
    page["name"] = f"nested-{seed}"
    return page
