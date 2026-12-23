# Oracle comparisons

Opt-in batteries that score gRParse against an external reader on a real
corpus. Nothing here runs in the CI gate; each script exits 77 (the CTest
skip code) when its inputs are not configured, so a green build never
means one of these ran.

Versioned test sets (frozen corpora with truth and a reference run, each
identified by a corpus hash) and their scorers are in `eval/suites/`; see
`eval/suites/README.md`.

## compare_vlm.py: an open vision-language model as oracle

Asks a running gRParse for markdown and an OpenAI-compatible vision
endpoint for markdown page by page, then scores agreement (letter
similarity, word recall/precision, heading and table-row counts) and
records timing and tokens per second. The endpoint is whatever serves the
model; `grpc-vlm-convert/serving/north-micro-vision/` serves Cohere Labs'
North Micro Vision Instruct (Apache 2.0) on NVIDIA, Intel XPU or CPU, so
the same corpus can be run once per accelerator with `EVAL_LABEL` naming
the leg.

```sh
uv run --with grpcio --with grpcio-tools \
  env GRPARSE_TARGET=localhost:50051 VLM_ENDPOINT=http://localhost:8086 \
      EVAL_CORPUS=/path/to/pdfs EVAL_LABEL=cuda \
  python eval/compare_vlm.py
```

Outputs land in `eval/out/<label>/`: the two markdowns per file,
`report.json`, and `report.md`. gRParse's gRPC must be reachable from the
host (`compose.stack.expose-grpc.yaml` publishes it); the Intel leg of
gRParse itself is `compose.stack.openvino.yaml`.

The oracle is not ground truth. High agreement says both read the page the
same way; low agreement says where to look, and the two markdowns are kept
side by side for exactly that.

## Scorecard: structural regression against a baseline, correctness against truth

`eval/scorecard/` scores what a running gRParse produces for a fixed corpus
two ways: against summaries committed under `eval/scorecard/baseline/` (drift
from the last recorded run) and against hand-written ground truth under
`eval/scorecard/truth/` (distance from what the source document says). The
corpus is `eval/scorecard/corpus.json`: fixtures under `tests/golden/corpus/`
(docx, xlsx, pptx, pdf, html, md, eml, xml, epub, png) plus external files
referenced by absolute path and never copied in (`EVAL_EXTERNAL_CORPUS=<dir>`
redirects where they are looked up). An external file that is missing is
reported as skipped, never as a pass.

```sh
uv run --with grpcio --with grpcio-tools python eval/scorecard/run.py             # score
uv run --with grpcio --with grpcio-tools python eval/scorecard/run.py --repeat 2  # score + stability
uv run --with grpcio --with grpcio-tools python eval/scorecard/run.py --record \
    --reason "why the baseline moved"                                          # re-record summaries and gates
uv run --with grpcio --with grpcio-tools python eval/scorecard/run.py --record-floors \
    --repeat 2 --only <doc-id>                                                 # gates only, summaries untouched
EVAL_REQUIRE=1 uv run --with grpcio --with grpcio-tools python eval/scorecard/run.py   # pre-release: no skips
uv run python eval/scorecard/tests/run_tests.py                                 # metric and corpus integrity tests
```

The unit tests need no service and no network. Besides the metric functions
they check the corpus itself: every `corpus.json` entry resolves to a file and
every file is referenced, each in-repo fixture still hashes to the sha256
pinned in `eval/scorecard/fixtures/manifest.json`, no fixture or scorecard file
is above 2 MB and the corpus stays under its pinned ceiling, no personal
document is present under either tree, every truth file validates against a
strict schema and names a document the corpus holds, every corpus document has
a baseline and no baseline outlives its entry, and every truth floor in
`baseline/_meta.json` is recomputed from the committed baseline so a floor can
never sit above a score that was actually recorded. Changing a fixture is
therefore deliberate: regenerate with `fixtures/build_all.sh`, rewrite the
digests with `fixtures/write_manifest.py`, and say in the commit why the bytes
moved.

