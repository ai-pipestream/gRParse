#!/usr/bin/env python3
"""Glue between a parse run and the suite scorers, for scripts/eval-suite.sh.

    python3 eval/suites/stack.py candidates <parse_run_dir> <candidate_dir>
    python3 eval/suites/stack.py fallbacks <metrics_url>
    python3 eval/suites/stack.py scorer <suite>

``candidates`` lays the parse run's canonical JSON outputs out as the
scorers read them: ``<candidate_dir>/<relpath without extension>.json`` per
document, linked to ``outputs/<sha[:2]>/<sha>.json`` in the run. A document
without output gets no file (its scorer counts it missing).

``fallbacks`` prints the sum of ``grparse_ort_ep_fallbacks_total`` over every
label set at a Prometheus /metrics URL; it exits 1 when the endpoint cannot
be read or the counter is absent, so an unmeasured run never reads as 0.

``scorer`` prints the scorer path of a suite, or nothing for a suite that
only has the parse checks (smoke, realdata).
"""

from __future__ import annotations

import os
import re
import sys
import urllib.request
from pathlib import Path

EVAL_DIR = Path(__file__).resolve().parents[1]
if str(EVAL_DIR) not in sys.path:
    sys.path.insert(0, str(EVAL_DIR))

from corpus import analyze  # noqa: E402

SCORERS = {"acm-text": "eval/suites/acm_text/run.py", "acm-table": "eval/suites/acm_table/run.py",
           "acm-formula": "eval/suites/acm_formula/run.py"}
SUITES = ("smoke", "realdata", *SCORERS)
FALLBACKS = re.compile(r"^grparse_ort_ep_fallbacks_total(?:\{[^}]*\})?\s+([0-9.eE+-]+)\s*$", re.MULTILINE)


def candidates(parse_run: Path, out: Path) -> tuple[int, int]:
    """Links per document; returns (linked, without output)."""
    linked = missing = 0
    for rec in analyze.load_journal(parse_run / "results.jsonl"):
        if not rec.get("artifact_json"):
            missing += 1
            continue
        source = (parse_run / rec["artifact_json"]).resolve()
        target = out / f"{Path(rec['relpath']).with_suffix('').as_posix()}.json"
        target.parent.mkdir(parents=True, exist_ok=True)
        if target.is_symlink() or target.exists():
            target.unlink()
        os.symlink(source, target)
        linked += 1
    return linked, missing


def fallback_total(text: str) -> int | None:
    values = FALLBACKS.findall(text)
    return int(sum(float(v) for v in values)) if values else None


def main(argv: list[str] | None = None) -> int:
    argv = sys.argv[1:] if argv is None else argv
    if argv[:1] == ["candidates"] and len(argv) == 3:
        linked, missing = candidates(Path(argv[1]), Path(argv[2]))
        print(f"{linked} candidate documents, {missing} without output", file=sys.stderr)
        return 0
    if argv[:1] == ["fallbacks"] and len(argv) == 2:
        try:
            with urllib.request.urlopen(argv[1], timeout=10) as response:  # noqa: S310 (a local metrics URL)
                total = fallback_total(response.read().decode("utf-8", "replace"))
        except OSError as error:
            print(f"fallbacks: {argv[1]}: {error}", file=sys.stderr)
            return 1
        if total is None:
            print(f"fallbacks: no grparse_ort_ep_fallbacks_total at {argv[1]}", file=sys.stderr)
            return 1
        print(total)
        return 0
    if argv[:1] == ["scorer"] and len(argv) == 2:
        if argv[1] not in SUITES:
            print(f"scorer: unknown suite {argv[1]!r} (known: {', '.join(SUITES)})", file=sys.stderr)
            return 2
        print(SCORERS.get(argv[1], ""))
        return 0
    print(__doc__, file=sys.stderr)
    return 2


if __name__ == "__main__":
    sys.exit(main())
