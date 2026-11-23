#!/usr/bin/env python3
"""Score a candidate run on the acm-formula suite against frozen arXiv LaTeX, beside the reference.

    python3 eval/suites/acm_formula/run.py --corpus /mnt/nas-corpus/eval/acm-formula/v1 \\
        --candidate out/acm-formula/grparse --out out/acm-formula/score [--grparse-commit SHA]

Truth is truth/formulas.json (see truth.py); the reference is the corpus's
docling/<version>/ folder, documents converted with formula enrichment on.
Candidate documents need formula enrichment too: a formula item without
LaTeX scores as an empty reply. Prints exact matches, median token edit
distance and coverage per side, then the candidate's wins, losses and ties.
Writes results.json (every formula row) and run.json.
"""

from __future__ import annotations

import argparse
import sys
from pathlib import Path

EVAL_DIR = Path(__file__).resolve().parents[2]
if str(EVAL_DIR) not in sys.path:
    sys.path.insert(0, str(EVAL_DIR))

from corpus.provenance import utc_now  # noqa: E402

from suites import runs  # noqa: E402
from suites.acm_formula import score, truth  # noqa: E402

SUITE = "acm-formula"


def load_side(root: Path, keys: set[str]) -> dict[str, dict | None]:
    return {key: runs.read_json(root / f"{key}.json") for key in keys}


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    runs.add_common_args(parser)
    parser.add_argument("--truth", type=Path, help="truth/formulas.json outside a frozen corpus")
    args = parser.parse_args(argv)
    started = utc_now()
    truth_path = args.truth or (args.corpus / "truth" / "formulas.json" if args.corpus else None)
    if truth_path is None:
        raise SystemExit("--corpus or --truth is required")
    formulas = truth.load(truth_path)
    reference = runs.resolve_reference(args)
    keys = {f["doc"] for f in formulas}
    rows = score.score_formulas(formulas, load_side(args.candidate, keys), load_side(reference, keys))
    results = {"suite": SUITE, "summary": score.summary(rows), "formulas": rows,
               "missing_candidate": sorted(k for k in keys if not (args.candidate / f"{k}.json").is_file())}
    record = runs.run_record(SUITE, args.corpus, args.candidate, reference, args.grparse_commit, started)
    runs.write_outputs(args.out, record, results)
    s = results["summary"]
    print(f"{SUITE}: {s['formulas']} formulas")
    print(f"{'side':10} {'scored':>6} {'exact':>6} {'median':>7} {'mean':>7}")
    for side in ("candidate", "reference"):
        x = s[side]
        print(f"{side:10} {x['scored']:6d} {x['exact']:6d} {x['median_distance'] or 0:7.3f} {x['mean_distance'] or 0:7.3f}")
    print(f"candidate vs reference: {s['wins']} wins, {s['losses']} losses, {s['ties']} ties")
    return 0


if __name__ == "__main__":
    sys.exit(main())