`GRPARSE_TARGET` (default `localhost:50051`) and `EVAL_LABEL` (default
`live`) name the leg; outputs land in `eval/out/scorecard/<label>/`:
`report.md` (one row per document plus a truth table), `report.json`,
`summaries/<doc-id>.json` (the same projection the baseline holds) and
`markdown/<doc-id>.md`.

Exit codes: `0` every scored document is within tolerance, `1` at least one
regression (or, under `--require`, anything skipped), `77` (the CTest skip
code) when gRParse is unreachable, grpcio is not importable, or the corpus
resolves to nothing.

### Baseline metrics (drift)

Per document the summary keeps the ordered reading sequence (label, level,
normalized text and its hash), the heading hierarchy, every table grid with
spans, each picture with its parent group and preceding heading, the group
tree, counts, harness-derived warnings and a cross-collector agreement section
from `claims` and `field_sources`. Image bytes are reduced to a length and a
digest. The metrics and their tolerances are constants in
`eval/scorecard/scoring.py`, one rationale each: text similarity, reading-order
edit similarity, table cell F1 and structure match, heading score, picture
placement, new-warning count and field-winner agreement.

The rule: a regression blocks a change unless the baseline is shown to be
wrong. In that case the baseline is re-recorded in the same change
(`--record --reason "..."`), and the reason lands in the report notes and in
`baseline/_meta.json`.

### Truth metrics (correctness)

A baseline only says "different from yesterday". `eval/scorecard/truth/<doc-id>.json`
says what the document actually contains, derived from the source and never
from parser output, and `eval/scorecard/truth_metrics.py` scores the live
summary against it on an absolute scale where 1.0 means "matches the source":

| metric | what it measures |
|---|---|
| `truth_headings` | F1 of truth headings found among live headings (normalized prefix match either way) |
| `truth_heading_levels` | share of the matched headings whose level is exact |
| `truth_order` | longest in-order run over the anchors located in the full reading text |
| `truth_anchors_found` | share of anchors present anywhere in the reading text; the detail line adds how many still open a paragraph |
| `truth_table_cells` | F1 over the sampled cells (right text at the right row and column; the detail adds text-anywhere for a shifted grid) |
| `truth_figures` | share of figures whose picture sits after its anchor text and before the next anchor |

To author a truth file, open the source, not the output: docx/pptx/xlsx are
zip plus XML (`unzip -p`, or `uv run --with python-docx`, `--with python-pptx`,
`--with openpyxl`), PDFs give up their text with `pdftotext -layout` and their
pages with `pdftoppm` (`tesseract` for a scan), markup is read as is. Write:

