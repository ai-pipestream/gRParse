"""What the Document says it came from: the origin's type under the object's own
name, and again when it is sent under a name that says nothing."""

from __future__ import annotations

from ..formats import NOT_SELF_DESCRIBING, acceptable_mimetypes, declared_mimetype
from .registry import SUCCESS, Failure, ObjectContext, _fail, check, has_view, normalize_cause


def _mimetype_ok(ext: str, actual: str) -> bool:
    if ext == "txt":
        return actual.startswith("text/")
    accepted = acceptable_mimetypes(ext)
    return not accepted or actual in accepted


@check("origin_mimetype", "origin.mimetype agrees with what the key's extension declares (aliases in "
                          "formats.MIMETYPE_ALIASES) and origin.mimetype_evidence says what it rests on",
       applies=lambda ctx: has_view(ctx) and declared_mimetype(ctx.ext) is not None)
def origin_mimetype(ctx: ObjectContext) -> list[Failure]:
    origin = ctx.view.doc.get("origin") or {}
    actual = origin.get("mimetype", "")
    evidence = origin.get("mimetype_evidence", "")
    failures = []
    if not _mimetype_ok(ctx.ext, actual):
        failures.append(_fail("origin_mimetype", f".{ctx.ext} declares {declared_mimetype(ctx.ext)} but the origin "
                              f"says {actual or '(nothing)'} from {evidence or '(no evidence)'}",
                              declared=declared_mimetype(ctx.ext), actual=actual, evidence=evidence))
    if not evidence:
        failures.append(_fail("origin_mimetype", "origin carries no mimetype_evidence", actual=actual))
    return failures


@check("sniff_route", "sent again under a name with no extension, the object still parses (routed by its bytes) "
                      "and its origin mimetype comes from magic and matches the extension's type; formats whose "
                      "bytes do not name them (OLE2 doc/xls/ppt/msg, compressed WARC) are exempt",
       applies=lambda ctx: ctx.sniff is not None and declared_mimetype(ctx.ext) is not None
       and ctx.ext not in NOT_SELF_DESCRIBING)
def sniff_route(ctx: ObjectContext) -> list[Failure]:
    result = ctx.sniff
    if result.rpc_error or result.status != SUCCESS or not result.document:
        return [_fail("sniff_route", "extension-less name is not routed by its bytes: " +
                      normalize_cause(result.rpc_error or result.status),
                      rpc_error=result.rpc_error, status=result.status)]
    origin = result.document.get("origin") or {}
    actual, evidence = origin.get("mimetype", ""), origin.get("mimetype_evidence", "")
    failures = []
    if not _mimetype_ok(ctx.ext, actual):
        failures.append(_fail("sniff_route", f"bytes of a .{ctx.ext} sniffed as {actual or '(nothing)'}",
                              actual=actual, evidence=evidence))
    if evidence != "magic":
        failures.append(_fail("sniff_route", f"undeclared origin rests on {evidence or '(nothing)'}, not magic",
                              actual=actual, evidence=evidence))
    return failures
