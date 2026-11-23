#!/usr/bin/env python3
"""Score a candidate run on the acm-text suite: words, leaks, paragraph order and the difference catalog.

    python3 eval/suites/acm_text/run.py --corpus /mnt/nas-corpus/eval/acm-text/v1 \\
        --candidate out/acm-text/grparse --out out/acm-text/score [--grparse-commit SHA]

The reference is the corpus's docling/<version>/ folder (--reference names one
when there are several). Writes results.json (summary, per-document rows,
catalog themes and categories) and run.json (corpus identity, candidate,
reference, harness and host).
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
from suites.acm_text import diff_catalog, words  # noqa: E402

SUITE = "acm-text"


def score(loaded: runs.Loaded) -> dict:
    scored = words.score_documents(loaded.pairs)
    rows = diff_catalog.catalog(loaded)
    return {"suite": SUITE, "summary": scored["summary"], "themes": diff_catalog.theme_counts(rows),
            "documents": scored["documents"], "catalog": rows, "unpaired": runs.unpaired(loaded)}


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    runs.add_common_args(parser)
    args = parser.parse_args(argv)
    started = utc_now()
    reference = runs.resolve_reference(args)
    keys = runs.doc_keys(args.corpus) if args.corpus else None
    loaded = runs.load_dirs(args.candidate, reference, keys)
    results = score(loaded)
    record = runs.run_record(SUITE, args.corpus, args.candidate, reference, args.grparse_commit, started)
    runs.write_outputs(args.out, record, results)
    s = results["summary"]
    print(f"{SUITE}: {s['documents']} documents, reference words in candidate {s['reference_words_in_candidate']}, "
          f"candidate words in reference {s['candidate_words_in_reference']}, leaked words {s['leaked_words']}, "
          f"paragraph order {s['paragraph_order']} over {s['paragraph_pairs']} pairs")
    missing = results["unpaired"]["missing_candidate"]
    if missing:
        print(f"{len(missing)} documents have no candidate JSON (first: {missing[0]})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
