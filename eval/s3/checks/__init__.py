"""The shape battery: one small function per check, each named, documented
and scoped to the objects it applies to. A check returns Failures (empty
means pass); the runner decides applicability with ``applies`` so a check
that does not run is reported as n/a, never as a pass. README.md lists
every check with its rule; keep the two in step."""

from __future__ import annotations

# registry comes first: it puts eval/ on the path, which the others import from.
# Importing one of those registers its checks, and CHECKS keeps that order: it
# is the order of the reports and of the table in README.md.
# isort: off
from .registry import CHECKS as CHECKS
from .registry import Failure, ObjectContext
from . import (  # noqa: F401
    parse,
    structure,
    origin,
    pages,
    text,
    tables,
    families,
    scans,
    reading_order,
    charts,
    repeat,
)
# isort: on
from .repeat import mask_descriptive as mask_descriptive


def run_checks(ctx: ObjectContext) -> tuple[dict[str, str], list[Failure]]:
    """Every applicable check once: (verdict per check name, failures)."""
    verdicts: dict[str, str] = {}
    failures: list[Failure] = []
    for entry in CHECKS:
        if not entry.applies(ctx):
            verdicts[entry.name] = "n/a"
            continue
        try:
            found = entry.run(ctx)
        except Exception as error:  # noqa: BLE001 - a crashing check is a failure with its traceback line
            found = [Failure(check=entry.name, cause=f"check crashed: {type(error).__name__}",
                             evidence={"error": str(error)[:200]})]
        verdicts[entry.name] = "fail" if found else "pass"
        failures.extend(found)
    return verdicts, failures
