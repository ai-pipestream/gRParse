"""The same bytes parsed again give the same Document."""

from __future__ import annotations

from typing import Any

from scorecard.stability import first_difference

from .registry import SUCCESS, Failure, ObjectContext, _fail, check, has_view, normalize_cause


def mask_descriptive(value: Any, path: str = "") -> Any:
    """The document with its only descriptive leaf blanked: the title a VLM
    derendered onto a raster chart (annotations[*].tabular_chart.title and
    meta.tabular_chart.title), which a generative model may rephrase."""
    if isinstance(value, dict):
        out = {}
        for key, child in value.items():
            here = f"{path}.{key}" if path else key
            if key == "title" and path.endswith("tabular_chart"):
                out[key] = ""
            else:
                out[key] = mask_descriptive(child, here)
        return out
    if isinstance(value, list):
        return [mask_descriptive(child, f"{path}[]") for child in value]
    return value


@check("repeat_identical", "a second parse of the same bytes yields the same Document (protobuf JSON compared "
                           "leaf by leaf, the derendered chart title masked) and the same canonical JSON",
       applies=lambda ctx: has_view(ctx) and len(ctx.runs) >= 2)
def repeat_identical(ctx: ObjectContext) -> list[Failure]:
    first = mask_descriptive(ctx.runs[0].document)
    failures = []
    for index, run in enumerate(ctx.runs[1:], start=2):
        if run.rpc_error or run.status != SUCCESS:
            failures.append(_fail("repeat_identical", "repeat parse failed", run=index,
                                  rpc_error=run.rpc_error, status=run.status))
            continue
        diff = first_difference(first, mask_descriptive(run.document))
        if diff is not None:
            failures.append(_fail("repeat_identical", "repeat parse differs: " + normalize_cause(diff), run=index,
                                  path=diff))
            continue
        a, b = ctx.runs[0].exports.get("canonical_json", ""), run.exports.get("canonical_json", "")
        if a != b and not any(s.get("generation") for _, n in _pictures(ctx) for s in n.get("source", []) or []):
            at = next((i for i, (x, y) in enumerate(zip(a, b)) if x != y), min(len(a), len(b)))
            failures.append(_fail("repeat_identical", "canonical JSON differs between repeat parses", run=index,
                                  byte=at, context=(a[max(0, at - 40):at + 40], b[max(0, at - 40):at + 40])))
    return failures


def _pictures(ctx: ObjectContext) -> list[tuple[str, dict[str, Any]]]:
    return [(f"#/pictures/{i}", p) for i, p in enumerate(ctx.view.doc.get("pictures", []) or [])]
