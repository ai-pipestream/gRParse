#!/usr/bin/env python3
"""Formula truth for the acm-formula suite: arXiv LaTeX blocks frozen with the box they were matched at.

    python3 eval/suites/acm_formula/truth.py <pairs.json> <matched_run_dir> <docs_dir> <truth/formulas.json>

<pairs.json> pairs arXiv display-math blocks with formula items of one run
(<matched_run_dir>/<stem[:40]>.json, the item named by self_ref). Each pair is
frozen with that item's page and box (page fractions, top-left origin, the
union of its boxes on its first page), so any later run is matched by box
and not by an item index that only that run had. <docs_dir> holds the PDFs;
each paper is keyed by its path there without the extension.
"""

from __future__ import annotations

import json
import sys
from pathlib import Path
from typing import Any

EVAL_DIR = Path(__file__).resolve().parents[2]
if str(EVAL_DIR) not in sys.path:
    sys.path.insert(0, str(EVAL_DIR))

from suites import runs  # noqa: E402
from suites.geometry import first_page_box  # noqa: E402

SCHEMA = "grparse.eval.acm-formula-truth/1"
KEPT = ("arxiv", "orig", "truth", "numbers", "env", "how")


def find_item(doc: dict[str, Any], self_ref: str) -> dict[str, Any] | None:
    for index, item in enumerate(doc.get("texts") or []):
        if (item.get("self_ref") or f"#/texts/{index}") == self_ref:
            return item
    return None


def doc_key(docs: Path, paper: str) -> str:
    hits = [p for p in docs.rglob("*.pdf") if p.stem == paper] or [p for p in docs.rglob("*.pdf")
                                                                     if p.stem.startswith(paper[:40])]
    if len(hits) != 1:
        raise SystemExit(f"{docs}: {len(hits)} PDFs match paper {paper!r}")
    return hits[0].relative_to(docs).with_suffix("").as_posix()


def build(pairs: list[dict[str, Any]], matched: Path, docs: Path) -> dict[str, Any]:
    formulas, keys = [], {}
    for pair in pairs:
        doc = runs.read_json(matched / f"{pair['paper'][:40]}.json")
        item = doc and find_item(doc, pair["self_ref"])
        located = item and first_page_box(doc, item)
        if not located:
            raise SystemExit(f"{matched}: no box for {pair['paper'][:40]} {pair['self_ref']}")
        key = keys.setdefault(pair["paper"], doc_key(docs, pair["paper"]))
        formulas.append({"id": f"{key}#{pair['self_ref']}", "doc": key, "page": located[0],
                         "box": [round(v, 6) for v in located[1]], **{k: pair[k] for k in KEPT}})
    return {"schema": SCHEMA, "formulas": formulas}


def load(path: Path) -> list[dict[str, Any]]:
    data = json.loads(path.read_text(encoding="utf-8"))
    if data.get("schema") != SCHEMA:
        raise SystemExit(f"{path}: schema {data.get('schema')!r}, expected {SCHEMA}")
    return data["formulas"]


def main(argv: list[str] | None = None) -> int:
    argv = sys.argv[1:] if argv is None else argv
    if len(argv) != 4:
        print(__doc__, file=sys.stderr)
        return 2
    pairs = json.loads(Path(argv[0]).read_text(encoding="utf-8"))["pairs"]
    truth = build(pairs, Path(argv[1]), Path(argv[2]))
    out = Path(argv[3])
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_text(json.dumps(truth, indent=1, ensure_ascii=False) + "\n", encoding="utf-8")
    print(f"{len(truth['formulas'])} formulas over {len({f['doc'] for f in truth['formulas']})} papers")
    return 0


if __name__ == "__main__":
    sys.exit(main())
