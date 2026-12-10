"""Synthetic form pages for the docling-parity test of the geometric keying.

Every page is built from the arrangements real forms use: a label beside or
above a text box, stacked boxes, option lists with a shared prompt, paragraphs
with blanks in them, grids with row and column headers, ruled tables with
widgets in their cells, and the noise around them (page headers, bare numbers,
text split into pieces, values painted into the page). Coordinates mostly sit
on a half-point grid, so equal gaps and exact alignments, where the integer
program has ties, are common.

The pages are inputs only. ``reference.expected_for`` supplies what docling
does with them.
"""

from __future__ import annotations

import random
from typing import Any

WORDS = (
    "Name Address City State Zip Phone Email Date Signature Amount Total Income "
    "Tax Wages Interest Dividends Spouse Dependent Employer Account Number Code "
    "Yes No Single Married Check here if applicable Enter the amount from line "
    "First Last Middle Initial Street Apt County Country Birth Social Security "
    "Occupation Title Business Other Specify Description Value Paid Due Balance "
    "Année Straße 名前 Ελληνικά"
).split()
SHORT = ["/", "-", "of", "$", "%", "1.", "12", "(a)", "x", "to", "3b", "#", "..."]
TEXT_LABELS = ["text", "text", "text", "list_item", "caption", "section_header", "footnote"]


class Page:
    def __init__(self, rng: random.Random) -> None:
        self.rng = rng
        self.height = rng.choice([792.0, 841.89, 1000.0])
        self.widgets: list[dict[str, Any]] = []
        self.regions: list[dict[str, Any]] = []
        self.tables: list[dict[str, Any]] = []
        self.rules: list[list[float]] = []
        self.cell_index = 0
        self.snap = rng.choice([0.5, 0.5, 1.0, 0.0])
        self.line = rng.choice([8.0, 10.0, 10.0, 12.0])

    def n(self, value: float) -> float:
        if self.snap:
            return round(value / self.snap) * self.snap
        return value + self.rng.uniform(-0.3, 0.3)

    def box(self, left: float, top: float, width: float, height: float) -> list[float]:
        left, top = self.n(left), self.n(top)
        return [left, top, self.n(left + width), self.n(top + height)]

    def words(self, low: int = 1, high: int = 3) -> str:
        return " ".join(self.rng.choice(WORDS) for _ in range(self.rng.randint(low, high)))

    def cell(self, text: str, box: list[float]) -> dict[str, Any]:
        self.cell_index += 1
        return {"index": self.cell_index, "text": text, "box": box}

    def region(self, label: str, cells: list[dict[str, Any]], box: list[float] | None = None) -> dict:
        if box is None:
            box = [
                min(c["box"][0] for c in cells),
                min(c["box"][1] for c in cells),
                max(c["box"][2] for c in cells),
                max(c["box"][3] for c in cells),
            ]
        region = {"id": len(self.regions), "label": label, "box": box, "cells": cells}
        self.regions.append(region)
        return region

    def label(self, text: str, left: float, top: float, label: str | None = None) -> dict:
        width = max(4.0, 0.5 * self.line * len(text))
        box = self.box(left, top, width, self.line)
        if label is None:
            label = self.rng.choice(TEXT_LABELS)
        pieces = text.split()
        if len(pieces) > 1 and self.rng.random() < 0.25:
            # One line the backend returned as several cells.
            cells, x = [], box[0]
            for piece in pieces:
                w = max(4.0, 0.5 * self.line * len(piece))
                cells.append(self.cell(piece, [x, box[1], x + w, box[3]]))
                x += w + 0.25 * self.line
            return self.region(label, cells)
        return self.region(label, [self.cell(text, box)])

    def text(self, box: list[float], value: str | None = None, name: str | None = None) -> None:
        widget = {"box": box, "text": value, "name": name, "type": "/Tx", "flags": 0}
        self.widgets.append(widget)
        if value and self.rng.random() < 0.5:
            # The filled value painted into the page, inside the widget.
            inner = [box[0] + 1, box[1] + 1, box[2] - 1, box[3] - 1]
            spaced = value if self.rng.random() < 0.5 else value.replace(" ", "")
            self.region("text", [self.cell(spaced, inner)])

    def check(self, left: float, top: float, name: str | None = None) -> list[float]:
        size = self.line * self.rng.choice([0.8, 1.0, 1.0])
        box = self.box(left, top, size, size)
        self.widgets.append({"box": box, "text": None, "name": name, "type": "/Btn", "flags": 0})
        return box


