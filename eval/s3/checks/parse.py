"""Did the parse work: a successful status, no time limit that cut it short,
and an answer from the collector the file type goes to."""

from __future__ import annotations

import re

from scorecard.client import ConvertResult

from ..formats import collectors_of, expected_collectors
from .registry import SNIPPET, SUCCESS, Failure, ObjectContext, _cap, _fail, check, has_view, normalize_cause


@check("parse_succeeds", "the unary parse returns a Document with CONVERSION_STATUS_SUCCESS and no RPC error",
       applies=lambda ctx: True)
def parse_succeeds(ctx: ObjectContext) -> list[Failure]:
    result = ctx.first
    if result.rpc_error:
        return [_fail("parse_succeeds", "rpc error: " + normalize_cause(result.rpc_error), rpc_error=result.rpc_error)]
    if result.status != SUCCESS or not result.document:
        return [_fail("parse_succeeds", f"status {result.status}", status=result.status,
                      errors=[e.get("message", "")[:SNIPPET] for e in result.errors])]
    return []


# The words the services use when a time limit ended some work: gRParse's
# "... ran out", gRPC's "Deadline Exceeded", enrich's "timed out" and
# SKIP_REASON_VLM_TIMEOUT. Wide on purpose: a false match costs a look at the
# message, a missed one lets a run that gave up early read as a fast run.
TIME_LIMIT_WORDS = re.compile(r"deadline|time[d]?[ _-]?out|out of time|time limit|limit (?:\([^)]*\) )?ran out", re.I)


def time_limit_messages(result: ConvertResult) -> list[str]:
    """Every error and warning of one parse that says a time limit cut work short."""
    said = [result.rpc_error or ""]
    for error in result.errors:
        message = f"{error.get('module', '')}: {error.get('message', '')}"
        said.append(f"TIMEOUT {message}" if error.get("category") == "FAILURE_CATEGORY_TIMEOUT" else message)
    said += [warning.get("message", "") for warning in (result.document or {}).get("warnings", []) or []]
    return [message for message in said if message.startswith("TIMEOUT ") or TIME_LIMIT_WORDS.search(message)]


@check("no_timeouts", "no error and no warning of any run says a time limit or a deadline cut the work short, "
                      "whatever status the parse ended with",
       applies=lambda ctx: True)
def no_timeouts(ctx: ObjectContext) -> list[Failure]:
    messages = [message for run in ctx.runs for message in time_limit_messages(run)]
    if not messages:
        return []
    return [_fail("no_timeouts", normalize_cause(messages[0]), messages=_cap(messages), count=len(messages))]


@check("expected_collector", "the collector the router hands the file type to answered with items (both epub "
                             "and markup for a book; calamine beside libreoffice for a workbook when the stack runs "
                             "it and the workbook is not an encrypted package; when pages came back with no items "
                             "on them, a blank raster or scan, the collectors that claimed the Document count)",
       applies=lambda ctx: has_view(ctx) and bool(expected_collectors(ctx.ext, ctx.family, ctx.calamine_leg)))
def expected_collector(ctx: ObjectContext) -> list[Failure]:
    doc = ctx.view.doc
    answered = collectors_of(doc)
    claimed = {(claim.get("source") or {}).get("collector", "") for claim in doc.get("claims", []) or []}
    if not answered and doc.get("pages"):
        # A blank raster or scan: pages came back with nothing on them, so the
        # collectors that claimed the document are the ones that replied.
        answered = claimed
    if ctx.facts.has_text is False:
        # A page with no visible text (a script-built app shell) leaves its
        # collector nothing to answer with but the title, which gRParse
        # lifts from the claim's source_meta into an item of its own; the
        # claim is the answer.
        answered = answered | claimed
    # gRParse never fans an encrypted workbook out to calamine.
    calamine_leg = ctx.calamine_leg and not ctx.facts.encrypted_package
    missing = [sorted(wanted) for wanted in expected_collectors(ctx.ext, ctx.family, calamine_leg)
               if not wanted & answered]
    if not missing:
        return []
    names = " or ".join(missing[0])
    return [_fail("expected_collector", f"{names} did not answer", missing=missing, answered=sorted(answered))]
