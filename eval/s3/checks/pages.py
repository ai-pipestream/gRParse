"""Pages, and where the items sit on them."""

from __future__ import annotations

from ..formats import PAGED
from .registry import Failure, ObjectContext, _cap, _fail, check, has_view, snippet

# How far outside its page a box may sit before it counts as off the page,
# as a share of the page's dimension (renderers round, producers clip).
PAGE_TOLERANCE = 0.02


def _paged(ctx: ObjectContext) -> bool:
    return has_view(ctx) and (ctx.family in PAGED or bool(ctx.view.pages))


@check("page_count", "pages are numbered 1..N with positive sizes, paged families have at least one, and every "
                     "page-plane provenance names one of them", applies=_paged)
def page_count(ctx: ObjectContext) -> list[Failure]:
    view = ctx.view
    numbers = sorted(view.pages)
    failures = []
    if not numbers:
        if ctx.family in PAGED:
            failures.append(_fail("page_count", f"{ctx.family} document with no pages"))
        return failures
    if numbers != list(range(1, len(numbers) + 1)):
        failures.append(_fail("page_count", "page numbers are not 1..N", pages=_cap(numbers)))
    for number in numbers:
        size = view.page_size(number)
        if size is None or size[0] <= 0 or size[1] <= 0:
            failures.append(_fail("page_count", "page without a positive size", page=number, size=size))
            break
    highest = max(numbers)
    stray = []
    for ref, node in view.arena.items():
        for prov in view.prov(node):
            page = int(prov.get("page_no", 0))
            if page > highest or (page < 1 and not any(k in prov for k in ("time", "byte_range", "grid"))):
                stray.append(f"{ref} page {page}")
    if stray:
        failures.append(_fail("page_count", "provenance names a page the document does not have",
                              refs=_cap(stray), pages=len(numbers)))
    return failures


@check("boxes_in_page", "every provenance box on a page lies inside that page's size (2% tolerance); "
                        "zero-area placeholders are exempt", applies=_paged)
def boxes_in_page(ctx: ObjectContext) -> list[Failure]:
    view = ctx.view
    outside = []
    for ref, node in view.arena.items():
        for prov in view.prov(node):
            page = int(prov.get("page_no", 0))
            size = view.page_size(page)
            if page < 1 or size is None or "bbox" not in prov:
                continue
            width, height = size
            bbox = prov["bbox"]
            left, right = float(bbox.get("l", 0)), float(bbox.get("r", 0))
            top, bottom = float(bbox.get("t", 0)), float(bbox.get("b", 0))
            if right - left <= 0 or abs(bottom - top) <= 0:
                continue
            tol_x, tol_y = width * PAGE_TOLERANCE, height * PAGE_TOLERANCE
            if (left < -tol_x or right > width + tol_x or min(top, bottom) < -tol_y
                    or max(top, bottom) > height + tol_y):
                outside.append(f"{ref} p{page} [{left:.0f},{top:.0f},{right:.0f},{bottom:.0f}] "
                               f"page {width:.0f}x{height:.0f}")
    if not outside:
        return []
    return [_fail("boxes_in_page", "provenance box outside its page", boxes=_cap(outside), count=len(outside))]


@check("provenance_present", "in paged families every placed text, table and picture outside the notes layer "
                             "carries provenance with a 1-based page",
       applies=lambda ctx: has_view(ctx) and ctx.family in PAGED)
def provenance_present(ctx: ObjectContext) -> list[Failure]:
    view = ctx.view
    missing = []
    for node in view.body.nodes + view.furniture.nodes:
        if node.kind == "group" or view.content_layer(node) == "notes":
            continue
        if view.first_page(node) < 1:
            missing.append(f"{node.ref} ({view.label(node)}) {snippet(view.text(node))!r}")
    if not missing:
        return []
    return [_fail("provenance_present", "placed item without page provenance", refs=_cap(missing), count=len(missing))]
