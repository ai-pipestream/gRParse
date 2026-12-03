#!/usr/bin/env python3
"""The vlm suite: drive grpc-vlm-convert over the frozen DP-Bench pages per Nemotron Parse mode, score, record.

    python3 eval/suites/vlm/run.py --corpus /mnt/nas-eval/vlm/v1 --host krick-1 \\
        --convert-url http://127.0.0.1:28059/v1/convert --converter-commit e8a4a2c \\
        [--modes single double triple] [--results /mnt/nas-eval-rw/history] [--work DIR]
    python3 eval/suites/vlm/run.py --corpus /mnt/nas-eval/vlm/v1 --score-only DIR [DIR ...]

Each page of docs/ goes to the converter's HTTP front end, one page per
request, in order, with the options the reference runs used (Nemotron Parse
3.5 prompt and response format; DOUBLE and TRIPLE crop in batches of 8,
TRIPLE takes the union of regions). Responses are kept under the work
folder. Each mode is scored against truth/ (score.py) and the run is
recorded in the history as runs/vlm/<host>/<run id>/: run.json (metrics
per mode, the converter and VLM endpoint), files.tsv (one row per page;
clean = converted with no incomplete-pass warning) and report.md, so
compare.py and noise.py read it as any other suite. --score-only scores
saved response folders and prints the summaries, recording nothing.
"""

from __future__ import annotations

import argparse
import base64
import json
import struct
import sys
import time
import urllib.error
import urllib.request
from dataclasses import asdict
from pathlib import Path
from typing import Any

EVAL_DIR = Path(__file__).resolve().parents[2]
if str(EVAL_DIR) not in sys.path:
    sys.path.insert(0, str(EVAL_DIR))

from corpus.provenance import harness_provenance, run_id, utc_now  # noqa: E402

from suites import frozen, history, report  # noqa: E402
from suites.metrics import Metric  # noqa: E402
from suites.vlm import score  # noqa: E402

PROMPT = "</s><s><predict_bbox><predict_classes><output_markdown><predict_text_in_pic>"
MODES = ("single", "double", "triple")
INCOMPLETE = "PAGE_WARNING_CODE_NEMOTRON_PASS_INCOMPLETE"


def options(mode: str) -> dict[str, Any]:
    nemotron: dict[str, Any] = {"passes": f"NEMOTRON_PARSE_PASSES_{mode.upper()}"}
    if mode != "single":
        nemotron["cropBatchSize"] = 8
    if mode == "triple":
        nemotron["tripleRegions"] = "NEMOTRON_PARSE_TRIPLE_REGIONS_UNION"
    return {"preset": "VLM_PRESET_RAW", "presetRaw": "nemotron-parse", "prompt": PROMPT,
            "responseFormat": "RESPONSE_FORMAT_NEMOTRON_PARSE_V3_5", "nemotronParse": nemotron}


def convert(url: str, png: Path, mode: str, timeout: float) -> dict[str, Any]:
    raw = png.read_bytes()
    width, height = struct.unpack(">II", raw[16:24])
    body = json.dumps({"options": options(mode), "pages": [{"pageNo": 1, "png": base64.b64encode(raw).decode(),
                                                            "width": width, "height": height}]})
    started = time.time()
    request = urllib.request.Request(url, data=body.encode(), headers={"Content-Type": "application/json"})
    try:
        with urllib.request.urlopen(request, timeout=timeout) as answer:  # noqa: S310 (the converter's own URL)
            response = json.loads(answer.read())
    except urllib.error.HTTPError as error:
        response = {"http_status": error.code, "error": (error.read() or b"").decode("utf-8", "replace")[:500]}
    except OSError as error:
        response = {"error": f"{type(error).__name__}: {error}"}
    response["wall_s"] = round(time.time() - started, 3)
    response["options"] = options(mode)
    return response


def drive(corpus: Path, url: str, mode: str, out: Path, timeout: float) -> None:
    out.mkdir(parents=True, exist_ok=True)
    for png in sorted((corpus / "docs").glob("*.png")):
        dest = out / f"{png.stem}.json"
        if not dest.exists():
            dest.write_text(json.dumps(convert(url, png, mode, timeout)), encoding="utf-8")
            print(f"{mode} {png.stem[:20]} {json.loads(dest.read_text())['wall_s']}", flush=True)


def score_dir(corpus: Path, responses: Path) -> dict[str, dict[str, Any]]:
    return {f.stem: score.score_page(json.loads(f.read_text()), json.loads((corpus / "truth" / f.name).read_text()))
            for f in sorted(responses.glob("*.json"))}


def mode_metrics(mode: str, s: dict[str, Any]) -> list[Metric]:
    return [Metric(f"teds_{mode}", s["mean_teds"], True), Metric(f"teds_struct_{mode}", s["mean_teds_struct"], True),
            Metric(f"text_sim_{mode}", s["mean_text_sim"], True), Metric(f"failed_pages_{mode}", s["failed_pages"], False)]


