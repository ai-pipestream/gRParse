"""Reading order, judged on the pages that have one column."""

from __future__ import annotations

from typing import Any

from scorecard.summary import Node

from ..formats import PAGED
from .registry import Failure, ObjectContext, _cap, _fail, check, has_view, snippet


def _column_parts(boxes: list[Any]) -> list[Any]:
    """An item's boxes on one page, grouped into the columns they sit in,
    each part the union of its group. Boxes join when they overlap on
    either axis: the lines of a paragraph share its width, the word pieces
    of a line share its row. A paragraph is one part; one merged across a
    column break (it ends at the foot of one column and goes on at the
    head of the next) is one part per column, apart on both axes."""
    parts: list[Any] = []
    pending = list(boxes)
    while pending:
        # A grown part may now reach a part placed earlier, so it goes back
        # through the same test until nothing joins it.
        box = pending.pop()
        joined = [p for p in parts if min(p.right, box.right) > max(p.left, box.left)
                  or min(p.bottom, box.bottom) > max(p.top, box.top)]
        if not joined:
            parts.append(box)
            continue
        for p in joined:
            parts.remove(p)
        group = joined + [box]
        pending.append(type(box)(box.page, min(b.left for b in group), min(b.top for b in group),
                                 max(b.right for b in group), max(b.bottom for b in group)))
    return parts


def _single_column(boxes: list[Any]) -> bool:
    for i, a in enumerate(boxes):
        for b in boxes[i + 1:]:
            vertical_overlap = min(a.bottom, b.bottom) - max(a.top, b.top)
            disjoint = a.right <= b.left or b.right <= a.left
            if vertical_overlap > 0 and disjoint:
                return False
    return True


@check("reading_order", "on single-column pages where every placed body item has a box, body order is monotone "
                        "in (page, top) allowing half a line of overlap; captions, footnotes, furniture and "
                        "notes are exempt; multi-column pages are skipped",
       applies=lambda ctx: has_view(ctx) and ctx.family in PAGED - {"sheet"} and bool(ctx.view.pages))
def reading_order(ctx: ObjectContext) -> list[Failure]:
    view = ctx.view
    per_page: dict[int, list[tuple[Node, Any]]] = {}
    # The column parts on each page (_column_parts): an item continued from
    # an earlier page or merged across a column break is not ordered by
    # those parts, but they fill a column and so say whether the page has
    # two. A paragraph's own lines stay one part.
    parts: dict[int, list[Any]] = {}
    for node in view.body.nodes:
        if node.kind == "group" or view.label(node) in ("caption", "footnote") or view.content_layer(node) == "notes":
            continue
        first = view.first_page(node)
        own = view.boxes_on(node, first)
        if not own:
            continue
        # An item is read where it starts: its first box on its first page,
        # not the union with a part further down or across the page.
        per_page.setdefault(first, []).append((node, own[0]))
        for page in view.pages_of(node):
            if page >= first:
                parts.setdefault(page, []).extend(_column_parts(view.boxes_on(node, page)))
    violations = []
    for page, placed in sorted(per_page.items()):
        boxes = parts.get(page, [])
        if len(placed) < 3 or not _single_column(boxes):
            continue
        for (a_node, a), (b_node, b) in zip(placed, placed[1:]):
            if b.top < a.top - 0.5 * min(a.height, b.height):
                violations.append(f"p{page}: {b_node.ref} (top {b.top:.0f}) follows {a_node.ref} (top {a.top:.0f})"
                                  f" {snippet(view.text(a_node))!r} -> {snippet(view.text(b_node))!r}")
    if not violations:
        return []
    return [_fail("reading_order", "body order not monotone on a single-column page", violations=_cap(violations),
                  count=len(violations))]
