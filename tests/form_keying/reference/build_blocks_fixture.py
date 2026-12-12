"""Write a fixture for form-keying-blocks-test: page inputs with the layout
clusters Docling's layout post-processing makes of them.

    python build_blocks_fixture.py random 0 300 ../block_fixtures/random.json.gz
    python build_blocks_fixture.py edges ../block_fixtures/edges.json.gz
    python build_blocks_fixture.py pages real-layout-inputs.json ../block_fixtures/real.json.gz

The first generates pages for a range of seeds (make_blocks.py); the second
writes the pages built by hand around single measures; the third takes page
inputs recorded from real documents (dump_docling_layout.py) and
refuses to write a fixture when the replay of a page disagrees with the
clusters Docling's pipeline itself ended with.
"""

from __future__ import annotations

import gzip
import json
import sys
from importlib.metadata import version

from blocks_reference import expected_for
from make_blocks import blocks_page, edge_pages


def _same(replayed: list[dict], pipeline: list[dict]) -> bool:
    """Whether the replay gives the pipeline's top-level clusters: ids, labels, cells, boxes to 0.001."""
    held = {region["id"]: region for region in replayed}
    for cluster in pipeline:
        region = held.get(cluster["id"])
        if region is None or region["label"] != cluster["label"]:
            return False
        if sorted(cell["index"] for cell in region["cells"]) != cluster["cells"]:
            return False
        if any(abs(a - b) > 0.0011 for a, b in zip(region["box"], cluster["box"])):
            return False
    return True


def main() -> None:
    mode = sys.argv[1]
    if mode == "random":
        first, last, out = int(sys.argv[2]), int(sys.argv[3]), sys.argv[4]
        pages = [blocks_page(seed) for seed in range(first, last)]
    elif mode == "edges":
        pages, out = edge_pages(), sys.argv[2]
    elif mode == "pages":
        with open(sys.argv[2], encoding="utf-8") as handle:
            pages = json.load(handle)["pages"]
        out = sys.argv[3]
    else:
        raise SystemExit(__doc__)
    recorded = [page.pop("pipeline", None) for page in pages]
    cases = [{"input": page, "expected": expected_for(page)} for page in pages]
    for case, pipeline in zip(cases, recorded):
        if pipeline is not None and not _same(case["expected"]["regions"], pipeline):
            raise SystemExit(f"{case['input']['name']}: the recorded page does not replay to the pipeline's clusters")
    fixture = {
        "reference": {
            "docling": version("docling-slim"),
            "docling_core": version("docling-core"),
            "python": sys.version.split()[0],
        },
        "cases": cases,
    }
    data = (json.dumps(fixture, ensure_ascii=False, separators=(",", ":")) + "\n").encode("utf-8")
    if out.endswith(".gz"):
        data = gzip.compress(data, compresslevel=9, mtime=0)
    with open(out, "wb") as handle:
        handle.write(data)
    regions = sum(len(case["expected"]["regions"]) for case in cases)
    held = sum(1 for case in cases for region in case["expected"]["regions"] if region["parent"] is not None)
    print(f"{len(cases)} cases -> {out}; {regions} regions, {held} of them held by another")


if __name__ == "__main__":
    main()
