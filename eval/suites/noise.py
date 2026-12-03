#!/usr/bin/env python3
"""Run-to-run noise from identical runs, written to noise.tsv.

    python3 eval/suites/noise.py --results ROOT --suite S --host H --run A --run B --run C [--note TEXT]

The runs must share a corpus hash, a gRParse commit and every image id (the
same images on the same corpus); anything else is a change, not noise. Per
metric the noise is the spread (largest minus smallest value) over the
runs; compare.py allows twice that. The rows for the suite and host are
replaced. Also prints the documents whose clean flag differs between the
runs: a file that flips between identical runs is flaky, and the
clean-to-failing rule will trip on it.
"""

from __future__ import annotations

import argparse
import sys
from pathlib import Path
from typing import Any

EVAL_DIR = Path(__file__).resolve().parents[1]
if str(EVAL_DIR) not in sys.path:
    sys.path.insert(0, str(EVAL_DIR))

from suites import compare, history  # noqa: E402


def identity(run: dict[str, Any]) -> tuple[Any, ...]:
    return (run["corpus"]["sha256"], run["grparse"]["commit"],
            tuple(sorted((name, img.get("image_id")) for name, img in run["images"].items())))


def spread(runs: list[dict[str, Any]]) -> dict[str, float]:
    values: dict[str, list[float]] = {}
    for run in runs:
        for metric in run["metrics"]:
            if metric["value"] is not None:
                values.setdefault(metric["name"], []).append(float(metric["value"]))
    return {name: round(max(v) - min(v), 6) for name, v in sorted(values.items()) if len(v) == len(runs)}


def flaky(files: list[dict[str, dict[str, str]]]) -> list[str]:
    paths = sorted(set().union(*files))
    return [p for p in paths if len({(f.get(p) or {}).get("clean") for f in files}) > 1]


def measure(results: Path, suite: str, host: str, run_ids: list[str], note: str) -> tuple[dict[str, float], list[str]]:
    if len(run_ids) < 2:
        raise SystemExit("noise needs at least two runs")
    loaded = [compare.load_run(history.run_dir(results, suite, host, rid)) for rid in run_ids]
    if len({identity(run) for run, _ in loaded}) != 1:
        raise SystemExit("the runs differ in corpus, gRParse commit or images; that is a change, not noise")
    noise = spread([run for run, _ in loaded])
    rows = [r for r in history.read_tsv(results / "noise.tsv", history.NOISE_FIELDS)
            if (r["suite"], r["host"]) != (suite, host)]
    rows += [{"suite": suite, "host": host, "metric": name, "noise": f"{value:g}", "runs": str(len(run_ids)),
              "note": note.replace("\t", " ")} for name, value in noise.items()]
    history.write_tsv(results / "noise.tsv", history.NOISE_FIELDS,
                      sorted(rows, key=lambda r: (r["suite"], r["host"], r["metric"])))
    return noise, flaky([files for _, files in loaded])


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--results", type=Path, required=True)
    parser.add_argument("--suite", required=True)
    parser.add_argument("--host", required=True)
    parser.add_argument("--run", action="append", required=True, help="a run id (repeat for every run)")
    parser.add_argument("--note", default="", help="what the runs were")
    args = parser.parse_args(argv)
    noise, flips = measure(args.results, args.suite, args.host, args.run, args.note)
    for name, value in noise.items():
        print(f"{args.suite}\t{args.host}\t{name}\t{value:g}")
    print(f"{len(flips)} documents change clean flag between the runs" + (": " + ", ".join(flips[:20]) if flips else ""))
    return 0


if __name__ == "__main__":
    sys.exit(main())
