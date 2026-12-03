#!/usr/bin/env python3
"""Compare a suite run with its baseline under the regression rules.

    python3 eval/suites/compare.py --results ROOT --suite S --host H --run RUN_ID \\
        [--baseline RUN_ID] [--target METRIC]

The baseline is the run baselines.tsv names for the suite and host unless
--baseline names one. Runs over different corpus hashes are not compared.
Rules, each against the baseline:

1. no file goes from clean to failing (a file missing from the candidate
   counts as failing)
2. the clean rate of every class is not lower, by any amount
3. no score is worse than the baseline by more than its tolerance: twice the
   noise noise.tsv records for that metric, or, until noise is measured,
   0.002 (0.2 points) for a score between 0 and 1 and 0 for a count
4. wrong-column table cells: not above the baseline's count
5. CPU fallbacks on an accelerator flavor: 0, and measured

With --target METRIC (judging a change), the run also fails unless that
metric beats the baseline by more than its tolerance. Writes compare.json
and compare.md in the run folder. Exit 0 every rule passed, 1 a rule
failed, 2 no baseline or the runs are not comparable.
"""

from __future__ import annotations

import argparse
import csv
import json
import sys
from pathlib import Path
from typing import Any

EVAL_DIR = Path(__file__).resolve().parents[1]
if str(EVAL_DIR) not in sys.path:
    sys.path.insert(0, str(EVAL_DIR))

from suites import history, report  # noqa: E402

PARSE_METRICS = frozenset({"clean_rate", "success_rate"})
CAPPED_METRICS = frozenset({"wrong_column_cells"})
DEFAULT_SCORE_TOLERANCE = 0.002
# Flavors whose gRParse runs models on an accelerator; the vlm suite runs no gRParse.
ACCELERATED = frozenset({"cuda", "openvino"})


def load_run(folder: Path) -> tuple[dict[str, Any], dict[str, dict[str, str]]]:
    run = json.loads((folder / "run.json").read_text(encoding="utf-8"))
    with (folder / "files.tsv").open(encoding="utf-8", newline="") as handle:
        files = {row["relpath"]: row for row in csv.DictReader(handle, delimiter="\t")}
    return run, files


def rule(name: str, passed: bool, detail: str, items: list[str] | None = None) -> dict[str, Any]:
    return {"rule": name, "passed": passed, "detail": detail, "items": items or []}


def clean_to_failing(base: dict[str, dict[str, str]], cand: dict[str, dict[str, str]]) -> dict[str, Any]:
    lost = [f"{path} ({(cand.get(path) or {}).get('status') or 'missing'}: "
            f"{(cand.get(path) or {}).get('failed_checks') or '-'})"
            for path, row in sorted(base.items()) if row["clean"] == "1" and (cand.get(path) or {}).get("clean") != "1"]
    return rule("no file from clean to failing", not lost, f"{len(lost)} files", lost)


def class_rates(base: dict[str, Any], cand: dict[str, Any]) -> dict[str, Any]:
    lower = []
    for name, b in base["classes"].items():
        c = cand["classes"].get(name) or {"evaluated": 0, "clean": 0}
        b_rate = b["clean"] / b["evaluated"] if b["evaluated"] else 0.0
        c_rate = c["clean"] / c["evaluated"] if c["evaluated"] else 0.0
        if c_rate < b_rate:
            lower.append(f"{name}: {b['clean']}/{b['evaluated']} -> {c['clean']}/{c['evaluated']}")
    return rule("clean rate per class not lower", not lower, f"{len(lower)} classes lower", lower)


def tolerance(metric: dict[str, Any], noise: dict[str, float]) -> tuple[float, str]:
    if metric["name"] in noise:
        return 2 * noise[metric["name"]], "2x measured noise"
    if isinstance(metric["value"], float):
        return DEFAULT_SCORE_TOLERANCE, "noise not measured, 0.2 points"
    return 0.0, "noise not measured, exact"


def worse_by(metric: dict[str, Any], base_value: float, cand_value: float) -> float:
    return (base_value - cand_value) if metric["higher_is_better"] else (cand_value - base_value)


