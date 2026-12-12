# The reference for the geometric form keying

`src/form_keying` is held to Docling 2.157.0's geometric form field keying,
result for result. The scripts here run Docling's own `keying.assign` on page
inputs and record everything it does; `form-keying-parity-test` replays the
same inputs through `src/form_keying` and compares the whole answer, bit for
bit: the values, every key text with its atoms in iteration order, every
candidate with its cost terms, the integer program row by row as the solver
receives it, the selection, and the page plan the form field stage derives
from it (`plan_reference.py`): the field items, where each goes (a table
cell, its own paragraph, a form region), and which layout clusters lose
their text to keys or only repeat a value.

Nothing here runs in gRParse. It is the tool that writes
`tests/form_keying/fixtures/*.json.gz`.

## Fixtures

| File | Pages | What |
|---|---|---|
| `synthetic.json.gz` | 120 | `make_synthetic.synthetic_page(0..119)`: the arrangements forms use |
| `soup.json.gz` | 120 | `make_stress.soup_page(0..119)`: boxes thrown on a grid, odd Unicode, ties |
| `crowded.json.gz` | 6 | `make_stress.crowded_page(0..5)`: at docling's page limits, four of them refused |
| `nested.json.gz` | 60 | `make_stress.nested_page(0..59)`: form-like pages whose blocks sit inside form regions, key-value regions and tables |
| `real.json.gz` | 27 | every page with widgets of 13 public IRS and USCIS forms (`real-sources.tsv`: URL and sha256), dumped from Docling's full pipeline |

The generators are a function of the seed alone and gzip is written with a
zero timestamp, so rebuilding a fixture with the pinned versions gives the
same bytes. Thousands more seeds were checked while porting (6,208 pages);
the committed ranges are a sample sized for the repository.

The largest real page (Form 4506-T, 3,193 columns) takes the solver several
seconds, close to the 10 second limit a page gets when serving. The parity
test lifts that limit, so a slow machine reaches the recorded optimum and
does not abstain.

## The layout block rules

`src/form_keying/blocks.h` (`page_blocks`) is held the same way to Docling's
layout post-processing (`docling/utils/layout_postprocessor.py`), which turns
a layout model's detections and a page's text lines into the clusters the
keying reads. `form-keying-blocks-test` replays the pages under
`tests/form_keying/block_fixtures` and compares every region: id, label,
holder, lines, and each box bit for bit.

| File | Pages | What |
|---|---|---|
| `block_fixtures/random.json.gz` | 300 | `make_blocks.blocks_page(0..299)`: paragraphs with detections thrown over them, holders around them |
| `block_fixtures/edges.json.gz` | 8 | `make_blocks.edge_pages()`: two blocks on each other, built around the measures that decide between them |
| `block_fixtures/real.json.gz` | 27 | the same 27 form pages: the layout model's detections and the page's text lines as Docling's pipeline handed them to its post-processing |

4,000 seeds were checked while porting. The committed pages were chosen so
that changing any one rule or threshold of the port fails the test, with
these exceptions, which no page can tell apart: a table under an index on one
box (the two are merged before that rule is reached), and the block taken
when none holds against the others (the surest always does).

```bash
uv pip install rtree
python build_blocks_fixture.py random 0 300 ../block_fixtures/random.json.gz
python build_blocks_fixture.py edges ../block_fixtures/edges.json.gz
python dump_docling_layout.py real-pages-inputs.json real-layout-inputs.json form1.pdf form2.pdf
python build_blocks_fixture.py pages real-layout-inputs.json ../block_fixtures/real.json.gz
```

`dump_docling_layout.py` records, for each page with widgets (the pages of
`real-pages-inputs.json`), the clusters
and cells Docling's layout stage starts its post-processing with and the
clusters it ends with; `build_blocks_fixture.py pages` refuses to write a
fixture when the replay of a recorded page ends with other clusters.

## Environment

The synthetic fixtures need no model files:

```bash
uv venv --python 3.13 && . .venv/bin/activate
uv pip install --no-deps docling==2.157.0 docling-slim==2.157.0
uv pip install docling-core==2.109.0 scipy==1.18.1 numpy langcodes filetype tqdm
```

scipy 1.18.1 bundles HiGHS 1.12.0, which is the version `cmake/FormKeying.cmake`
pins. The solver version, the Python minor version (set iteration order and
the compensated `sum()` of 3.12 and later) and the Unicode version behind
`str.isalpha()` (`scripts/form_keying/gen_unicode_letters.py`) are all part of
the reference; move them together and rebuild every fixture.

Real pages need the whole docling install (`uv pip install docling==2.157.0`)
and its layout and table models.

## Rebuilding

```bash
cd tests/form_keying/reference
python build_fixture.py synthetic 0 120 ../fixtures/synthetic.json.gz
python build_fixture.py soup 0 120 ../fixtures/soup.json.gz
python build_fixture.py crowded 0 6 ../fixtures/crowded.json.gz
python build_fixture.py nested 0 60 ../fixtures/nested.json.gz

python dump_docling_pages.py real-pages-inputs.json form1.pdf form2.pdf
python build_fixture.py pages real-pages-inputs.json ../fixtures/real.json.gz
```

`dump_docling_pages.py` records what docling's form field stage hands to
`assign` on each page with widgets, and what that call answered;
`build_fixture.py pages` refuses to write a fixture when the replay of a
dumped page disagrees with the pipeline's own answer.

## Page input format

Every box is `[left, top, right, bottom]` with a top-left origin, which is how
`form_keying::assign` takes them.

```json
{
  "name": "f1040.pdf#1",
  "page_height": 792.0,
  "widgets": [{"box": [..], "text": null, "name": "f1_01[0]", "type": "/Tx", "flags": 0}],
  "regions": [{"id": 0, "label": "text", "box": [..], "parent": 41,
               "cells": [{"index": 12, "text": "Your first name", "box": [..]}]}],
  "tables": [{"id": 7, "cells": [{"box": [..], "rows": [0, 1], "cols": [2, 3], "text": ""}]}],
  "rules": [[..]]
}
```

`regions` are docling's layout clusters, children included, each once; a
child names the cluster that holds it in `parent` (absent or null for a
cluster of the page itself).
`tables` are the detected cells of each table cluster, by cluster id; a cell
box may be null. `rules` are printed rules, read only for values in tables.

## The checks against chance agreement

`form-keying-units-test` pins what the port had to copy from CPython and
scipy themselves: the iteration order of `set` and `frozenset`
of small integers (it decides the row order of the integer program), the
compensated `sum()`, `str.isalpha()` and `str.isspace()`, and the status
messages scipy writes for each solver outcome.
