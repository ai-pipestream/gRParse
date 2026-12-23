"""Images and scans: recognition found something, and it lies on the page."""

from __future__ import annotations

from ..document import View
from ..formats import pdf_has_text_layer
from ..pngcheck import png_is_uniform
from .pages import PAGE_TOLERANCE
from .registry import Failure, ObjectContext, _cap, _fail, check, has_view


def _ocr_scope(ctx: ObjectContext) -> bool:
    if not has_view(ctx):
        return False
    if ctx.family == "image":
        return True
    return ctx.family == "pdf" and bool(ctx.view.pages) and not pdf_has_text_layer(ctx.view.doc)


def _previews_blank(view: View) -> bool | None:
    """True when every page preview is one flat colour, False when some page
    has content, None when no preview can be judged."""
    import base64

    verdicts = []
    for page in view.pages.values():
        # A producer that holds the preview's bytes puts them in image.data
        # (base64 in the JSON form); a data: URI in image.uri is the older
        # spelling of the same thing.
        image = page.get("image") or {}
        data = image.get("data")
        uri = image.get("uri") or ""
        if data:
            png = base64.b64decode(data) if isinstance(data, str) else bytes(data)
        elif uri.startswith("data:image/png;base64,"):
            png = base64.b64decode(uri.split(",", 1)[1])
        else:
            return None
        verdict = png_is_uniform(png)
        if verdict is None:
            return None
        verdicts.append(verdict)
    return all(verdicts) if verdicts else None


@check("ocr_text", "images and scans: recognition yields at least one text item (or, for a picture-only "
                   "raster, a picture) unless every page preview is one flat colour, and every text box lies "
                   "inside its page", applies=_ocr_scope)
def ocr_text(ctx: ObjectContext) -> list[Failure]:
    view = ctx.view
    texts = [node for node in view.body.nodes + view.furniture.nodes if node.kind == "text" and view.text(node)]
    pictures = [node for node in view.body.nodes if node.kind == "picture"]
    if not texts and (not pictures or ctx.family == "pdf"):
        blank = _previews_blank(view)
        if blank:
            return []
        what = "raster yields neither text nor a picture" if ctx.family != "pdf" else "scan yields no text"
        return [_fail("ocr_text", what, pages=len(view.pages), pictures=len(pictures),
                      previews="blank" if blank else "content" if blank is False else "none")]
    outside = []
    for node in texts:
        box = view.box(node)
        if box is None:
            outside.append(f"{node.ref} has no box")
            continue
        size = view.page_size(box.page)
        if size is None:
            continue
        width, height = size
        if box.left < -width * PAGE_TOLERANCE or box.right > width * (1 + PAGE_TOLERANCE) or \
                box.top < -height * PAGE_TOLERANCE or box.bottom > height * (1 + PAGE_TOLERANCE):
            outside.append(f"{node.ref} p{box.page} [{box.left:.0f},{box.top:.0f},{box.right:.0f},{box.bottom:.0f}]")
    if outside:
        return [_fail("ocr_text", "recognised text without a box inside the page", refs=_cap(outside))]
    return []
