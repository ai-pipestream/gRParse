# Frozen eval suites (`eval/suites/`)

Versioned test sets and the scorers that read them. A suite version is a
frozen copy of its inputs, its truth and the reference output it is compared
against; once a version is frozen its files do not change, and a new input set
or new truth is a new version. Every score names the corpus hash it was
computed on, so two scores compare only when their hashes match.

## Layout of a frozen corpus

The corpora live on the NAS share `eval_corpora` (`192.168.1.211:/Volume1/eval_corpora`)
under `<suite>/v<N>/`. The share is exported read-only to the LAN and
read-write only to krick. krick mounts it twice: `/mnt/nas-eval` read-only for
scoring, and `/mnt/nas-eval-rw` used only to freeze a new version. Document
files (ACM PDFs among them) stay there and are not committed.

```
<suite>/v1/
  docs/                  inputs, at the relative paths every other folder repeats
  truth/                 truth the suite scores against, where it has its own
  docling/<version>/     reference JSON from docling-serve <version>, <relpath>.json per input
  manifest.tsv           relpath<TAB>size<TAB>sha256 per file, sorted (the eval/corpus format)
  corpus.json            suite, version, corpus hash (sha256 of manifest.tsv), file count, bytes, sources
```

```sh
python3 eval/suites/frozen.py verify /mnt/nas-eval/acm-text/v1     # rehash every file
python3 eval/suites/frozen.py manifest <dir> --suite <name> --version <N> --source "<where from>"
```

`verify` fails on a missing, extra or changed file. Every scorer checks that
`manifest.tsv` still hashes to the identity in `corpus.json` before it runs.

## Version 1

| Suite | Files | Corpus hash | Contents |
|---|---|---|---|
| `smoke` | 65 | `1c4b7745d3d3e1e939405255b01df15261f3dbfe172b92ee8989718306a03561` | `tests/golden/corpus` |
| `acm-text` | 202 | `5e8195ce5ce8da77ab66b394547b5966e8ebf38d96546fc170eaaa20c2f34aaf` | 101 ACM papers (every 10th of 1,001) and their docling-serve 1.36.0 JSON |
| `acm-table` | 193 | `ec6728fdf2d97617b089638a96e77b44be63b3af081d9b089ad2a10fb976c095` | the 96 acm-text papers with tables; truth = the reference cells (443 tables, 30,460 cells) |
| `acm-formula` | 388 | `0da2be487954bb95fbdcd31dab3c9d503ee4a872a83926ed3d291ca5bfa5e813` | 19 papers, 168 display formulas matched to their arXiv LaTeX, the arXiv sources, docling-serve 1.36.0 JSON with formula enrichment |
| `realdata` | 1,810 | `7236c0d14bd6bd262152ee052767ed14830b0876eefb7a1a7a43ea869ad1d8b0` | the RustFS `realdata` bucket (court, doclaynet, dpbench, napierone, napierone-password, ...), object keys as relpaths under `docs/`; no truth or reference yet |
| `vlm` | 410 | `1d61c7b84f682a057988f939e457ec18c2785b763c76c372135f4f415d50aa32` | 50 DP-Bench pages (200 DPI PNG, 63 tables) and their DP-Bench truth; reference/e8a4a2c holds grpc-vlm-convert's Nemotron Parse responses per mode with that eval's scores and harness |



## Scorers

Each takes a candidate folder holding one `<relpath>.json` per input under
`docs/` (canonical JSON, the Docling-dialect document gRParse returns) and
writes `results.json` and `run.json` to `--out`. `run.json` records the suite,
the corpus identity, the candidate and reference paths, the gRParse commit
when `--grparse-commit` gives it (it is not guessed), the eval harness commit
and the host, with the helpers `eval/corpus` uses for its own `run.json`.

```sh
python3 eval/suites/acm_text/run.py    --corpus /mnt/nas-eval/acm-text/v1    --candidate DIR --out DIR
python3 eval/suites/acm_table/run.py   --corpus /mnt/nas-eval/acm-table/v1   --candidate DIR --out DIR
python3 eval/suites/acm_formula/run.py --corpus /mnt/nas-eval/acm-formula/v1 --candidate DIR --out DIR
```

Typography (quotes, dashes and minus, ligatures and other compatibility
characters, soft hyphens, line-break hyphenation, case) is folded by
`typography.py` for comparison only; documents and truth are read as written.