def labelled_rows(page: Page, top: float) -> float:
    """Label to the left (or right, or above) of each box, in one or two columns."""
    rng = page.rng
    rows = rng.randint(1, 5)
    columns = rng.choice([1, 1, 2, 3])
    place = rng.choice(["left", "left", "above", "right", "below"])
    width = rng.choice([80.0, 120.0, 60.0])
    pitch = page.line * rng.choice([1.5, 2.0, 3.0])
    if place in ("above", "below"):
        pitch += page.line
    for r in range(rows):
        for c in range(columns):
            x = 40.0 + c * (540.0 / columns)
            y = top + r * pitch
            text = page.words()
            if rng.random() < 0.15:
                text = rng.choice(SHORT)
            value = page.words(1, 2) if rng.random() < 0.3 else None
            if place == "left":
                page.label(text, x, y)
                page.text(page.box(x + 70.0, y - 1, width, page.line + 2), value)
            elif place == "right":
                page.text(page.box(x, y - 1, width, page.line + 2), value)
                page.label(text, x + width + rng.choice([2.0, 6.0, 14.0]), y)
            elif place == "above":
                page.label(text, x, y)
                page.text(page.box(x, y + page.line + rng.choice([0.0, 1.0, 4.0]), width, page.line + 2), value)
            else:
                page.text(page.box(x, y, width, page.line + 2), value)
                page.label(text, x, y + page.line + 2 + rng.choice([0.0, 1.0, 4.0]))
    return top + rows * pitch + page.line


def option_list(page: Page, top: float) -> float:
    """A prompt and its options, along a row or down a column."""
    rng = page.rng
    count = rng.randint(2, 5)
    name = rng.choice([None, f"group{rng.randint(0, 3)}"])
    across = rng.random() < 0.6
    after = rng.random() < 0.8
    blocks = rng.random() < 0.3
    prompt = page.words(2, 4) if rng.random() < 0.8 else page.words(1, 1)
    x = 40.0
    if rng.random() < 0.7:
        if across and rng.random() < 0.6:
            page.label(prompt, x, top)
            x += 0.5 * page.line * len(prompt) + 2 * page.line
        else:
            page.label(prompt, x, top)
            top += page.line * rng.choice([1.2, 1.5, 2.0])
    for k in range(count):
        text = page.words(1, 2)
        y = top if across else top + k * page.line * 1.5
        if after:
            box = page.check(x, y, name)
            gap = rng.choice([2.0, 3.0, 6.0])
            width = max(4.0, 0.5 * page.line * len(text))
            cell = page.cell(text, page.box(box[2] + gap, y, width, page.line))
        else:
            width = max(4.0, 0.5 * page.line * len(text))
            cell = page.cell(text, page.box(x, y, width, page.line))
            box = page.check(x + width + rng.choice([2.0, 3.0, 6.0]), y, name)
        if blocks:
            outer = [
                min(box[0], cell["box"][0]) - 1,
                min(box[1], cell["box"][1]) - 1,
                max(box[2], cell["box"][2]) + 1,
                max(box[3], cell["box"][3]) + 1,
            ]
            page.region(rng.choice(["checkbox_selected", "checkbox_unselected"]), [cell], outer)
        else:
            page.region(rng.choice(TEXT_LABELS), [cell])
        if across:
            x += width + page.line * rng.choice([3.0, 4.0, 6.0])
    return top + (page.line * 1.5 if across else count * page.line * 1.5) + page.line


def paragraph(page: Page, top: float) -> float:
    """A paragraph with blanks and boxes inside its lines."""
    rng = page.rng
    lines = rng.randint(1, 4)
    cells = []
    for k in range(lines):
        y = top + k * page.line * 1.2
        x = 40.0
        for _ in range(rng.randint(1, 3)):
            text = page.words(2, 5)
            width = 0.5 * page.line * len(text)
            cells.append(page.cell(text, page.box(x, y, width, page.line)))
            x += width + 2.0
            kind = rng.random()
            if kind < 0.35:
                page.text(page.box(x, y, 50.0, page.line), None)
                x += 52.0
            elif kind < 0.6:
                box = page.check(x, y)
                x = box[2] + 2.0
    outer = [
        38.0,
        top - 1,
        max(c["box"][2] for c in cells) + rng.choice([2.0, 60.0]),
        top + lines * page.line * 1.2 + 1,
    ]
    page.region(rng.choice(["text", "list_item"]), cells, outer)
    return outer[3] + page.line


