"""Page geometry for Docling-dialect JSON, shared by every suite.

Both sides of a comparison (a gRParse canonical document and a reference
document) carry ``prov`` boxes in page units with either origin. Every box
here is ``(x0, y0, x1, y1)`` as fractions of its page, top-left origin, so
boxes from documents rendered at different sizes compare directly.
"""

from __future__ import annotations

from typing import Any

Box = tuple[float, float, float, float]

# A display formula is laid out in two dimensions (fractions, sub- and
# superscripts), so its glyph-run provs neither share a line nor stack in a
# column; it is always one box per page.
WHOLE_LABELS = frozenset({"formula"})
LINE_GAP = 0.02  # page widths between two boxes on one line
STACK_GAP = 0.015  # page heights between two stacked boxes in one column


def page_size(doc: dict[str, Any], page_no: int) -> tuple[float, float] | None:
    page = (doc.get("pages") or {}).get(str(page_no))
    size = (page or {}).get("size") or {}
    width, height = float(size.get("width") or 0), float(size.get("height") or 0)
    return (width, height) if width > 0 and height > 0 else None


def normalized_box(bbox: dict[str, Any], size: tuple[float, float]) -> Box:
    """The box as fractions of the page, top-left origin."""
    width, height = size
    left, right = float(bbox.get("l") or 0), float(bbox.get("r") or 0)
    top, bottom = float(bbox.get("t") or 0), float(bbox.get("b") or 0)
    if str(bbox.get("coord_origin") or "").upper().endswith("BOTTOMLEFT"):
        top, bottom = height - top, height - bottom
    x0, x1 = sorted((left / width, right / width))
    y0, y1 = sorted((top / height, bottom / height))
    return x0, y0, x1, y1


def union(boxes: list[Box]) -> Box:
    return (min(b[0] for b in boxes), min(b[1] for b in boxes), max(b[2] for b in boxes), max(b[3] for b in boxes))


def touching(a: Box, b: Box) -> bool:
    x_overlap = min(a[2], b[2]) - max(a[0], b[0])
    y_overlap = min(a[3], b[3]) - max(a[1], b[1])
    same_line = y_overlap >= 0.5 * min(a[3] - a[1], b[3] - b[1]) and -x_overlap <= LINE_GAP
    stacked = x_overlap >= 0.5 * min(a[2] - a[0], b[2] - b[0]) and -y_overlap <= STACK_GAP
    return same_line or stacked


def merge_touching(boxes: list[Box]) -> list[Box]:
    merged = list(boxes)
    changed = True
    while changed:
        changed = False
        for i in range(len(merged)):
            for j in range(i + 1, len(merged)):
                if touching(merged[i], merged[j]):
                    merged[i] = union([merged[i], merged.pop(j)])
                    changed = True
                    break
            if changed:
                break
    return merged


def item_boxes(doc: dict[str, Any], item: dict[str, Any]) -> dict[int, list[Box]]:
    """An item's layout boxes per page: its provenance boxes, merged where they touch.

    One side may give a text item one prov per word or line where the other
    gives one per item, and a paragraph that continues into the next column
    can carry two provs. Merging boxes that sit on one line or stack in one
    column turns words into the paragraph and keeps column parts apart.
    """
    raw: dict[int, list[Box]] = {}
    for prov in item.get("prov") or []:
        page_no, bbox = int(prov.get("page_no") or 0), prov.get("bbox")
        size = page_size(doc, page_no)
        if bbox and size is not None:
            raw.setdefault(page_no, []).append(normalized_box(bbox, size))
    if str(item.get("label") or "") in WHOLE_LABELS:
        return {page_no: [union(boxes)] for page_no, boxes in raw.items()}
    return {page_no: merge_touching(boxes) for page_no, boxes in raw.items()}


def first_page_box(doc: dict[str, Any], item: dict[str, Any]) -> tuple[int, Box] | None:
    """The union of an item's boxes on the first page it appears on."""
    provs = item.get("prov") or []
    if not provs:
        return None
    page_no = int(provs[0].get("page_no") or 0)
    size = page_size(doc, page_no)
    boxes = [normalized_box(p["bbox"], size) for p in provs
             if size is not None and p.get("bbox") and int(p.get("page_no") or 0) == page_no]
    return (page_no, union(boxes)) if boxes else None


def area(box: Box) -> float:
    return max(0.0, box[2] - box[0]) * max(0.0, box[3] - box[1])


def overlap(a: Box, b: Box) -> float:
    return max(0.0, min(a[2], b[2]) - max(a[0], b[0])) * max(0.0, min(a[3], b[3]) - max(a[1], b[1]))


def iou(a: Box, b: Box) -> float:
    inter = overlap(a, b)
    union_area = area(a) + area(b) - inter
    return inter / union_area if union_area > 0 else 0.0


def centre_in(box: Box, region: Box) -> bool:
    cx, cy = (box[0] + box[2]) / 2, (box[1] + box[3]) / 2
    return region[0] <= cx <= region[2] and region[1] <= cy <= region[3]


def match_one_to_one(left: list[Box], right: list[Box], threshold: float = 0.5) -> dict[int, int]:
    """Greedy one-to-one matching, highest IoU first; left index -> right index."""
    pairs = sorted(((iou(a, b), i, j) for i, a in enumerate(left) for j, b in enumerate(right)), key=lambda p: -p[0])
    matched: dict[int, int] = {}
    taken: set[int] = set()
    for score, i, j in pairs:
        if score < threshold:
            break
        if i in matched or j in taken:
            continue
        matched[i] = j
        taken.add(j)
    return matched
