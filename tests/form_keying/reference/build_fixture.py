"""Write a parity fixture: page inputs with docling's results beside them.

    python build_fixture.py synthetic 0 120 synthetic.json.gz
    python build_fixture.py soup 0 120 soup.json.gz
    python build_fixture.py crowded 0 6 crowded.json.gz
    python build_fixture.py nested 0 60 nested.json.gz
    python build_fixture.py pages real-pages-inputs.json real.json.gz

The first four generate pages for a range of seeds (form-like pages, boxes
thrown on a grid, pages past docling's size limits, form-like pages with
nested regions); the last takes page
inputs dumped from real documents (dump_docling_pages.py). A name ending in
.gz is written gzip-compressed, which is how the fixtures are committed.
"""

from __future__ import annotations

import gzip
import json
import sys
from importlib.metadata import version

from make_stress import crowded_page, nested_page, soup_page
from make_synthetic import synthetic_page
from reference import expected_for, solve_seconds


def main() -> None:
    mode = sys.argv[1]
    makers = {"synthetic": synthetic_page, "soup": soup_page, "crowded": crowded_page, "nested": nested_page}
    if mode in makers:
        first, last, out = int(sys.argv[2]), int(sys.argv[3]), sys.argv[4]
        pages = [makers[mode](seed) for seed in range(first, last)]
    elif mode == "pages":
        with open(sys.argv[2], encoding="utf-8") as handle:
            pages = json.load(handle)["pages"]
        out = sys.argv[3]
    else:
        raise SystemExit(__doc__)
    # What docling's pipeline answered for a dumped page, kept out of the
    # fixture: the replay below has to reproduce it.
    recorded = [page.pop("pipeline", None) for page in pages]
    cases = [{"input": page, "expected": expected_for(page)} for page in pages]
    for case, pipeline in zip(cases, recorded):
        if pipeline is None:
            continue
        expected = case["expected"]
        replayed = {
            "status": expected["status"],
            "selected": sorted(expected["selected"]),
            "keys": [
                expected["key_texts"][expected["candidates"][i]["key"]]["text"] for i in sorted(expected["selected"])
            ],
        }
        if replayed != pipeline:
            raise SystemExit(
                f"{case['input']['name']}: the dumped page does not replay to what "
                f"docling's pipeline answered\n  pipeline {pipeline}\n  replayed {replayed}"
            )
    fixture = {
        "reference": {
            "docling": version("docling-slim"),
            "docling_core": version("docling-core"),
            "scipy": version("scipy"),
            "python": sys.version.split()[0],
        },
        "cases": cases,
    }
    text = json.dumps(fixture, ensure_ascii=False, separators=(",", ":")) + "\n"
    data = text.encode("utf-8")
    if out.endswith(".gz"):
        # mtime 0, so the same pages always give the same file.
        data = gzip.compress(data, compresslevel=9, mtime=0)
    with open(out, "wb") as handle:
        handle.write(data)
    statuses: dict[str, int] = {}
    for case in cases:
        status = case["expected"]["status"]
        statuses[status] = statuses.get(status, 0) + 1
    print(f"{len(cases)} cases -> {out}; statuses {statuses}")
    if solve_seconds:
        print(f"{len(solve_seconds)} solver calls, slowest {max(solve_seconds):.2f} s (docling's limit is 10 s)")


if __name__ == "__main__":
    main()
