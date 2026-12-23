"""Is the Document well formed: references resolve, every item sits in the tree
once, warnings and custom fields use their own slots, and claims and sources
name known collectors."""

from __future__ import annotations

from typing import Any

from ..document import View
from ..formats import KNOWN_COLLECTORS
from ..integrity import integrity_errors
from .registry import Failure, ObjectContext, _cap, _fail, check, normalize_cause


@check("integrity", "docling_integrity_errors is empty: references resolve, parents list children, page-plane "
                    "provenance names a 1-based page, anchored references point at items")
def integrity(ctx: ObjectContext) -> list[Failure]:
    errors = integrity_errors(ctx.view.doc)
    if not errors:
        return []
    return [_fail("integrity", normalize_cause(errors[0]), errors=_cap(errors), count=len(errors))]


def _reachable(view: View, root: str) -> tuple[set[str], list[str]]:
    """Refs reachable from a root through children, captions and footnotes;
    plus the refs listed more than once on the way."""
    root_node = view.doc.get(root[2:], {}) or {}
    seen: set[str] = set()
    listed: set[str] = set()
    repeats: list[str] = []
    # (ref, via a children list): a caption sits in its float's captions and
    # may also be listed among its children, which is one placement, not two.
    stack = [(child.get("ref", ""), True) for child in root_node.get("children", []) or []]
    while stack:
        ref, via_children = stack.pop()
        if ref in seen:
            if via_children and ref in listed:
                repeats.append(ref)
            if via_children:
                listed.add(ref)
            continue
        seen.add(ref)
        if via_children:
            listed.add(ref)
        node = view.arena.get(ref)
        if node is None:
            continue
        stack.extend((child.get("ref", ""), True) for child in node.base.get("children", []) or [])
        for key in ("captions", "footnotes"):
            stack.extend((child.get("ref", ""), False) for child in node.base.get(key, []) or [])
    return seen, repeats


@check("placement", "every arena item is reachable from exactly one of #/body or #/furniture, listed once, and "
                    "every captions/footnotes/references entry resolves")
def placement(ctx: ObjectContext) -> list[Failure]:
    view = ctx.view
    body, body_repeats = _reachable(view, "#/body")
    furniture, furniture_repeats = _reachable(view, "#/furniture")
    failures = []
    both = sorted(body & furniture)
    orphans = sorted(ref for ref in view.arena if ref not in body and ref not in furniture)
    dangling = sorted(set(view.body.dangling + view.furniture.dangling))
    unresolved = []
    for ref, node in view.arena.items():
        for key in ("captions", "footnotes", "references"):
            for entry in node.base.get(key, []) or []:
                if entry.get("ref", "") not in view.arena:
                    unresolved.append(f"{ref}.{key} -> {entry.get('ref', '')}")
    if both:
        failures.append(_fail("placement", "item reachable from both body and furniture", refs=_cap(both)))
    if orphans:
        failures.append(_fail("placement", "arena item reachable from neither body nor furniture",
                              refs=_cap(orphans),
                              labels=_cap([view.label(view.arena[r]) for r in orphans])))
    if body_repeats or furniture_repeats:
        failures.append(_fail("placement", "item listed more than once in the tree",
                              refs=_cap(sorted(set(body_repeats + furniture_repeats)))))
    if dangling:
        failures.append(_fail("placement", "tree names an item that does not exist", refs=_cap(dangling)))
    if unresolved:
        failures.append(_fail("placement", "caption, footnote or reference names an item that does not exist",
                              refs=_cap(unresolved)))
    return failures


@check("custom_field_keys", "no custom_fields key contains ':' (collector warnings are judged by "
                            "warnings_typed)")
def custom_field_keys(ctx: ObjectContext) -> list[Failure]:
    offenders = [f"{path}[{key}]" for path, key in ctx.view.custom_field_keys()
                 if ":" in key and not key.startswith("collector_warnings:")]
    if not offenders:
        return []
    return [_fail("custom_field_keys", "colon-keyed custom field: " +
                  normalize_cause(offenders[0].rsplit("[", 1)[1].rstrip("]")), keys=_cap(offenders))]


@check("warnings_typed", "collector warnings ride a typed slot, never a collector_warnings:<name> custom field")
def warnings_typed(ctx: ObjectContext) -> list[Failure]:
    keyed = [(path, key) for path, key in ctx.view.custom_field_keys() if key.startswith("collector_warnings:")]
    if not keyed:
        return []
    fields = ((ctx.view.doc.get("body", {}) or {}).get("meta", {}) or {}).get("custom_fields", {}) or {}
    samples = {key: (fields.get(key) or [])[:3] for _, key in keyed if isinstance(fields.get(key), list)}
    return [_fail("warnings_typed", "collector warnings keyed as custom_fields strings",
                  keys=_cap([key for _, key in keyed]), samples=samples)]


def _field_exists(holder: dict[str, Any], dotted: str) -> bool:
    node: Any = holder
    for part in dotted.split("."):
        if not isinstance(node, dict) or part not in node:
            return False
        node = node[part]
    return True


@check("claims_resolve", "every Document.claims entry and every field_sources entry names a known collector, and "
                         "each field_sources.field exists on the message that lists it")
def claims_resolve(ctx: ObjectContext) -> list[Failure]:
    doc = ctx.view.doc
    problems = []
    for index, claim in enumerate(doc.get("claims", []) or []):
        collector = (claim.get("source") or {}).get("collector", "")
        if collector not in KNOWN_COLLECTORS:
            problems.append(f"claims[{index}] names unknown collector {collector!r}")
    for section in ("origin", "source_meta"):
        holder = doc.get(section)
        if not isinstance(holder, dict):
            continue
        for entry in holder.get("field_sources", []) or []:
            collector = (entry.get("source") or {}).get("collector", "")
            fieldname = entry.get("field", "")
            if collector not in KNOWN_COLLECTORS:
                problems.append(f"{section}.field_sources[{fieldname}] names unknown collector {collector!r}")
            if not fieldname or not _field_exists(holder, fieldname):
                problems.append(f"{section}.field_sources names {fieldname!r}, which the message does not carry")
    if not problems:
        return []
    return [_fail("claims_resolve", normalize_cause(problems[0]), problems=_cap(problems))]


@check("collector_sources", "every placed text, table, picture and form item carries at least one CollectorSource "
                            "naming a known collector")
def collector_sources(ctx: ObjectContext) -> list[Failure]:
    view = ctx.view
    missing, unknown = [], []
    for node in view.body.nodes + view.furniture.nodes:
        if node.kind == "group":
            continue
        names = view.collectors(node)
        if not names:
            missing.append(node.ref)
        elif not names <= KNOWN_COLLECTORS:
            unknown.append(f"{node.ref}: {sorted(names - KNOWN_COLLECTORS)}")
    failures = []
    if missing:
        failures.append(_fail("collector_sources", "placed item without a collector source", refs=_cap(missing),
                              labels=_cap([view.label(view.arena[r]) for r in missing])))
    if unknown:
        failures.append(_fail("collector_sources", "item names a collector outside the fleet", refs=_cap(unknown)))
    return failures
