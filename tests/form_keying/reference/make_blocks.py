"""Random page inputs for the layout block rules (blocks_reference.py).

blocks_page(seed) is a function of the seed alone. A page is a handful of
paragraphs of text lines with detections thrown over them the way a layout
model answers: the right box, the same box again under another label or a
little shifted, a box around half a paragraph, boxes over no text, lines
under no box, and pictures, tables, indexes and form areas around groups of
paragraphs, alone, nested and on top of each other. Some pages add the
arrangements chance seldom throws: blocks that only merge in a second, third
or fourth round, a paragraph two detections share line by line, a holder
inside a larger one of its kind, two form areas of one size across each
other. Odd seeds keep every
coordinate on a quarter-point grid and draw confidences from a short list,
so boxes touch, coincide and sit exactly on the thresholds of the rules.
"""

from __future__ import annotations

import random

PAGE = [612.0, 792.0]
TEXT_LABELS = [
    "text", "text", "text", "list_item", "list_item", "section_header", "title", "caption",
    "footnote", "page_header", "page_footer", "code", "formula", "checkbox_selected",
    "checkbox_unselected",
]
HOLDER_LABELS = ["picture", "table", "document_index", "form", "key_value_region"]
STEPS = [0.3, 0.44, 0.45, 0.46, 0.5, 0.5, 0.55, 0.6, 0.65, 0.7, 0.75, 0.8, 0.9, 0.95]
WORDS = ["Name", "Date", "Total", "(a)", "Amount", "of", "the", "taxpayer", "1", "2b", ". . .", "$", "Yes", "No"]