- `acm_text`: `diff_catalog.py` sorts every box, label, text and table shape
  difference per page into categories and QA themes (also runs on a preview
  run folder with `--preview`). `words.py` scores word agreement per page in
  both directions (reference words found in the candidate, candidate words
  found in the reference, as multisets over every text item and table cell),
  leaked words (candidate body text whose box centre lies inside one of its
  own tables) and paragraph word order (paragraphs matched by box at IoU 0.5,
  the share of the word sequence that lines up in order, and how many pairs
  hold the same words in another order).
- `acm_table`: cell F1 against `truth/tables.json`, tables paired per page by
  box at IoU 0.5: content F1 over cell texts and position F1 over
  (row, column, text). `columns.py` flags numeric single-column cells whose
  box is nearer another column's median centre than their own (more than 8
  units); with a cut row it checks only cells past the cut against centres
  from the rows above it. The suite's own reference folder scores F1 1.0 as
  a candidate, which checks the scorer against its truth.
- `acm_formula`: each truth formula is looked up by box (same page, IoU 0.5)
  in the candidate and in the reference, its LaTeX normalised by
  `latex_norm.py` and scored as exact token match and token edit distance.
  The summary gives coverage, exact count and median distance per side and
  the candidate's per-formula wins, losses and ties against the reference.

- `vlm`: drives grpc-vlm-convert's HTTP front end over the pages, one
  page per request, for each Nemotron Parse mode (single, double, triple),
  and scores each response against the DP-Bench truth: TEDS and TEDS-struct
  per table (`vlm/teds.py`, exact tree edit distance, stdlib only), tables
  paired by order or vertical position, and the edit similarity of the page
  text outside tables. `vlm/run.py --score-only` scores saved responses;
  it gives the reference/e8a4a2c scores exactly.

`acm_table/truth.py` and `acm_formula/truth.py` are the builders that wrote
the frozen truth files; they stay here so a later version is built the same
way.

## Running a suite and keeping history

`scripts/eval-suite.sh` is the one entry point: it verifies the frozen
corpus, parses its `docs/` through `scripts/eval-corpus.sh` (services pinned
by digest with `--image SERVICE=REF@sha256:...`), reads
`grparse_ort_ep_fallbacks_total` from gRParse's /metrics, runs the suite's
scorer, records the run and compares it with the baseline.

```sh
scripts/eval-suite.sh --suite acm-text --host krick --flavor cuda --image grparse=pipestreamai/grparse@sha256:...
scripts/eval-suite.sh --suite smoke --host krick --existing parse-stack --flavor cuda
scripts/eval-suite.sh --suite acm-formula --host krick-1 --flavor openvino --target-metric formula_exact_share
python3 eval/suites/history.py baseline --results DIR --suite acm-text --host krick --run RUN_ID --note "first v1 run"
```

The history root (`--results`, or `EVAL_RESULTS_DIR`; default `/mnt/nas-eval-rw/history`, which every
other host reads at `/mnt/nas-eval/history`) holds:

- `runs/<suite>/<host>/<run id>/`: `run.json` (corpus identity, gRParse
  commit, every service image with its digests, flavor, CPU fallbacks,
  harness commit, metrics, clean counts per class), `report.md`,
  `files.tsv` (one row per document: class, status, clean, failed checks,
  then the suite's score columns), `parse/` and `score/`, and
  `compare.md`/`compare.json` once compared
- `baselines.tsv`: suite, host, corpus_sha256, run_id, set_at, note
- `noise.tsv`: suite, host, metric, noise, runs, note

`compare.py` applies the regression rules against the baseline on the same
corpus hash: no file from clean to failing (battery rule), no class with a
lower clean rate, every score within twice its measured noise (0.2 points
for a 0-1 score, exact for a count, until noise is measured), no more
wrong-column table cells than the baseline, and 0 measured CPU fallbacks on a cuda or
openvino run. `--target-metric` adds the rule for judging a change: that
metric must improve beyond its tolerance.

## Scheduled runs

`scripts/eval-scheduled.sh --host H` runs every suite in
`eval/suites/hosts/H.conf` on images pinned at the start
(`scripts/eval-pin-images.sh`), pauses that host's listed systemd units for
the window and starts them again on every exit path, and prints a per-suite
summary. `.github/workflows/eval.yml` calls it through
`scripts/eval-workflow.sh` on three events: Tuesday 07:00 UTC every other
ISO week, a `v*` tag (that release's images), and a manual dispatch with a
tag or a pinned image list. Its jobs run only where the variables
`EVAL_KRICK_RUNS_ON` and `EVAL_KRICK1_RUNS_ON` name a runner, and only on
Forgejo.

## Tests

```sh
python3 eval/suites/tests/run_tests.py        # no framework needed (CI runs this)
cd eval && python3 -m pytest suites/tests     # the same files under pytest
```