def grid(page: Page, top: float) -> float:
    """Rows of like boxes under column headers, each row with its own label."""
    rng = page.rng
    rows, columns = rng.randint(2, 4), rng.randint(2, 4)
    checks = rng.random() < 0.3
    width = 30.0 if checks else 60.0
    if rng.random() < 0.8:
        for c in range(columns):
            page.label(page.words(1, 2), 140.0 + c * (width + 12.0), top, "text")
        top += page.line * 1.5
    for r in range(rows):
        y = top + r * (page.line + 6.0)
        if rng.random() < 0.9:
            page.label(page.words(1, 3), 40.0, y)
        for c in range(columns):
            x = 140.0 + c * (width + 12.0)
            if checks:
                page.check(x, y)
            else:
                page.text(page.box(x, y - 1, width, page.line + 2), None)
            if rng.random() < 0.1:
                page.label(rng.choice(SHORT), x + width + 2.0, y)
    return top + rows * (page.line + 6.0) + page.line


def composite(page: Page, top: float) -> float:
    """One key over a run of adjacent component boxes (a date, a phone number)."""
    rng = page.rng
    page.label(page.words(1, 3), 40.0, top)
    y = top + page.line + rng.choice([1.0, 3.0])
    x = 40.0
    for _ in range(rng.randint(2, 5)):
        width = rng.choice([14.0, 20.0, 30.0])
        page.text(page.box(x, y, width, page.line + 2), None)
        x += width + rng.choice([0.0, 2.0, 6.0])
        if rng.random() < 0.4:
            page.label(rng.choice(SHORT), x, y)
            x += 8.0
        if rng.random() < 0.2:
            page.label(page.words(1, 1), x - 20.0, y - page.line * 0.9)
    return y + 2 * page.line + 4


def stacked_key(page: Page, top: float) -> float:
    """A key printed over two or three lines, one layout block per line."""
    rng = page.rng
    lines = rng.randint(2, 4)
    x = rng.choice([40.0, 300.0])
    centre = rng.random() < 0.3
    for k in range(lines):
        text = page.words(1, 3)
        shift = (40.0 - 0.25 * page.line * len(text)) if centre else 0.0
        page.label(text, x + shift, top + k * page.line * rng.choice([1.0, 1.1, 1.3]), "text")
    y = top + lines * page.line * 1.3
    place = rng.random()
    if place < 0.5:
        page.text(page.box(x, y, 100.0, page.line + 2), None)
    else:
        page.text(page.box(x + 120.0, top + (lines - 1) * page.line, 100.0, page.line + 2), None)
    if rng.random() < 0.4:
        left = page.label(page.words(1, 1), x + 230.0, top, "text")
        page.label(page.words(1, 1), left["box"][2] + rng.choice([1.0, 3.0, 8.0]), top, "text")
        page.text(page.box(x + 230.0, top + page.line + 1, 80.0, page.line + 2), None)
    return y + 2 * page.line