class _Maker:
    def __init__(self, seed: int) -> None:
        self.rng = random.Random(seed)
        self.grid = seed % 2 == 1
        self.cells: list[dict] = []
        self.detections: list[dict] = []

    def number(self, low: float, high: float) -> float:
        value = self.rng.uniform(low, high)
        return round(value * 4) / 4 if self.grid else value

    def confidence(self) -> float:
        return self.rng.choice(STEPS) if self.grid else self.rng.uniform(0.3, 1.0)

    def detect(self, label: str, box: list[float], confidence: float | None = None) -> None:
        self.detections.append(
            {"label": label, "confidence": self.confidence() if confidence is None else confidence, "box": box}
        )

    def shifted(self, box: list[float], share: float) -> list[float]:
        width, height = box[2] - box[0], box[3] - box[1]
        moved = [
            box[0] + self.number(-share, share) * width,
            box[1] + self.number(-share, share) * height,
            box[2] + self.number(-share, share) * width,
            box[3] + self.number(-share, share) * height,
        ]
        return moved if moved[0] < moved[2] and moved[1] < moved[3] else list(box)

    def paragraph(self, left: float, top: float, width: float, lines: int) -> list[float]:
        """Lines of text under each other; returns the box around them."""
        rng = self.rng
        height = self.number(7.0, 12.0)
        boxes = []
        for row in range(lines):
            words = rng.randint(1, 6)
            line_top = top + row * (height + self.number(1.0, 3.0))
            line_left = left
            for _ in range(rng.choice([1, 1, 1, 2])):
                line_width = self.number(0.2, 1.0) * width / 2
                text = " ".join(rng.choice(WORDS) for _ in range(words))
                roll = rng.random()
                if roll < 0.04:
                    text = rng.choice(["", " ", " \t"])
                box = [line_left, line_top, line_left + line_width, line_top + height]
                if roll > 0.97:
                    box[2] = box[0]  # a line without width
                self.cells.append({"text": text, "box": box})
                boxes.append(box)
                line_left += line_width + self.number(2.0, 30.0)
        return [min(b[0] for b in boxes), min(b[1] for b in boxes), max(b[2] for b in boxes), max(b[3] for b in boxes)]

    def cover(self, box: list[float]) -> None:
        """Detections for one paragraph."""
        rng = self.rng
        roll = rng.random()
        if roll < 0.12:
            return  # loose lines
        label = rng.choice(TEXT_LABELS)
        self.detect(label, self.shifted(box, 0.03))
        if roll < 0.45:  # the same block again
            other = rng.choice(TEXT_LABELS)
            self.detect(other, self.shifted(box, rng.choice([0.0, 0.02, 0.08, 0.2])))
        if roll > 0.7:  # a part of it
            cut = list(box)
            side = rng.choice([0, 1, 2, 3])
            cut[side] = box[side] + (box[(side + 2) % 4] - box[side]) * self.number(0.1, 0.6)
            if cut[0] < cut[2] and cut[1] < cut[3]:
                self.detect(rng.choice(TEXT_LABELS), cut)
        if roll > 0.9:  # exactly the same box, a little less or more sure
            first = self.detections[-1]
            step = rng.choice([-0.3, -0.05, 0.0, 0.05, 0.1, 0.2, 0.3])
            self.detect(rng.choice(TEXT_LABELS + HOLDER_LABELS), list(first["box"]), first["confidence"] + step)

    def hold(self, boxes: list[list[float]]) -> None:
        """A picture, table, index or form area around some paragraphs."""
        rng = self.rng
        around = [min(b[0] for b in boxes), min(b[1] for b in boxes), max(b[2] for b in boxes), max(b[3] for b in boxes)]
        label = rng.choice(HOLDER_LABELS)
        box = self.shifted(around, rng.choice([0.0, 0.01, 0.05]))
        self.detect(label, box)
        for _ in range(rng.choice([0, 0, 1, 1, 2])):
            other = rng.choice(HOLDER_LABELS)
            confidence = self.detections[-1]["confidence"] + rng.choice([-0.25, -0.1, -0.05, 0.0, 0.05, 0.1, 0.25])
            self.detect(other, self.shifted(box, rng.choice([0.0, 0.0, 0.03, 0.15])), confidence)


    def stairs(self, left: float, top: float) -> None:
        """One-line blocks that merge a round apart: two lying on each other,
        then each next one inside the box the merged ones span together and
        inside none of them alone."""
        steps = [
            [0.0, 0.0, 100.0, 10.0],
            [10.0, 1.0, 110.0, 11.0],
            [-1.6, 10.1, 9.4, 10.9],
            [-1.5, -0.9, -0.1, 9.0],
            [5.0, -0.8, 105.0, -0.1],
        ]
        for box in steps[: self.rng.randint(2, 5)]:
            placed = [left + box[0], top + box[1], left + box[2], top + box[3]]
            self.cells.append({"text": self.rng.choice(WORDS), "box": placed})
            self.detect(self.rng.choice(["text", "text", "list_item", "caption"]), list(placed), self.rng.uniform(0.5, 1.0))

    def interleaved(self, left: float, top: float) -> list[float]:
        """A paragraph whose every other line runs a little wider, under a
        narrow and a wide detection: each takes every other line, and their
        boxes end up on each other."""
        rng = self.rng
        rows = rng.randint(6, 12)
        width = self.number(80.0, 200.0)
        more = width * rng.choice([0.05, 0.12, 0.17, 0.22, 0.3])
        boxes = []
        for row in range(rows):
            box = [left, top + row * 11.0, left + width + (more if row % 2 else 0.0), top + row * 11.0 + 9.0]
            self.cells.append({"text": " ".join(rng.choice(WORDS) for _ in range(3)), "box": box})
            boxes.append(box)
        bottom = boxes[-1][3]
        pair = rng.choice(
            [("list_item", "text")] * 3
            + [("text", "list_item")] * 2
            + [("code", "text"), ("text", "code"), ("text", "text"), ("list_item", "code")]
        )
        sure = rng.uniform(0.5, 0.95)
        # The wide one may stop short of the first and last lines.
        short = rng.choice([0, 0, 1, 1, 2]) * 11.0
        self.detect(pair[0], [left - 1.0, top - 1.0, left + width + more / 2, bottom + 1.0], sure)
        self.detect(
            pair[1],
            [left - 1.0, top - 1.0 + short, left + width + more + 1.0, bottom + 1.0 - short],
            sure + rng.choice([-0.3, -0.06, -0.04, 0.0, 0.04, 0.06, 0.3]),
        )
        return [left, top, left + width + more, bottom]

    def ring(self, left: float, top: float) -> None:
        """A holder inside a larger one of its kind, more or less sure."""
        rng = self.rng
        label = rng.choice(HOLDER_LABELS + ["picture"] * 3)
        width, height = self.number(40.0, 120.0), self.number(20.0, 60.0)
        grow = rng.choice([1.05, 1.2, 1.4, 1.6, 1.9, 2.1, 2.6]) ** 0.5
        sure = rng.uniform(0.5, 0.6)
        inner, outer = rng.choice([(0.35, 0.0), (0.35, 0.0), (0.25, 0.0), (0.0, 0.0), (0.0, 0.1), (0.0, 0.25), (0.0, 0.35)])
        self.detect(label, [left, top, left + width, top + height], sure + inner)
        other = label if rng.random() < 0.7 else rng.choice(HOLDER_LABELS)
        self.detect(other, [left, top, left + width * grow, top + height * grow], sure + outer)

    def cross(self) -> None:
        """Two form areas of one size across each other, a line where they cross."""
        rng = self.rng
        lines = [cell for cell in self.cells if cell["text"].strip() and cell["box"][2] > cell["box"][0]]
        if not lines:
            return
        box = rng.choice(lines)["box"]
        side = max(box[2] - box[0], box[3] - box[1]) + 4.0
        left, top = box[0] - 2.0, box[1] - 2.0
        sure = rng.uniform(0.45, 0.7)
        self.detect(rng.choice(["form", "key_value_region"]), [left, top, left + 2 * side, top + side], sure)
        self.detect(rng.choice(["form", "key_value_region"]), [left, top, left + side, top + 2 * side], sure + rng.choice([-0.2, 0.0, 0.1, 0.3]))


