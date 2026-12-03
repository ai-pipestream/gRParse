"""report.md for a suite run and for a comparison against its baseline."""

from __future__ import annotations

from typing import Any


def short(value: str | None, width: int = 12) -> str:
    if not value:
        return "-"
    return value.split(":", 1)[-1][:width] if value.startswith("sha256:") else value[:width]


def pct(value: float | None) -> str:
    return "-" if value is None else f"{value * 100:.2f}%"


def fmt(value: Any) -> str:
    if value is None:
        return "-"
    if isinstance(value, float):
        return f"{value:.4f}"
    return str(value)


def render_run(rec: dict[str, Any]) -> str:
    corpus = rec["corpus"]
    fallbacks = rec["accelerator"]["ep_fallbacks"]
    lines = [
        f"# {rec['suite']} on {rec['host']}: {rec['run_id']}",
        "",
        f"- corpus: {corpus['suite']} v{corpus['version']}, `{corpus['sha256']}`, {corpus['files']} files",
        f"- gRParse commit: `{rec['grparse']['commit'] or 'not recorded'}` ({rec['grparse']['source'] or '-'})",
        f"- flavor: {rec['flavor']}; CPU fallbacks: {'not measured' if fallbacks is None else fallbacks}",
        f"- eval harness: `{rec['harness']['commit'] or '-'}`" + (" (eval/ had uncommitted changes)"
                                                                if rec["harness"]["eval_dirty"] else ""),
        f"- started {rec['started_at']}, finished {rec.get('finished_at') or '-'}",
        "",
        "## Images",
        "",
        "| service | image | digest |",
        "|---|---|---|",
    ]
    for name, img in rec["images"].items():
        digests = img.get("repo_digests") or []
        lines.append(f"| {name} | `{img.get('image') or '-'}` | `{short(digests[0].split('@', 1)[-1]) if digests else short(img.get('image_id'))}` |")
    lines += ["", "## Metrics", "", "| metric | value | better |", "|---|---|---|"]
    for m in rec["metrics"]:
        lines.append(f"| {m['name']} | {fmt(m['value'])} | {'higher' if m['higher_is_better'] else 'lower'} |")
    lines += ["", "## Clean rate by class (battery rule)", "", "| class | evaluated | clean | rate |", "|---|---|---|---|"]
    for name, c in rec["classes"].items():
        rate = c["clean"] / c["evaluated"] if c["evaluated"] else None
        lines.append(f"| {name} | {c['evaluated']} | {c['clean']} | {pct(rate)} |")
    return "\n".join(lines) + "\n"


def render_compare(verdict: dict[str, Any]) -> str:
    lines = [
        f"# {verdict['suite']} on {verdict['host']}: {'PASS' if verdict['passed'] else 'FAIL'}",
        "",
        f"- candidate `{verdict['candidate']}`, baseline `{verdict['baseline']}`",
        f"- corpus `{verdict['corpus_sha256']}`",
        "",
        "| rule | result | detail |",
        "|---|---|---|",
    ]
    for rule in verdict["rules"]:
        lines.append(f"| {rule['rule']} | {'pass' if rule['passed'] else 'FAIL'} | {rule['detail']} |")
    for rule in verdict["rules"]:
        if rule.get("items"):
            lines += ["", f"## {rule['rule']}", ""] + [f"- {item}" for item in rule["items"][:50]]
            if len(rule["items"]) > 50:
                lines.append(f"- and {len(rule['items']) - 50} more")
    return "\n".join(lines) + "\n"