def table(page: Page, top: float) -> float:
    """A detected table with text and widgets in its cells, and its printed rules."""
    rng = page.rng
    rows, columns = rng.randint(2, 5), rng.randint(2, 4)
    widths = [rng.choice([60.0, 90.0, 120.0]) for _ in range(columns)]
    pitch = page.line * rng.choice([1.6, 2.4, 3.0])
    left = 40.0
    xs = [left]
    for width in widths:
        xs.append(xs[-1] + width)
    table_id = len(page.regions)
    frame = [left, top, xs[-1], top + rows * pitch]
    page.regions.append(
        {"id": table_id, "label": rng.choice(["table", "table", "document_index"]), "box": frame, "cells": []}
    )
    cells = []
    ruled = rng.random() < 0.7
    lost = rng.choice([None, None, rng.randrange(columns)])
    for r in range(rows):
        for c in range(columns):
            y = top + r * pitch
            if c == lost and r > 0:
                kind = "widget"
            else:
                kind = rng.choice(["text", "text", "widget", "both", "empty", "code"])
            text = ""
            box = None
            if kind in ("text", "both", "code"):
                text = page.words(1, 2) if kind != "code" else rng.choice(SHORT)
                width = min(widths[c] - 4.0, max(4.0, 0.5 * page.line * len(text)))
                box = page.box(xs[c] + 2.0, y + 1.0, width, page.line)
            if kind in ("widget", "both"):
                inside = rng.random() < 0.5
                wy = y + (page.line + 2.0 if kind == "both" else 2.0)
                if rng.random() < 0.3:
                    page.check(xs[c] + widths[c] - page.line - 3.0, y + 2.0)
                else:
                    value = text if (text and rng.random() < 0.15) else None
                    page.text(page.box(xs[c] + 3.0, wy, widths[c] - 6.0, page.line), value)
                if inside and box is None:
                    box = [xs[c] + 1.0, y + 0.5, xs[c + 1] - 1.0, y + pitch - 0.5]
                elif inside and rng.random() < 0.5:
                    box = [xs[c] + 1.0, y + 0.5, xs[c + 1] - 1.0, y + pitch - 0.5]
            span = 2 if (c + 1 < columns and rng.random() < 0.08) else 1
            if box is not None or rng.random() < 0.3:
                cells.append({"box": box, "rows": [r, r + 1], "cols": [c, c + span], "text": text})
    page.tables.append({"id": table_id, "cells": cells})
    if ruled:
        t = rng.choice([0.5, 1.0])
        for r in range(rows + 1):
            y = top + r * pitch
            if rng.random() < 0.5:
                page.rules.append([left, y - t / 2, xs[-1], y + t / 2])
            else:
                for c in range(columns):
                    page.rules.append([xs[c], y - t / 2, xs[c + 1], y + t / 2])
        for c in range(columns + 1):
            if rng.random() < 0.9:
                page.rules.append([xs[c] - t / 2, top, xs[c] + t / 2, top + rows * pitch])
    return top + rows * pitch + page.line


def furniture(page: Page) -> None:
    rng = page.rng
    if rng.random() < 0.5:
        page.label(page.words(2, 4), 40.0, 20.0, "page_header")
    if rng.random() < 0.5:
        page.label("Page 1 of 2", 260.0, page.height - 30.0, "page_footer")
    if rng.random() < 0.2:
        page.widgets.append({"box": [10.0, 10.0, 10.0, 22.0], "text": None, "name": "zero", "type": "/Tx", "flags": 0})
    if rng.random() < 0.2:
        page.widgets.append(
            {"box": [500.0, 10.0, 560.0, 26.0], "text": None, "name": "submit", "type": "/Btn", "flags": 1 << 16}
        )
    if rng.random() < 0.15 and page.regions:
        # The layout put one text cell in two blocks.
        donor = rng.choice([r for r in page.regions if r["cells"]] or [None])
        if donor is not None:
            cell = dict(rng.choice(donor["cells"]))
            page.region("text", [cell])
    if rng.random() < 0.15:
        page.regions.append(
            {
                "id": len(page.regions),
                "label": rng.choice(["form", "key_value_region", "picture"]),
                "box": [30.0, 40.0, 580.0, 400.0],
                "cells": [page.cell(page.words(1, 2), [300.0, 44.0, 360.0, 54.0])],
            }
        )


SECTIONS = [labelled_rows, labelled_rows, option_list, option_list, paragraph, grid, composite, stacked_key, table]


def synthetic_page(seed: int) -> dict[str, Any]:
    rng = random.Random(seed)
    page = Page(rng)
    top = 50.0
    for _ in range(rng.randint(1, 5)):
        if rng.random() < 0.3:
            page.label(page.words(1, 4), 40.0, top, "section_header")
            top += page.line * 2
        top = rng.choice(SECTIONS)(page, top)
        top += page.line * rng.choice([0.0, 1.0, 3.0])
        if top > page.height - 120.0:
            break
    furniture(page)
    if rng.random() < 0.15:
        rng.shuffle(page.widgets)
    return {
        "name": f"synthetic-{seed}",
        "page_height": page.height,
        "widgets": page.widgets,
        "regions": page.regions,
        "tables": page.tables,
        "rules": page.rules,
    }