def blocks_page(seed: int) -> dict:
    maker = _Maker(seed)
    rng = maker.rng
    boxes = []
    if rng.random() < 0.2:
        maker.stairs(maker.number(40.0, 400.0), 4.0)
    top = maker.number(20.0, 60.0)
    if rng.random() < 0.35:
        boxes.append(maker.interleaved(maker.number(36.0, 300.0), top))
        top = boxes[-1][3] + maker.number(2.0, 20.0)
    while top < 700.0 and len(boxes) < 14:
        columns = rng.choice([1, 1, 2, 3])
        width = 540.0 / columns
        row = []
        for column in range(columns):
            if rng.random() < 0.15:
                continue
            row.append(maker.paragraph(36.0 + column * width, top + maker.number(0.0, 6.0), width - 12.0, rng.randint(1, 5)))
        boxes.extend(row)
        top = max([top + 20.0] + [box[3] for box in row]) + maker.number(-4.0, 24.0)
    for box in boxes:
        maker.cover(box)
    for _ in range(rng.choice([0, 1, 2, 3])):  # boxes over no text, or over anything
        left, upper = maker.number(0.0, 500.0), maker.number(0.0, 700.0)
        maker.detect(rng.choice(TEXT_LABELS + HOLDER_LABELS), [left, upper, left + maker.number(5.0, 200.0), upper + maker.number(5.0, 90.0)])
    for _ in range(rng.choice([0, 1, 1, 2, 3])):
        if boxes:
            first = rng.randrange(len(boxes))
            maker.hold(boxes[first : first + rng.randint(1, 4)])
    for _ in range(rng.choice([0, 0, 1, 2])):
        maker.ring(maker.number(0.0, 400.0), maker.number(0.0, 650.0))
    if rng.random() < 0.12:
        maker.cross()
    if rng.random() < 0.3:  # the whole page, or nearly
        inset = rng.choice([0.0, 10.0, 20.0, 40.0])
        maker.detect(rng.choice(HOLDER_LABELS), [inset, inset, PAGE[0] - inset, PAGE[1] - inset])
    if boxes and rng.random() < 0.3:
        maker.hold(boxes)
    rng.shuffle(maker.detections)
    for index, cell in enumerate(maker.cells):
        cell["index"] = index
    if seed % 7 == 3:  # the page lists its lines out of order
        rng.shuffle(maker.cells)
    if seed % 11 == 5 and len(maker.cells) > 3:  # and one of them twice
        maker.cells.append(dict(maker.cells[1]))
    return {"name": f"blocks-{seed}", "page": PAGE, "detections": maker.detections, "cells": maker.cells}


def edge_pages() -> list[dict]:
    """Pages built by hand around the measures that decide between two blocks
    on each other: a tall block detected first whose lines are the first and
    the last of a column, and a block of the lines between them, a little
    wider, 0.04 or 0.06 surer and from 1.15 to 1.31 times smaller."""
    pages = []
    for first, second in [("list_item", "text"), ("code", "text"), ("text", "text"), ("text", "list_item")]:
        for surer in [0.04, 0.06]:
            cells: list[dict] = []
            detections: list[dict] = []
            for column, ratio in enumerate([1.15, 1.19, 1.21, 1.24, 1.29, 1.31]):
                left, top, height = 20.0 + column * 120.0, 40.0, 300.0
                inner = 100.0 * height / (102.0 * ratio)
                start = top + (height - inner) / 2
                for box in (
                    [left, top, left + 100.0, top + 8.0],
                    [left, start, left + 102.0, start + 8.0],
                    [left, start + inner - 8.0, left + 102.0, start + inner],
                    [left, top + height - 8.0, left + 100.0, top + height],
                ):
                    cells.append({"index": len(cells), "text": "Name of the taxpayer", "box": box})
                detections.append({"label": first, "confidence": 0.6, "box": [left - 1.0, top - 1.0, left + 101.0, top + height + 1.0]})
                detections.append({"label": second, "confidence": 0.6 + surer, "box": [left - 1.0, start - 1.0, left + 103.0, start + inner + 1.0]})
            pages.append({"name": f"edge-{first}-{second}-{surer}", "page": PAGE, "detections": detections, "cells": cells})
    return pages
