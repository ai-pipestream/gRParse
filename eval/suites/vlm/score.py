"""Score VLM converter page responses against DP-Bench page truth.

A response is grpc-vlm-convert's /v1/convert answer for one page; its
``pageDocument.document`` is the converted page (proto JSON). Truth is the
page's DoclingDocument. Tables pair by order when the counts agree, else
each truth table takes the unused prediction nearest in vertical position.
Per page: mean TEDS and TEDS-struct over the truth tables (an unmatched
truth table scores 0), predicted and truth table counts, and the normalised
edit similarity of the page text outside tables and page furniture.
"""

from __future__ import annotations

import statistics
import sys
from pathlib import Path
from typing import Any

EVAL_DIR = Path(__file__).resolve().parents[2]
if str(EVAL_DIR) not in sys.path:
    sys.path.insert(0, str(EVAL_DIR))

from suites.vlm.teds import norm_text, normalized_distance, teds  # noqa: E402

FURNITURE = frozenset({"page_header", "page_footer", "doc_item_label_page_header", "doc_item_label_page_footer"})


def ref_of(node: dict[str, Any] | None) -> str | None:
    return (node or {}).get("ref", (node or {}).get("$ref"))


def text_base(item: dict[str, Any]) -> dict[str, Any]:
    """DoclingDocument items carry label and text; proto JSON wraps them in a oneof with a base."""
    if "label" in item:
        return item
    inner = next(iter(item.values()), {}) if item else {}
    return inner.get("base", inner) if isinstance(inner, dict) else {}


def table_owned_refs(doc: dict[str, Any]) -> set[str]:
    """Refs of groups and texts inside a table (rich cells), so page text does not count them twice."""
    owned: set[str] = set()
    frontier = [ref_of(c) for t in doc.get("tables", []) for c in t.get("children", [])]
    groups = {g.get("self_ref", g.get("selfRef")): g for g in doc.get("groups", [])}
    while frontier:
        ref = frontier.pop()
        if ref is None or ref in owned:
            continue
        owned.add(ref)
        frontier.extend(ref_of(c) for c in groups.get(ref, {}).get("children", []))
    return owned


def page_text(doc: dict[str, Any]) -> str:
    owned = table_owned_refs(doc)
    keep = []
    for item in doc.get("texts", []):
        base = text_base(item)
        if base.get("self_ref", base.get("selfRef")) in owned or ref_of(base.get("parent")) in owned:
            continue
        if str(base.get("label", "")).lower() not in FURNITURE:
            keep.append(base.get("text", ""))
    return norm_text(" ".join(keep))


def page_height(doc: dict[str, Any]) -> float | None:
    for page in (doc.get("pages") or {}).values():
        height = (page.get("size") or {}).get("height")
        if height:
            return float(height)
    return None


def table_top(table: dict[str, Any], height: float) -> float | None:
    prov = table.get("prov") or []
    if not prov or not prov[0].get("bbox"):
        return None
    box = prov[0]["bbox"]
    top = float(box.get("t", 0))
    if "BOTTOM" in str(box.get("coord_origin", box.get("coordOrigin", "TOPLEFT"))).upper():
        top = height - top
    return top / height


def ordered_tables(doc: dict[str, Any]) -> tuple[list[dict[str, Any]], list[float] | None]:
    tables = doc.get("tables", [])
    height = page_height(doc)
    tops = [table_top(t, height) if height else None for t in tables]
    if tops and all(t is not None for t in tops):
        ranked = sorted(zip(tops, tables), key=lambda z: z[0])
        return [t for _, t in ranked], [p for p, _ in ranked]
    return tables, None


def match(pred: dict[str, Any], truth: dict[str, Any]) -> tuple[list[tuple[dict, dict | None]], int]:
    pt, ppos = ordered_tables(pred)
    tt, tpos = ordered_tables(truth)
    if len(pt) == len(tt) or ppos is None or tpos is None:
        return [(t, pt[i] if i < len(pt) else None) for i, t in enumerate(tt)], len(pt)
    used: set[int] = set()
    pairs = []
    for i, t in enumerate(tt):
        best = min((j for j in range(len(pt)) if j not in used), key=lambda j: abs(ppos[j] - tpos[i]), default=None)
        if best is not None:
            used.add(best)
        pairs.append((t, pt[best] if best is not None else None))
    return pairs, len(pt)


def predicted_document(response: dict[str, Any]) -> tuple[dict[str, Any] | None, dict[str, Any] | None]:
    for event in response.get("events", []):
        if "pageDocument" in event:
            return event["pageDocument"], None
        if "pageRaw" in event:
            return None, event["pageRaw"]
    return None, None


def score_page(response: dict[str, Any], truth: dict[str, Any]) -> dict[str, Any]:
    page_doc, raw = predicted_document(response)
    row: dict[str, Any] = {"wall_s": response.get("wall_s"), "ok": page_doc is not None,
                           "truth_tables": len(truth.get("tables", [])), "warnings": []}
    if page_doc is None:
        row.update(teds=0.0, teds_s=0.0, pred_tables=0, text_sim=0.0,
                   error=(raw or {}).get("error") or response.get("error") or "no pageDocument")
        return row
    doc = page_doc.get("document", {})
    row["warnings"] = [w.get("code") for w in page_doc.get("warnings", [])]
    pairs, npred = match(doc, truth)
    full = [teds(p["data"], t["data"]) if p is not None else 0.0 for t, p in pairs]
    struct = [teds(p["data"], t["data"], structure_only=True) if p is not None else 0.0 for t, p in pairs]
    row.update(teds=sum(full) / len(full) if full else 1.0, teds_s=sum(struct) / len(struct) if struct else 1.0,
               per_table=full, pred_tables=npred,
               text_sim=1.0 - normalized_distance(page_text(doc), page_text(truth)))
    return row


def summary(rows: dict[str, dict[str, Any]]) -> dict[str, Any]:
    values = list(rows.values())
    walls = [r["wall_s"] for r in values if r.get("wall_s") is not None]
    return {
        "pages": len(values),
        "mean_teds": round(statistics.mean(r["teds"] for r in values), 4) if values else None,
        "mean_teds_struct": round(statistics.mean(r["teds_s"] for r in values), 4) if values else None,
        "mean_text_sim": round(statistics.mean(r["text_sim"] for r in values), 4) if values else None,
        "pred_tables": sum(r["pred_tables"] for r in values),
        "truth_tables": sum(r["truth_tables"] for r in values),
        "exact_count_pages": sum(r["pred_tables"] == r["truth_tables"] for r in values),
        "failed_pages": sum(not r["ok"] for r in values),
        "pass_incomplete_pages": sum("PAGE_WARNING_CODE_NEMOTRON_PASS_INCOMPLETE" in (r.get("warnings") or []) for r in values),
        "wall_s_mean": round(statistics.mean(walls), 3) if walls else None,
        "wall_s_median": round(statistics.median(walls), 3) if walls else None,
    }
