"""Charts: a chart picture with its table."""

from __future__ import annotations

from scorecard.summary import _table_cells, _top_class

from .registry import Failure, ObjectContext, _fail, check, has_view

CHART_CLASSES = frozenset({"bar_chart", "line_chart", "pie_chart", "scatter_chart", "stacked_bar_chart"})


@check("chart_composite", "a CHART picture carries exactly one bound table (its child, parented to it) and at "
                          "most one caption; a raster chart the derender leg answered carries a non-empty "
                          "tabular_chart table",
       applies=lambda ctx: has_view(ctx) and bool(ctx.view.doc.get("pictures")))
def chart_composite(ctx: ObjectContext) -> list[Failure]:
    view = ctx.view
    failures = []
    for node in view.nodes_of_kind("picture"):
        picture = node.item
        if view.label(node) == "chart":
            children = view.children_refs(node)
            tables = [ref for ref in children if ref.startswith("#/tables/")]
            bound = [ref for ref in tables if ref in view.arena and view.parent_ref(view.arena[ref]) == node.ref]
            if len(bound) != 1:
                failures.append(_fail("chart_composite", "chart picture without exactly one bound table",
                                      ref=node.ref, tables=tables, bound=bound))
            captions = [c.get("ref", "") for c in picture.get("captions", []) or []]
            if len(captions) > 1 or any(ref not in view.arena for ref in captions):
                failures.append(_fail("chart_composite", "chart caption missing or repeated", ref=node.ref,
                                      captions=captions))
            continue
        generated = any(s.get("generation") for s in picture.get("source", []) or [])
        if generated and _top_class(picture) in CHART_CLASSES:
            tables = [a.get("tabular_chart") for a in picture.get("annotations", []) or [] if a.get("tabular_chart")]
            if not tables or not _table_cells({"data": tables[0].get("chart_data", {}) or {}}):
                failures.append(_fail("chart_composite", "derendered chart without a tabular_chart table", ref=node.ref))
    return failures