def record(results: Path, host: str, corpus: Path, scored: dict[str, dict[str, dict[str, Any]]],
           summaries: dict[str, dict[str, Any]], meta: dict[str, Any], started: str) -> Path:
    identity = frozen.load_identity(corpus)
    harness = harness_provenance(EVAL_DIR.parent)
    pages = sorted(next(iter(scored.values())))
    clean = {p: all(rows[p]["ok"] and INCOMPLETE not in (rows[p].get("warnings") or []) for rows in scored.values())
             for p in pages}
    rec = {
        "schema": history.SCHEMA, "suite": "vlm", "host": host,
        "run_id": run_id(started, meta["converter_commit"], identity["corpus"]["sha256"]),
        "started_at": started, "finished_at": utc_now(),
        "corpus": {"suite": identity["suite"], "version": identity["version"], **identity["corpus"]},
        "grparse": {"commit": meta["converter_commit"], "source": "grpc-vlm-convert commit (--converter-commit)"},
        "images": {"grpc-vlm-convert": {"image": meta["convert_url"], "image_id": None, "repo_digests": [],
                                        "revision": meta["converter_commit"]},
                   "vlm": {"image": meta["vlm_endpoint"], "image_id": None, "repo_digests": [], "revision": meta["vlm_model"]}},
        "flavor": "vlm", "accelerator": {"ep_fallbacks": None},
        "harness": {"commit": harness.commit, "eval_dirty": harness.eval_dirty},
        "metrics": [asdict(m) for mode, s in summaries.items() for m in mode_metrics(mode, s)],
        "classes": {"dpbench": {"evaluated": len(pages), "clean": sum(clean.values())}},
        "summaries": summaries,
    }
    out = history.run_dir(results, "vlm", host, rec["run_id"])
    if out.exists():
        raise SystemExit(f"{out} already exists; a run folder is written once")
    out.mkdir(parents=True)
    rows = [{"relpath": f"{p}.png", "class": "dpbench", "status": "success" if clean[p] else "failure",
             "clean": str(int(clean[p])), "failed_checks": "" if clean[p] else "vlm_page",
             **{f"teds_{m}": f"{scored[m][p]['teds']:.4f}" for m in scored}} for p in pages]
    history.write_tsv(out / "files.tsv", tuple(rows[0]), rows)
    (out / "run.json").write_text(json.dumps(rec, indent=1, sort_keys=True) + "\n", encoding="utf-8")
    (out / "report.md").write_text(report.render_run(rec), encoding="utf-8")
    return out


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--corpus", type=Path, required=True)
    parser.add_argument("--score-only", type=Path, nargs="+", help="score saved response folders, record nothing")
    parser.add_argument("--host", help="the host label the run is recorded under")
    parser.add_argument("--convert-url", help="grpc-vlm-convert HTTP /v1/convert URL")
    parser.add_argument("--converter-commit", help="the grpc-vlm-convert commit serving --convert-url")
    parser.add_argument("--vlm-endpoint", default="", help="the VLM endpoint the converter calls (recorded)")
    parser.add_argument("--vlm-model", default="", help="the model that endpoint serves (recorded)")
    parser.add_argument("--modes", nargs="+", default=list(MODES), choices=MODES)
    parser.add_argument("--results", type=Path, default=Path("/mnt/nas-eval-rw/history"))
    parser.add_argument("--work", type=Path, help="where responses are kept (default <results>/work/vlm-<host>-<time>)")
    parser.add_argument("--timeout", type=float, default=1800.0, help="seconds per page request")
    args = parser.parse_args(argv)
    if args.score_only:
        for folder in args.score_only:
            print(folder.name, json.dumps(score.summary(score_dir(args.corpus, folder))))
        return 0
    if not (args.host and args.convert_url and args.converter_commit):
        parser.error("--host, --convert-url and --converter-commit are required unless --score-only")
    frozen.load_identity(args.corpus)
    started = utc_now()
    work = args.work or args.results / "work" / f"vlm-{args.host}-{started[:19].replace(':', '').replace('-', '')}"
    scored, summaries = {}, {}
    for mode in args.modes:
        drive(args.corpus, args.convert_url, mode, work / f"run-{mode}", args.timeout)
        scored[mode] = score_dir(args.corpus, work / f"run-{mode}")
        summaries[mode] = score.summary(scored[mode])
        print(mode, json.dumps(summaries[mode]), flush=True)
    meta = {"converter_commit": args.converter_commit, "convert_url": args.convert_url,
            "vlm_endpoint": args.vlm_endpoint, "vlm_model": args.vlm_model}
    print(record(args.results, args.host, args.corpus, scored, summaries, meta, started))
    return 0


if __name__ == "__main__":
    sys.exit(main())
