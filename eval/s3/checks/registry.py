"""What a check is and how it registers: the object it looks at, the failure it
returns, the ``@check`` decorator that adds it to CHECKS, and the small helpers
that keep causes and evidence short."""

from __future__ import annotations

import re
import sys
from collections.abc import Callable
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

EVAL_DIR = Path(__file__).resolve().parents[2]
if str(EVAL_DIR) not in sys.path:
    sys.path.insert(0, str(EVAL_DIR))

from scorecard.client import ConvertResult  # noqa: E402
from scorecard.summary import normalize_text  # noqa: E402

from ..document import View  # noqa: E402
from ..sourcefacts import SourceFacts  # noqa: E402

SUCCESS = "CONVERSION_STATUS_SUCCESS"
EVIDENCE_CAP = 12
SNIPPET = 80


@dataclass
class Failure:
    check: str
    cause: str
    evidence: dict[str, Any] = field(default_factory=dict)


@dataclass
class ObjectContext:
    key: str
    ext: str
    family: str
    size: int
    facts: SourceFacts
    runs: list[ConvertResult]
    sniff: ConvertResult | None = None
    view: View | None = None
    # The stack runs a calamine leg beside libreoffice for workbooks.
    calamine_leg: bool = True

    @property
    def first(self) -> ConvertResult:
        return self.runs[0]


@dataclass(frozen=True)
class Check:
    name: str
    doc: str
    applies: Callable[[ObjectContext], bool]
    run: Callable[[ObjectContext], list[Failure]]


CHECKS: list[Check] = []


def has_view(ctx: ObjectContext) -> bool:
    return ctx.view is not None


def check(name: str, doc: str, applies: Callable[[ObjectContext], bool] = has_view):
    def register(run: Callable[[ObjectContext], list[Failure]]) -> Callable[[ObjectContext], list[Failure]]:
        CHECKS.append(Check(name=name, doc=doc, applies=applies, run=run))
        return run
    return register


def normalize_cause(text: str) -> str:
    """A stable grouping key: item numbers and counts collapsed."""
    text = re.sub(r"#/(\w+)/\d+", r"#/\1/*", text)
    text = re.sub(r"\d+", "#", text)
    return " ".join(text.split())[:140]


def snippet(text: str) -> str:
    return normalize_text(text)[:SNIPPET]


def _fail(check_name: str, cause: str, **evidence: Any) -> Failure:
    return Failure(check=check_name, cause=cause, evidence=evidence)


def _cap(items: list[Any]) -> list[Any]:
    return items[:EVIDENCE_CAP] + ([f"... +{len(items) - EVIDENCE_CAP} more"] if len(items) > EVIDENCE_CAP else [])
