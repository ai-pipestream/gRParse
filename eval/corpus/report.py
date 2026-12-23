"""report.json, report.md and metrics.prom of one corpus run."""

from __future__ import annotations

import json
from pathlib import Path
from typing import Any

from s3.battery import Matrix, ObjectResult, findings
from s3.checks import CHECKS

from . import analyze, provenance
from .analyze import _atomic_write_text
from .metrics import MetricsCollector
from .run_manifest import RunManifest


def _percentile(values: list[float], share: float) -> float:
    ordered = sorted(values)
    return ordered[min(len(ordered) - 1, int(share * len(ordered)))]


def by_type(results: list[ObjectResult]) -> list[dict[str, Any]]:
    """One row per file type: documents, how many passed every check, the
    checks that failed, client latency and the collectors that answered. The
    latency is over the documents whose parse succeeded; ``not_timed`` counts
    the failed ones left out of it."""
    rows: dict[str, dict[str, Any]] = {}
    for result in results:
        ext = result.extension or "(none)"
        row = rows.setdefault(ext, {"extension": ext, "family": result.family, "documents": 0, "passed": 0,
                                    "failed": 0, "skipped": 0, "not_timed": 0, "latencies": [], "failing_checks": {},
                                    "collectors": set()})
        row["documents"] += 1
        if result.skipped:
            row["skipped"] += 1
            continue
        if result.parse_failed:
            row["not_timed"] += 1
        else:
            row["latencies"].append(result.elapsed_ms)
        row["collectors"].update(result.collectors)
        failing = [name for name, verdict in result.checks.items() if verdict == "fail"]
        row["failed" if failing else "passed"] += 1
        for name in failing:
            row["failing_checks"][name] = row["failing_checks"].get(name, 0) + 1
    table = []
    for ext in sorted(rows):
        row = rows[ext]
        latencies = row.pop("latencies")
        row["collectors"] = sorted(row["collectors"])
        row["ms_p50"] = round(_percentile(latencies, 0.5), 1) if latencies else None
        row["ms_p95"] = round(_percentile(latencies, 0.95), 1) if latencies else None
        row["ms_max"] = round(max(latencies), 1) if latencies else None
        table.append(row)
    return table


def build_corpus_report(
    *,
    label: str,
    target: str,
    corpus_dir: Path,
    service: str,
    results: list[ObjectResult],
    matrix: Matrix,
    wall_seconds: float,
    notes: list[str],
    exit_code: int,
    resumed_count: int = 0,
    metrics_url: str | None = None,
    manifest: RunManifest | None = None,
) -> dict[str, Any]:
    evaluated = [r for r in results if not r.skipped]
    failed_objects = sum(1 for r in evaluated if r.failed)
    per_check = matrix.per_check()
    report: dict[str, Any] = {
        "label": label,
        "target": target,
        "corpus_dir": str(corpus_dir),
        "service": service,
        "wall_seconds": round(wall_seconds, 2),
        "exit_code": exit_code,
        "resumed": resumed_count,
        "totals": {
            "objects": len(results),
            "evaluated": len(evaluated),
            "skipped": len(results) - len(evaluated),
            "failed_objects": failed_objects,
            "checks_run": sum(c.files for c in per_check.values()),
            "checks_failed": sum(c.failed for c in per_check.values()),
        },
        "per_check": {name: {"files": c.files, "pass": c.passed, "fail": c.failed} for name, c in per_check.items()},
        "matrix": matrix.as_list(),
        "by_type": by_type(results),
        "findings": findings(results),
        "notes": list(notes),
        "objects": [r.__dict__ for r in results],
        "checks": {entry.name: entry.doc for entry in CHECKS},
    }
    if metrics_url:
        report["metrics_url"] = metrics_url
    if manifest is not None:
        report["provenance"] = manifest.to_json()
    return report


def _md_escape(text: str) -> str:
    return str(text).replace("|", "\\|").replace("\n", " ")


