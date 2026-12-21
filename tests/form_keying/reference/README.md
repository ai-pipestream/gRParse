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