- `headings`: `[{"text", "level"}]` in order. Level 0 is a title element
  (docx Title style, html/epub `<title>`, a deck's title slide); every other
  heading carries its nominal source level (`<h2>` and `## ` are 2, docx
  Heading 2 is 2, a numbered `1.1` is 2).
- `anchors`: 10 to 40 short unique snippets, the opening words of paragraphs,
  in the order they must be read; make them cross columns and pages so a
  column-major or interleaved read shows as a break. Furniture (running
  headers, page numbers, footnotes) is never an anchor.
- `tables`: `[{"table": <hint>, "cells": [[row, col, "text"], ...]}]`, a handful
  of cells per table, zero-based, a span named by its top-left cell, an empty
  string for a cell that must survive empty. The hint is documentation; each
  truth table is paired with the live table that hits most of its cells.
- `figures`: `[{"after": "<anchor of the paragraph the figure follows>", "caption": "..."}]`.
- `source` (one line naming the derivation) and `notes` (how each list was read).

Keep it small and certain: a fact you are not sure of is left out, not guessed.

### Gates: floors, latency, stability

`baseline/_meta.json` holds a `gates` row per document. Truth scores are
recorded there as floors the first time they are recorded (`--record`, or
`--record-floors` to leave the summaries alone); a scoring run fails a document
when any truth metric drops more than 0.02 below its floor. Floors are a
ratchet: a record raises a floor when live is higher and never lowers one
silently. Lowering needs `--reason`, and the change (before, after, reason)
is appended to the meta history. The report shows both columns, "vs baseline"
and "vs truth", and the truth table prints the absolute score next to its
floor so a reader sees how far from 1.0 each document still is.

Latency is scored by default: a document fails when its median `elapsed_ms`
exceeds `max(baseline * 1.25, baseline + 500 ms)`. The baseline is the median
of the runs at record time (one run unless `--repeat N`). `EVAL_LATENCY=off`
(or `--no-latency`) disables the gate; developers scoring a CPU-only dev
instance against a CUDA-recorded baseline run with it off.

Stability: `--repeat N` (default 1) converts each document N times and
compares the summaries; the report says `stable`/`unstable` with the first
differing field. Recording with `--repeat 2` stores the observed stability, so
a known-unstable document is a known row that a later fix flips to stable
(re-record to lock it), while a stable document going unstable is a regression.

Memory is informational only: when `EVAL_METRICS_URL` (or, for a local
target with no explicit URL, the `parse-stack-grparse-1` container's
`:9464/metrics`, its address read with a read-only `docker inspect`) exposes
`process_resident_memory_bytes`, the report notes the RSS before and after the
run; when docker is unavailable or the endpoint exposes nothing, the note says
memory was not sampled. A private instance on a published host port is a
local target too, so it resolves to the stack container unless
`EVAL_METRICS_URL` names its own exporter.

### Zero-skip (pre-release) mode

`EVAL_REQUIRE=1` or `--require` turns every skip into a failure with a message
naming what was missing: the external corpus file, the unreachable service,
the missing grpcio. A release battery runs the scorecard in this mode so a
green result cannot be an empty one.

### Generated fixtures

`eval/scorecard/fixtures/build_all.sh` regenerates the authored fixtures into
`tests/golden/corpus/` (LibreOffice, poppler, ImageMagick and `uv` needed):

| fixture | doc id | generator | exercises |
|---|---|---|---|
| `two-column.pdf` | `pdf-two-column` | `two_column_pdf.py` (Flat ODT from `gatsby_excerpt.txt`, `soffice` to PDF) | two columns, two-line title, running header, page-number footer, two footnotes, numbered headings, hyphenated line ends |
| `rotated-scan.pdf` | `pdf-rotated-scan` | `rotated_scan.sh` (page 1 above, 150 dpi grayscale, rotated 90 degrees) | OCR of a rotated scan, no text layer |
| `notes.pptx` | `pptx-notes` | `pptx_notes.py` | title slide, two-level bullets, a table, speaker notes on three slides |
| `figures.docx` | `docx-figures` | `docx_figures.py` (PNGs drawn with `convert`) | two captioned figures anchored mid-body under numbered headings |
| `sixty-sheets.xlsx` | `xlsx-sixty-sheets` | `xlsx_sixty_sheets.py` | 60 sheets, a merged three-column title over a bold header row, a 40-column sheet |
| `form.docx`, `form.pdf` | `docx-form`, `pdf-form` | `docx_form.py` (docx, then `soffice` to PDF) | label/value table with empty cells and ballot-box checkboxes |
| `charts.xlsx` | `xlsx-charts` | `xlsx_charts.py` (data in `chart_data.py`; also paints the charts to `eval/chart_derender/renders/`) | three sheets, each a data table plus one chart: two-series column chart with title and axis titles, one-series line chart with a title, pie chart with no title |
| `charts.pptx` | `pptx-charts` | `pptx_charts.py` (data in `chart_data.py`) | title slide plus three titled chart slides: two-series column chart, pie chart with a title, line chart with no chart title |

`long-text.pdf`, `mixed.pdf` and `scanned-image.pdf` are copied from
`grpc-pdf-inspector/demos/sample-data/`, which generates them itself
(`node-client`, `npm run samples`). `quickstart-sample.pdf` (`pdf-quickstart-sample`) is a byte copy of
`quickstart/sample.pdf`, the first document a new user parses, and a corpus
test keeps the two identical: a born-digital page that must be read from its
text layer beside a 150 dpi scan that only OCR reads (ai-pipestream/gRParse#162).
Its latency gate was recorded on a CPU host, where OCR of the scan is most
of the time; on another host score it with `EVAL_LATENCY=off`. A CPU and a
CUDA host may also read page 2 differently (the recognizer runs on a
different execution provider), so its OCR floors hold for the CPU stack the
baseline was recorded on. Gatsby prose is public domain (Project
Gutenberg transcription); every other fixture text was written for the
fixture. Fixtures stay under 2 MB each.

`tests/golden/corpus/formats/` is not part of the scored corpus: it holds one
small synthetic fixture for each `InputFormat` the scored files do not cover
(AsciiDoc, CSV, LaTeX, WebVTT, the legacy and OpenDocument office formats,
RTF, MHTML, DocLang, METS, XBRL, BoxNote, Docling JSON, iWork, AFP, EBCDIC,
audio, video) plus `table-picture.pdf`, the pending Docling parity fixture.
`tests/golden/build_format_fixtures.py` regenerates them (LibreOffice and
ffmpeg needed). `tests/golden/corpus_manifest.textproto`, typed by
`tests/golden/corpus_manifest.proto`, lists every file under
`tests/golden/corpus` with the `InputFormat` it must resolve to, the
collector it must route to, and the tier a full golden of its parse needs;
`golden-corpus-test` (unit tier) reads the directory against it and fails
when an `InputFormat` value has no fixture.

Metric and summary code lives outside the service; the CTest registration
(`LABELS eval`, `SKIP_RETURN_CODE 77`, like `vlm-oracle-eval`) is a
`CMakeLists.txt` change made alongside the runner.

The two chart fixtures and their truth files quote one data module, so the
truth cannot drift from the fixture; both generators pin document
properties and rewrite the package (and, for the deck, each chart's
embedded workbook) with fixed zip timestamps, and repeat runs are
byte-identical. `eval/chart_derender/` holds the enrich-side evidence for
the opt-in chart derender leg (`compare.py`, its README with the measured
numbers per VLM endpoint); it dials grpc-enrich, not gRParse.

## S3 corpus eval: every object of a bucket through the shape battery

`eval/s3/` runs a whole corpus that lives in an S3-compatible bucket (the
fleet uses RustFS; `compose.stack.s3.yaml` brings a private one up under the
`s3` profile) through gRParse's unary parse and a battery of named shape
checks over the merged `Document`, grouped by file type and by parser type
(which collectors' items ended up in the result). Objects are fetched into
memory only; nothing of the corpus is written to disk. Each object is parsed
twice (byte identity), a sample per extension once more under a name with
no extension (routing and origin from the bytes alone), and every check is
a small documented function in `eval/s3/checks/`: integrity and placement
of every item, colon-free custom fields and typed warnings, claims and
sources naming known collectors, origin mimetype against the extension,
pages and boxes, text presence, table grids, sheet, slide, picture, heading,
mail, book, OCR, reading-order and chart shapes. Configuration is
environment only (`EVAL_S3_ENDPOINT`, `EVAL_S3_BUCKET`, the AWS or
`EVAL_S3_*` credential pair, `GRPARSE_TARGET`, globs and limits); outputs
land in `eval/out/s3/<label>/report.md` and `report.json` with the (parser
type x file type) matrix and the failures grouped by cause. Exit codes
follow the scorecard's: 0 all green, 1 any failure, 77 when the bucket or
gRParse is unreachable or the selection is empty. Seeding from the sibling
repositories' fixtures, the check list, and how to add a check are in
`eval/s3/README.md`; the tool's own tests run with
`uv run python eval/s3/tests/run_tests.py`.

## Local directory corpus eval and run-over-run drift analysis (`eval/corpus/`)

`eval/corpus/run.py` runs the `eval/s3/` shape battery directly against a local
directory corpus (15,000+ documents) without requiring S3 or pre-listing the
directory tree:

- **Zero-stall streaming discovery (`walk_corpus` in `walker.py`)**: walks `corpus_dir` lazily
  with recursive `os.scandir` (skipping `.git`, `node_modules`, `__pycache__`,
  `.DS_Store`, `*.layout.json` companions, and hidden entries) and checks
  `.ebc` companion `<stem>.layout.json` files in $O(1)$ on disk.
- **Bounded in-flight execution**: keeps at most `2 * workers` futures active in
  `ThreadPoolExecutor`, harvesting completions with `FIRST_COMPLETED` so memory
  stays bounded and slow documents do not block checkpointing.
- **Crash-resumable `results.jsonl` journal and sharded outputs**: appends one
  JSON line per completed document to `<out>/corpus/<label>/results.jsonl` and
  flushes immediately. When `--save-outputs` is enabled (the default), markdown
  and canonical JSON outputs are written atomically under
  `<out>/corpus/<label>/outputs/<sha256[:2]>/<sha256>.{md,json}`. Passing
  `--resume` reads `(relpath, size_bytes)` keys from `results.jsonl` in $O(N)$
  and skips already-evaluated files during the walk.
- **Live Prometheus telemetry (`eval/corpus/metrics.py`)**: writes
  `<out>/corpus/<label>/metrics.prom` and serves an optional HTTP `/metrics`
  endpoint (`--metrics-port 9465` or `0` for an ephemeral port) exporting
  `grparse_eval_documents_total`, `grparse_eval_check_failures_total`,
  `grparse_eval_duration_seconds`, `grparse_eval_progress_ratio`, and
  `grparse_eval_throughput_docs_per_second`.

```sh
uv run --with grpcio --with grpcio-tools python eval/corpus/run.py \
  --corpus-dir /path/to/corpus --target localhost:50051 --label run-1 --workers 4 \
  --metrics-port 9465

# Resume an interrupted run:
uv run --with grpcio --with grpcio-tools python eval/corpus/run.py \
  --corpus-dir /path/to/corpus --label run-1 --resume

# Compare two runs and gate on regressions:
uv run python eval/corpus/analyze.py \
  --baseline eval/out/corpus/run-1/results.jsonl \
  --candidate eval/out/corpus/run-2/results.jsonl \
  --out-json eval/out/corpus/run-2/drift.json \
  --out-md eval/out/corpus/run-2/drift.md \
  --fail-on-new-failures --max-error-rate-delta 0.01 --max-p95-regression-pct 20

# Unit and integration tests (no network or running service needed):
uv run python eval/corpus/tests/run_tests.py
```

### One command, and runs that say what produced them

`GetServiceInfo` reads the same version string for every commit between two
tags, so a number from it cannot be pinned to code. Every run now writes
`run.json` beside `results.jsonl` (`eval/corpus/provenance.py`):

- `grparse.commit`: from the image label `org.opencontainers.image.revision`
  (publish.yml and ci.yml set it, and so do local builds through
  `scripts/build-image.sh` or `GRPARSE_REVISION=$(scripts/revision.sh) docker
  compose build`; an uncommitted tree reads `<sha>-dirty`), or
  `--grparse-commit` for an image built without it; `null` with the reason
  when neither exists, never a guess
- `stack.services`: with `--compose-project`, every container of that compose
  project: image reference, image id, repo digests, revision and version
  labels, and gRParse's `GRPARSE_*` environment minus anything credential-shaped
- `corpus`: sha256 over the sorted `relpath<TAB>size<TAB>sha256` lines of the
  documents in the run (written as `corpus-manifest.tsv`, so anyone can rehash
  it), with the file count and bytes
- `config` (passwords counted, never stored), `harness` (the eval code's own
  commit, and whether `eval/` had uncommitted changes, since a changed check
  moves verdicts too), `host`, `started_at` and `finished_at` in UTC, and a
  `headline` of the counts below

`--resume` refuses to continue a run on a different stack or gRParse commit.
`report.md` and `report.json` carry the same block.

`analyze.py` leads every summary with the **clean-output rate** (a document is
clean when it fails no check; `parse_succeeds` is a check, so a failed parse is
never clean) beside the **SUCCESS rate** (`CONVERSION_STATUS_SUCCESS`), overall
and per class, where a class is the directory holding the document
(`napierone/doc`, `court`). It also prints the battery-rule clean rate, which
ignores `warnings_typed` and `custom_field_keys` the way the realdata ledger of
2026-10-07 did (1,565 of 1,810 on c8ff4ce), and lists every failure class:
non-SUCCESS statuses grouped by cause, then documents per failed check. A
parse that any time limit cut short counts as failed even when its status is
SUCCESS (the `no_timeouts` check), and every latency number, in `report.md`,
`analysis.md`, the drift report and the metrics, is over the documents whose
parse succeeded: failed, partial and timed-out ones are left out and counted
beside it as "not timed", so a run that gives up early cannot read as a fast
one. A
drift report opens with what changed between the runs (gRParse commit, each
service's image, corpus hash, config, gRParse env), refuses runs over
different corpus hashes unless `--allow-corpus-mismatch`, and gates on
`--max-clean-rate-drop`. An eval/s3 `report.json`, the battery's own format,
is accepted as a baseline; it carries no provenance and no hashes.

`scripts/eval-corpus.sh` does all of it in one command: it brings the parsers
up from published images as compose project `grparse-eval` (gRPC on
`EVAL_GRPC_PORT`, default 50151, nothing else published, never built, so it
runs beside `parse-stack`), runs the corpus with `--repeat 2` as the battery
did, writes `analysis.md`, compares with the newest earlier run over the same
corpus hash (`drift.md`), prints the headline and tears the stack down.

```sh
scripts/eval-corpus.sh --corpus /data/realdata --passwords-file ~/passwords.txt     # :latest, CUDA
scripts/eval-corpus.sh --corpus /data/realdata --flavor cpu --models-image --tag 0.2.1
scripts/eval-corpus.sh --corpus /data/realdata --existing parse-stack                 # the running stack
scripts/build-image.sh cpu                                                          # a local build, labelled
scripts/eval-corpus.sh --corpus /data/realdata --flavor cpu --grparse-image grparse-local-cpu
scripts/eval-corpus.sh --corpus /data/realdata --baseline eval/out/s3/realdata-1/report.json
uv run python eval/corpus/analyze.py --list-runs eval/out/corpus                     # run history
```

### Live Prometheus & Grafana drift dashboard

When running `eval/corpus/run.py` with `--metrics-port 9465` (or
`EVAL_RUNNER_METRICS_PORT=9465`), layer `compose.stack.observability.yaml` to scrape
both `grparse:9464` and `host.docker.internal:9465` every `5s`:

```sh
docker compose -f compose.stack.yaml -f compose.stack.observability.yaml --profile observability up -d
```

Grafana listens on `http://127.0.0.1:${GRAFANA_PORT:-3000}` (anonymous Viewer
enabled for local dev) with two provisioned dashboards under
`compose/grafana/dashboards/`:
- `grparse-pipeline-overview.json` (*gRParse Pipeline & Collector Telemetry*)
- `grparse-corpus-eval.json` (*gRParse Corpus Evaluation & Drift Tracker*),
  keyed by the `run_label` template variable (`EVAL_LABEL`).