def render_corpus_markdown(report: dict[str, Any]) -> str:
    totals = report["totals"]
    lines = [
        f"# gRParse corpus eval: {report['label']}",
        "",
        f"target `{report['target']}` service `{report['service']}` corpus `{report['corpus_dir']}`",
        "",
        f"documents: {totals['objects']} total ({report['resumed']} resumed), "
        f"{totals['evaluated']} evaluated, {totals['skipped']} skipped, "
        f"{totals['failed_objects']} with failures; checks: {totals['checks_run']} run, "
        f"{totals['checks_failed']} failed; wall {report['wall_seconds']}s; exit {report['exit_code']}",
        "",
    ]
    if "provenance" in report:
        manifest = RunManifest.from_json(report["provenance"])
        lines += ["## Provenance", ""] + provenance.render_markdown(manifest) + [""]
        if manifest.headline is not None:
            lines += analyze.headline_lines(manifest.headline.to_json()) + [""]
    for note in report["notes"]:
        lines.append(f"- {note}")
    if report["notes"]:
        lines.append("")
    lines += [
        "## By file type",
        "",
        "Latency is over the documents whose parse succeeded; \"not timed\" counts the failed, partial and "
        "timed-out ones left out of it.",
        "",
        "| ext | docs | pass | fail | skipped | p50 ms | p95 ms | max ms | not timed | collectors answered | failing checks |",
        "|---|---|---|---|---|---|---|---|---|---|---|",
    ]
    for row in report.get("by_type", []):
        failing = ", ".join(f"{name} {count}" for name, count in sorted(row["failing_checks"].items()))
        lines.append(
            f"| {row['extension']} | {row['documents']} | {row['passed']} | {row['failed']} | {row['skipped']} | "
            f"{row['ms_p50'] if row['ms_p50'] is not None else '-'} | "
            f"{row['ms_p95'] if row['ms_p95'] is not None else '-'} | "
            f"{row['ms_max'] if row['ms_max'] is not None else '-'} | {row['not_timed']} | "
            f"{', '.join(row['collectors']) or '-'} | {failing or '-'} |"
        )
    lines += ["", "## Checks", "", "| check | files | pass | fail |", "|---|---|---|---|"]
    for name, cell in report["per_check"].items():
        lines.append(f"| {name} | {cell['files']} | {cell['pass']} | {cell['fail']} |")
    lines += [
        "",
        "## Matrix: parser type x file type",
        "",
        "| parser type | ext | objects | failing checks (fail/files) |",
        "|---|---|---|---|",
    ]
    for row in report["matrix"]:
        failing = ", ".join(
            f"{name} {cell['failed']}/{cell['files']}"
            for name, cell in row["checks"].items()
            if cell["failed"]
        )
        lines.append(f"| {row['parser_type']} | {row['extension']} | {row['objects']} | {failing or '-'} |")
    lines += ["", "## Findings (failures grouped by check and cause)", ""]
    if not report["findings"]:
        lines.append("none")
    for finding in report["findings"]:
        lines.append(f"### {finding['check']}: {_md_escape(finding['cause'])}")
        lines.append("")
        lines.append(
            f"- objects: {finding['objects']}; parser types: {', '.join(finding['parser_types'])}; "
            f"extensions: {', '.join(finding['extensions'])}; "
            f"collectors: {', '.join(finding['collectors']) or '-'}"
        )
        lines.append("- keys: " + ", ".join(f"`{k}`" for k in finding["keys"]))
        if finding.get("owner"):
            lines.append(f"- owner: {finding['owner']}; {finding['note']}")
        else:
            lines.append("- owner: not yet triaged (eval/s3/owners.py names the known ones)")
        evidence = json.dumps(finding["evidence"], ensure_ascii=False, sort_keys=True)
        lines.append(f"- evidence (first object): `{_md_escape(evidence[:600])}`")
        lines.append("")
    lines += [
        "## Objects",
        "",
        "| relpath | ext | parser type | status | ms | texts | tables | pictures | pages | failed checks |",
        "|---|---|---|---|---|---|---|---|---|---|",
    ]
    for obj in report["objects"]:
        counts = obj["counts"]
        failed = ", ".join(name for name, verdict in obj["checks"].items() if verdict == "fail")
        status = obj["skipped"] and f"skipped: {obj['skipped']}" or obj["status"]
        lines.append(
            f"| `{_md_escape(obj['key'])}` | {obj['extension']} | {obj['parser_type']} | "
            f"{_md_escape(status)[:60]} | {obj['elapsed_ms']:.0f} | {counts.get('texts', '')} | "
            f"{counts.get('tables', '')} | {counts.get('pictures', '')} | {counts.get('pages', '')} | "
            f"{failed or '-'} |"
        )
    skipped_objs = [o for o in report["objects"] if o["skipped"]]
    if skipped_objs:
        lines += ["", "## Skipped", ""]
        lines += [f"- `{_md_escape(o['key'])}`: {o['skipped']}" for o in skipped_objs]
    return "\n".join(lines) + "\n"


def write_corpus_report(out: Path, report: dict[str, Any], metrics: MetricsCollector) -> Path:
    out.mkdir(parents=True, exist_ok=True)
    _atomic_write_text(
        out / "report.json",
        json.dumps(report, indent=1, sort_keys=True, ensure_ascii=False) + "\n",
    )
    _atomic_write_text(out / "report.md", render_corpus_markdown(report))
    metrics.write_prom_file(out / "metrics.prom")
    return out / "report.md"
