#!/usr/bin/env python3
"""Suite run history: one folder per run, and the baseline and noise tables.

    python3 eval/suites/history.py record --results ROOT --suite S --host H --corpus C \\
        --parse-run DIR [--score-dir DIR] [--flavor F] [--ep-fallbacks N]
    python3 eval/suites/history.py baseline --results ROOT --suite S --host H --run RUN_ID --note TEXT

``record`` writes ``ROOT/runs/<suite>/<host>/<run id>/``:

- run.json: suite, host, run id, corpus identity, gRParse commit and every
  service image with its digests (from the parse run's run.json), flavor,
  CPU fallbacks, eval harness, metrics, per-class clean counts
- files.tsv: one row per document (class, status, clean, failed checks,
  then the suite's score columns)
- report.md (report.py)
- parse/results.jsonl and parse/run.json copied from the parse run, and
  score/results.json and score/run.json when the suite has a scorer

``ROOT/baselines.tsv`` names the baseline run per suite and host
(suite, host, corpus_sha256, run_id, set_at, note); ``baseline`` adds or
replaces a row. ``ROOT/noise.tsv`` (suite, host, metric, noise, runs, note)
holds the run-to-run noise measured per metric; compare.py reads both.
"""

from __future__ import annotations

import argparse
import csv
import json
import shutil
import sys
from dataclasses import asdict
from datetime import UTC, datetime
from pathlib import Path
from typing import Any

EVAL_DIR = Path(__file__).resolve().parents[1]
if str(EVAL_DIR) not in sys.path:
    sys.path.insert(0, str(EVAL_DIR))

from corpus import analyze  # noqa: E402
from corpus.provenance import harness_provenance, run_id  # noqa: E402

from suites import frozen, metrics, report  # noqa: E402

SCHEMA = "grparse.eval.suite-history/1"
BASELINE_FIELDS = ("suite", "host", "corpus_sha256", "run_id", "set_at", "note")
NOISE_FIELDS = ("suite", "host", "metric", "noise", "runs", "note")
REPO = EVAL_DIR.parent


def run_dir(results: Path, suite: str, host: str, rid: str) -> Path:
    return results / "runs" / suite / host / rid


def doc_key(relpath: str) -> str:
    return relpath.rsplit(".", 1)[0] if "." in relpath.rsplit("/", 1)[-1] else relpath


def images(parse_run: dict[str, Any]) -> dict[str, Any]:
    services = ((parse_run.get("stack") or {}).get("services")) or {}
    return {name: {"image": s.get("image"), "image_id": s.get("image_id"), "repo_digests": s.get("repo_digests"),
                   "revision": s.get("revision")}
            for name, s in sorted(services.items())}


def build_record(suite: str, host: str, corpus: dict[str, Any], parse_run: dict[str, Any],
                 rows: list[metrics.FileRow], score: dict[str, Any] | None, flavor: str,
                 ep_fallbacks: int | None) -> dict[str, Any]:
    grparse = parse_run.get("grparse") or {}
    started = parse_run.get("started_at") or datetime.now(UTC).strftime("%Y-%m-%dT%H:%M:%S.000Z")
    found = metrics.parse_metrics(rows) + (metrics.score_metrics(suite, score) if score else [])
    harness = harness_provenance(REPO)
    return {
        "schema": SCHEMA, "suite": suite, "host": host,
        "run_id": run_id(started, grparse.get("commit"), corpus["corpus"]["sha256"]),
        "started_at": started, "finished_at": parse_run.get("finished_at"),
        "corpus": {"suite": corpus["suite"], "version": corpus["version"], **corpus["corpus"]},
        "grparse": {"commit": grparse.get("commit"), "source": grparse.get("source")},
        "images": images(parse_run), "flavor": flavor,
        "accelerator": {"ep_fallbacks": ep_fallbacks},
        "harness": {"commit": harness.commit, "eval_dirty": harness.eval_dirty},
        "metrics": [asdict(m) for m in found],
        "classes": metrics.class_clean(rows),
    }


def write_files_tsv(path: Path, suite: str, rows: list[metrics.FileRow], score: dict[str, Any] | None) -> None:
    columns, by_doc = metrics.score_columns(suite, score) if score else ([], {})
    with path.open("w", encoding="utf-8", newline="") as handle:
        out = csv.writer(handle, delimiter="\t", lineterminator="\n")
        out.writerow(["relpath", "class", "status", "clean", "failed_checks", *columns])
        for row in rows:
            extra = by_doc.get(doc_key(row.relpath), [""] * len(columns))
            out.writerow([row.relpath, row.doc_class, row.status, int(row.clean), ",".join(row.failed_checks),
                          *["" if v is None else v for v in extra]])