def scores(base: dict[str, Any], cand: dict[str, Any], noise: dict[str, float]) -> dict[str, Any]:
    base_values = {m["name"]: m["value"] for m in base["metrics"]}
    worse = []
    checked = 0
    for metric in cand["metrics"]:
        name = metric["name"]
        if name in PARSE_METRICS or name in CAPPED_METRICS or base_values.get(name) is None:
            continue
        checked += 1
        if metric["value"] is None:
            worse.append(f"{name}: {base_values[name]} -> not scored")
            continue
        allowed, why = tolerance(metric, noise)
        drop = worse_by(metric, base_values[name], metric["value"])
        if drop > allowed + 1e-12:
            worse.append(f"{name}: {base_values[name]} -> {metric['value']} (allowed {allowed:g}, {why})")
    return rule("scores within tolerance", not worse, f"{checked} scores checked, {len(worse)} worse", worse)


def capped_metrics(base: dict[str, Any], cand: dict[str, Any]) -> list[dict[str, Any]]:
    """Counts that may not rise at all: the candidate's value against the baseline's."""
    base_values = {m["name"]: m["value"] for m in base["metrics"]}
    out = []
    for metric in cand["metrics"]:
        if metric["name"] not in CAPPED_METRICS:
            continue
        before, after = base_values.get(metric["name"]), metric["value"]
        passed = before is not None and after is not None and after <= before
        out.append(rule(f"{metric['name']} not above baseline", passed, f"{before} -> {after}"))
    return out


def fallbacks(cand: dict[str, Any]) -> dict[str, Any] | None:
    if cand["flavor"] not in ACCELERATED:
        return None
    count = cand["accelerator"]["ep_fallbacks"]
    if count is None:
        return rule("no CPU fallback", False, f"{cand['flavor']} run with fallbacks not measured")
    return rule("no CPU fallback", count == 0, f"grparse_ort_ep_fallbacks_total {count}")


def target(base: dict[str, Any], cand: dict[str, Any], name: str, noise: dict[str, float]) -> dict[str, Any]:
    b = next((m for m in base["metrics"] if m["name"] == name), None)
    c = next((m for m in cand["metrics"] if m["name"] == name), None)
    if b is None or c is None or b["value"] is None or c["value"] is None:
        return rule(f"target {name} improves", False, "not scored on both runs")
    allowed, why = tolerance(c, noise)
    gain = -worse_by(c, b["value"], c["value"])
    return rule(f"target {name} improves", gain > allowed, f"{b['value']} -> {c['value']} (needs > {allowed:g}, {why})")


def compare(results: Path, suite: str, host: str, run_id: str, baseline_id: str | None,
            target_metric: str | None = None) -> tuple[int, dict[str, Any]]:
    if baseline_id is None:
        row = history.baseline_for(results, suite, host)
        if row is None:
            return 2, {"error": f"no baseline for {suite}/{host} in {results / 'baselines.tsv'}"}
        baseline_id = row["run_id"]
    cand, cand_files = load_run(history.run_dir(results, suite, host, run_id))
    base, base_files = load_run(history.run_dir(results, suite, host, baseline_id))
    if cand["corpus"]["sha256"] != base["corpus"]["sha256"]:
        return 2, {"error": f"corpus {cand['corpus']['sha256'][:12]} vs baseline {base['corpus']['sha256'][:12]}: "
                            "runs over different corpora are not compared"}
    noise = history.noise_for(results, suite, host)
    rules = [clean_to_failing(base_files, cand_files), class_rates(base, cand), scores(base, cand, noise),
             *capped_metrics(base, cand)]
    if (found := fallbacks(cand)) is not None:
        rules.append(found)
    if target_metric:
        rules.append(target(base, cand, target_metric, noise))
    verdict = {"suite": suite, "host": host, "candidate": run_id, "baseline": baseline_id,
               "corpus_sha256": cand["corpus"]["sha256"], "passed": all(r["passed"] for r in rules), "rules": rules}
    folder = history.run_dir(results, suite, host, run_id)
    (folder / "compare.json").write_text(json.dumps(verdict, indent=1, ensure_ascii=False) + "\n", encoding="utf-8")
    (folder / "compare.md").write_text(report.render_compare(verdict), encoding="utf-8")
    return (0 if verdict["passed"] else 1), verdict


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--results", type=Path, required=True)
    parser.add_argument("--suite", required=True)
    parser.add_argument("--host", required=True)
    parser.add_argument("--run", required=True)
    parser.add_argument("--baseline", help="baseline run id (default: the one baselines.tsv names)")
    parser.add_argument("--target", help="metric this change must improve beyond its tolerance")
    args = parser.parse_args(argv)
    code, verdict = compare(args.results, args.suite, args.host, args.run, args.baseline, args.target)
    if code == 2:
        print(f"compare: {verdict['error']}", file=sys.stderr)
        return 2
    print(report.render_compare(verdict), end="")
    return code


if __name__ == "__main__":
    sys.exit(main())