def record(results: Path, suite: str, host: str, corpus_dir: Path, parse_dir: Path, score_dir: Path | None,
           flavor: str, ep_fallbacks: int | None) -> Path:
    corpus = frozen.load_identity(corpus_dir)
    parse_run = json.loads((parse_dir / "run.json").read_text(encoding="utf-8"))
    parsed_corpus = (parse_run.get("corpus") or {}).get("sha256")
    rows = metrics.file_rows(analyze.load_journal(parse_dir / "results.jsonl"))
    score = json.loads((score_dir / "results.json").read_text(encoding="utf-8")) if score_dir else None
    rec = build_record(suite, host, corpus, parse_run, rows, score, flavor, ep_fallbacks)
    rec["parse_corpus_sha256"] = parsed_corpus
    out = run_dir(results, suite, host, rec["run_id"])
    if out.exists():
        raise SystemExit(f"{out} already exists; a run folder is written once")
    (out / "parse").mkdir(parents=True)
    for name in ("results.jsonl", "run.json", "analysis.json"):
        if (parse_dir / name).is_file():
            shutil.copy2(parse_dir / name, out / "parse" / name)
    if score_dir:
        (out / "score").mkdir()
        for name in ("results.json", "run.json"):
            shutil.copy2(score_dir / name, out / "score" / name)
    write_files_tsv(out / "files.tsv", suite, rows, score)
    (out / "run.json").write_text(json.dumps(rec, indent=1, sort_keys=True, ensure_ascii=False) + "\n", encoding="utf-8")
    (out / "report.md").write_text(report.render_run(rec), encoding="utf-8")
    return out


def read_tsv(path: Path, fields: tuple[str, ...]) -> list[dict[str, str]]:
    if not path.is_file():
        return []
    with path.open(encoding="utf-8", newline="") as handle:
        reader = csv.DictReader(handle, delimiter="\t")
        if tuple(reader.fieldnames or ()) != fields:
            raise SystemExit(f"{path}: header {reader.fieldnames}, expected {list(fields)}")
        return list(reader)


def write_tsv(path: Path, fields: tuple[str, ...], rows: list[dict[str, str]]) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    with path.open("w", encoding="utf-8", newline="") as handle:
        out = csv.DictWriter(handle, fieldnames=fields, delimiter="\t", lineterminator="\n")
        out.writeheader()
        out.writerows(rows)


def baseline_for(results: Path, suite: str, host: str) -> dict[str, str] | None:
    rows = [r for r in read_tsv(results / "baselines.tsv", BASELINE_FIELDS) if r["suite"] == suite and r["host"] == host]
    return rows[-1] if rows else None


def set_baseline(results: Path, suite: str, host: str, rid: str, note: str) -> dict[str, str]:
    run = json.loads((run_dir(results, suite, host, rid) / "run.json").read_text(encoding="utf-8"))
    row = {"suite": suite, "host": host, "corpus_sha256": run["corpus"]["sha256"], "run_id": rid,
           "set_at": datetime.now(UTC).strftime("%Y-%m-%dT%H:%M:%SZ"), "note": note.replace("\t", " ")}
    rows = [r for r in read_tsv(results / "baselines.tsv", BASELINE_FIELDS) if (r["suite"], r["host"]) != (suite, host)]
    write_tsv(results / "baselines.tsv", BASELINE_FIELDS, sorted(rows + [row], key=lambda r: (r["suite"], r["host"])))
    return row


def noise_for(results: Path, suite: str, host: str) -> dict[str, float]:
    return {r["metric"]: float(r["noise"]) for r in read_tsv(results / "noise.tsv", NOISE_FIELDS)
            if r["suite"] == suite and r["host"] == host}


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = parser.add_subparsers(dest="command", required=True)
    rec = sub.add_parser("record")
    base = sub.add_parser("baseline")
    for p in (rec, base):
        p.add_argument("--results", type=Path, required=True)
        p.add_argument("--suite", required=True)
        p.add_argument("--host", required=True)
    rec.add_argument("--corpus", type=Path, required=True)
    rec.add_argument("--parse-run", type=Path, required=True)
    rec.add_argument("--score-dir", type=Path)
    rec.add_argument("--flavor", default="cpu")
    rec.add_argument("--ep-fallbacks", type=int, help="grparse_ort_ep_fallbacks_total at the end of the run")
    base.add_argument("--run", required=True)
    base.add_argument("--note", required=True, help="why this run is the baseline")
    args = parser.parse_args(argv)
    if args.command == "record":
        print(record(args.results, args.suite, args.host, args.corpus, args.parse_run, args.score_dir,
                     args.flavor, args.ep_fallbacks))
        return 0
    row = set_baseline(args.results, args.suite, args.host, args.run, args.note)
    print(f"baseline {row['suite']}/{row['host']} = {row['run_id']} (corpus {row['corpus_sha256'][:12]})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
