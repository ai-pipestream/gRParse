# AGENTS.md: gRParse

gRParse is the coordinator of the ai-pipestream parser fleet: a diskless C++
gRPC service that turns documents into a page-streamed
`ai.pipestream.document.v1.Document`, parsing PDFs and rasters itself (the CV
path) and scattering every other format to sister services it dials over
gRPC. It owns the fleet-wide `document.proto` and the demo shell that ties the
fleet together. This file is about the *family*: which repositories belong to
it, what gRParse takes from each, and how to lay a workspace out so that the
build, the tests and the compose stack find them.

## Read this first, in order

1. This file
2. `README.md`, sections "Collector scatter-gather" (the routing table and
   the folding rules) and "Development" (build, CTest labels, sanitizers)
3. `collectors/README.md`: the vendored wire contracts and the byte-identical
   rule
4. `docs/COLLECTORS.md`: the collector strategy (gRPC-first, coordination,
   stream joining)
5. The header comment of `compose.stack.yaml`: profiles and what each one
   brings up
6. `eval/README.md` only when touching parse quality (the VLM oracle harness)

## Recurring parity duty

Docling feature catch-up is a fixed pipeline, not a one-off:

1. Sync `docling-core` / `docling-serve` upstream into our gRPC branches and
   extend protos + tests for new REST/Pydantic surface.
2. Port the same observed features into this C++ parser (typed wire fields,
   not string bags).
3. **Always** sweep open Forgejo dependency PRs on this repo and the sister
   collectors under `https://git.rokkon.com/ai-pipestream/` (auth:
   `FORGEJO_PAT`). Merge green, non-major bumps after CI/local gate; hold
   majors / lockfile / ABI / Renovate artifact failures. Do not skip the
   dep sweep because “this run was only about Docling features.”

Workspace rule: `/work/.cursor/rules/docling-parity-duty.mdc`.
Local Monday Forgejo sweep: `~/.local/bin/parity-duty-weekly` (cron `0 9 * * 1`); script at `/work/docling-research/scripts/parity_duty_weekly.sh`.
Cursor Monday Automation (enabled): `4163836e-b285-11f1-a3d8-362438fd9788` — marker at `~/.local/share/docling-parity-duty/automation-verified`.

## The family

All repositories live under the GitHub organisation
`https://github.com/ai-pipestream/` and are mirrored one-to-one on the
Forgejo instance `https://git.rokkon.com/ai-pipestream/`. The GitHub URL is
`https://github.com/ai-pipestream/<repo>.git`; the Forgejo URL is
`https://git.rokkon.com/ai-pipestream/<repo>.git`. Every checkout carries
both remotes (`origin` = Forgejo, `github` = GitHub) and every push goes to
both.

### Collectors gRParse dials

gRParse reaches each through `GRPARSE_<NAME>_TARGET=<host:port>`; unset means
the collector does not exist in that deployment. The "vendored" column is the
file under `collectors/` copied byte-identical from the sister repo.

| Repo | Default branch | Language | Port | Vendored in `collectors/` | Routed by default for |
|---|---|---|---|---|---|
| `grpc-libreoffice` | `main` | C++ (CMake, LibreOfficeKit) | 50053 | `office_service.proto` at the repository root, pinned in `collectors/PINS.tsv` like the rest (gRParse folds its typed events itself) | office formats |
| `grpc-pdf-inspector` | `main` | Rust (Cargo, buf) | 50067 | `pdf_types.proto`, `pdf_service.proto` | PDF routing oracle: classifies, and text PDFs take its fast path |
| `grpc-email` | `main` | Java (Gradle, buf) | 50054 | `email_service.proto` | `.eml`, `.msg`, `message/rfc822` |
| `grpc-xml` | `main` | Rust (Cargo, buf) | 50066 | `xml.proto`, `xml_service.proto` | `.xml`, `.nxml`, `.xbrl`, METS/GBS archives |
| `grpc-epub` | `main` | Rust (Cargo, buf) | 50064 | `epub_types.proto`, `epub_service.proto` | `.epub`; returns a skeleton by contract, gRParse folds the chapters through `grpc-markup` and inlines the images (`src/epub_book.cpp`), so a working epub parse needs both targets |
| `grpc-markup` | `main` | Rust (Cargo, buf) | 50065 | `markup.proto`, `markup_service.proto` | `.md`, `.html`, `.adoc`, `.tex`, `.vtt`, `.boxnote`, `.json` |
| `grpc-ebcdic` | `main` | Rust (Cargo, buf) | 50063 | `ebcdic.proto`, `ebcdic_service.proto` | never by format; explicit `ebcdic_layout` only |
| `grpc-lol-html` | `master` | Rust (Cargo, buf) | 50057 | `lolhtml_types.proto`, `lolhtml_service.proto` | never by format; explicit `lol_html_options` only |
| `grpc-asr` | `main` | C++ (CMake, buf, whisper.cpp) | 50055 | `asr_service.proto` | audio and video (request-level ASR model or preset, with `GRPARSE_ASR_MODEL` as an optional fallback; unsupported selectors fail explicitly) |
| `fastwarc-grpc` | `main` | Docker packaging of the crates.io `fastwarc-grpc` crate (pinned 2.1.0) | 50060 | `warc.proto`, `warc_service.proto` (the pinned crate's protos) | `.warc`, `.warc.gz/.zst/.lz4`, `application/warc`; the shell also keeps a native tab on it. See "fastwarc and the crate" below |
| `grpc-lighton-ocr` | `main` | C++ (CMake, buf, native LightOnOCR-3 engine) | 50074 | `lighton_ocr.proto` | never by format; the VLM pipeline's LightOnOCR model when `GRPARSE_LIGHTON_TARGET` is set, in place of grpc-vlm-convert's preset (`src/collectors/lighton_collector.cpp`; experimental `lighton` compose profile, target exported by hand) |
| `grpc-calamine` | `main` on GitHub (`development` was the working branch; check) | Rust (Cargo, buf) | 50062 | `calamine_types.proto`, `calamine_service.proto` (package `calamine.v1`; vendored from GitHub `main`, which carries the fleet port, the UiInfo block, and the `row_gap` event that `development` lacks) | never routed by itself; a routed workbook plan (never CSV) fans a calamine leg out beside libreoffice when configured, folded client-side from one bidi `ParseWorkbook` stream, falling back to the OpenWorkbook/StreamWorksheetRange/CloseWorkbook handle lifecycle (with a warning) only when the server answers UNIMPLEMENTED (`src/collectors/calamine_collector.cpp`). Meant to be hosted by an external project, so nothing in that repo may mention gRParse or the shell |

Two collectors are compiled in and have no repo: the CV path
(`COLLECTOR_GRPARSE_CV`) and the wiki storage XHTML handler
(`COLLECTOR_CONFLUENCE`).

### Shell peers gRParse does not dial

They run in the stack and get a tab in the demo shell
(`examples/web-demo`), which dials them directly. gRParse never calls them
as collectors; grpc-enrich is the exception below, dialed after the merge
only when `GRPARSE_ENRICH_TARGET` names it.
The merge ranks `calamine` claims below gRParse's own
(`document_claim_rank` in `src/document_merge.cpp`), which is what makes its
fan-out leg safe to add. grpc-calamine keeps its shell tab (the opt-in
`calamine` compose profile); what changed is that gRParse also dials it as a
collector now. gRParse does not use grPOIc: word processing and
presentation formats have libreoffice as their only collector, and its
failure fails the parse.

| Repo | Default branch | Language | Port | Shell env | Role |
|---|---|---|---|---|---|
| `grpc-enrich` | `main` | Java (Gradle, buf) | 50056 gRPC, 50068 HTTP | `ENRICH_TARGET` | `Document` in, stream of `ItemAnnotation` out; needs `ENRICH_VLM_URL`. The one peer gRParse also dials, opt-in: `GRPARSE_ENRICH_TARGET` turns on the chart derender leg (raster charts' tables from the VLM, after the merge), contract vendored as `collectors/enrich_service.proto` |
| `grpc-vlm-convert` | `main` | C++ (CMake, buf) | 50058 gRPC, 50059 HTTP (loopback inside the container) | `VLM_CONVERT_TARGET` | calls an external VLM server; also hosts the open VLM serving stack under `serving/` used by `eval/` |

### Adjacent, not family

- `chatnoir-resiliparse` (upstream, branch `develop`) and the
  `ai-pipestream/chatnoir-resiliparse` fork (branch `develop`): home of the
  `fastwarc` parser and, since upstream PR #58, of the `fastwarc-grpc`
  server crate the stack's image installs. Not run by the stack directly.
- `grpc-confluence`: a Confluence connector (Cloud sync, MCP runtime), not a
  parser. Not part of the family yet; no port, no tab, no collector.
- The `calamine` library fork and `distributed-search`: libraries and
  experiments, not services gRParse depends on.

### The PDF backend fleet and its contract

`grpc-pdfium`, `grpc-qparse`, and `grpc-poppler` are interchangeable PDF
backend services speaking `PdfBackendService`
(`ai.protomolt.parse.pdf.v1`); `GRPARSE_PDF_BACKEND` selects one (or a
comma list for consensus mode). They are gRParse's only way to read a PDF:
gRParse links no PDF engine, so the GPL poppler stays inside grpc-poppler's
container and gRParse stays Apache-2.0. With the variable unset a PDF on the
CV path fails `FAILED_PRECONDITION`, like an unconfigured collector; rasters
decode in process. The compose stacks start grpc-pdfium by default
(`pdfium:50069`); grpc-qparse rides in the `pdf-backends` profile and
grpc-poppler in its own `poppler` profile.
The contract's working copies live here in `backends/`; the standalone
`parser-protos` repo publishes the same bytes for the backend services to
pin (`PDF_PROTOS_COMMIT` in their CMake). A contract change lands in both
with identical bytes. Additive only, forever. This has nothing to do with
`/work/main/pipestream-ai` or the `pipestream-protos` repo; never put the
contract there or pull their protos in (it briefly lived there and was
reverted on 2026-09-04).

### fastwarc and the crate

The WARC server is the `fastwarc-grpc` crate published to crates.io from
chatnoir-resiliparse (1.1.0 since 2026-10-26, 2.0.1 since 2026-11-07, 2.1.0
since 2026-11-27). 2.1.0 added `AUTO_DECODE_NONE` and made HTTP transfer
decoding the default when `decode_http_payload` is unset. The
`fastwarc-grpc` repo here holds no server code: its Dockerfile installs the
crate at a pinned version
(`ARG FASTWARC_GRPC_VERSION`, also set in `compose.stack.yaml`), and its
`proto/` is that release's contract, checked by `scripts/check-proto-pin.sh`.
`collectors/warc*.proto` and the shell's `peer-protos/fastwarc-grpc` copy are
the same bytes, and `tests/warc_stub_wire_test.cpp` pins the field numbers.
A crate bump moves all of them together: Dockerfile pin, compose pin, the
three proto copies, and the wire test. The crate has no ARC (pre-WARC
`.arc`) reader, so `.arc` is not routed to it.

## Setting up the workspace

### 1. Lay the repos out as flat siblings

`compose.stack.yaml` builds every sister from `../<repo>` (for example
`build: ../grpc-libreoffice`), and the worktree workflow below puts feature
checkouts in `../worktrees/`. So the family must be checked out side by side
under one directory, with gRParse one of the siblings (running the stack
from published images needs none of them: the shell carries every peer
contract in its image, see step 3):

```
<workspace>/
  gRParse/                 this repo
  grpc-libreoffice/
  grpc-pdf-inspector/
  grpc-email/  grpc-xml/  grpc-epub/  grpc-markup/  grpc-ebcdic/
  grpc-lol-html/  grpc-asr/  fastwarc-grpc/
  grpc-calamine/  grpc-enrich/  grpc-vlm-convert/
  grpc-pdfium/             the core stack's PDF backend
  grpc-qparse/             consensus PDF backend (--full)
  grpc-poppler/            differential PDF backend (--full)
  parser-protos/           shared PDF backend contract (--full)
  worktrees/               feature worktrees, one per repo-feature
```

The directory above is a plain directory, not a git repository. There is no
top-level build; build and test inside each repo with its own toolchain.

`compose/clone-siblings.sh` bootstraps or updates the entire workspace on any
machine, either from an existing `gRParse` checkout or directly over `curl`
on an empty host:

```bash
# On a brand-new machine (clones gRParse + all 17 sibling repos into ./grpc-services):
curl -fsSL https://raw.githubusercontent.com/ai-pipestream/gRParse/main/compose/clone-siblings.sh \
  | sh -s -- --full --pull --dual-remotes /work/main/grpc-services

# Or from an existing gRParse checkout:
./compose/clone-siblings.sh --full --pull --dual-remotes
```

Flags:
- *(no flags)*: clones the 14 compose-mounted sibling repos (`compose.stack.yaml`).
- `--full`: also clones `grpc-qparse`, `grpc-poppler`, and `parser-protos` (all 17 siblings + `gRParse` = 18 repos), plus creates `<workspace>/worktrees/`.
- `--pull`: fetches `origin` and fast-forwards every already-cloned repo that is clean and on its default branch (`main`, or `master` for `grpc-lol-html`), skipping dirty checkouts or feature branches.
- `--dual-remotes`: sets `origin` = `https://git.rokkon.com/ai-pipestream/<repo>.git` (Forgejo primary) and `github` = `https://github.com/ai-pipestream/<repo>.git` (GitHub mirror) on every repo. Without Forgejo access, pass `GIT_BASE=https://github.com/ai-pipestream` and omit `--dual-remotes`.

#### Ready-to-paste agent prompt for a new machine

When starting an AI coding agent on a fresh machine that needs the full
`grpc-services` workspace and `gRParse` stack set up from scratch, give it
this prompt:

```text
Bootstrap the ai-pipestream gRParse workspace in /work/main/grpc-services (or my current workspace directory):
1. Run the standalone bootstrap script from ai-pipestream/gRParse to clone gRParse and all 17 sibling repositories side by side, configure dual remotes (origin = git.rokkon.com/ai-pipestream, github = github.com/ai-pipestream, falling back to GitHub if Forgejo is unreachable), and create the worktrees/ directory:
   curl -fsSL https://raw.githubusercontent.com/ai-pipestream/gRParse/main/compose/clone-siblings.sh | sh -s -- --full --pull --dual-remotes /work/main/grpc-services
2. Read /work/main/grpc-services/gRParse/AGENTS.md in full and follow its rules.
3. Verify that all 18 repositories are on their default branch (main everywhere except grpc-lol-html on master) and that all vendored copies of document.proto and examples/web-demo/peer-protos agree (`./examples/web-demo/sync-peer-protos.sh --check`).
4. Fetch the gRParse ONNX models (`./scripts/fetch-models.sh`) and pull or build the stack images (`docker compose -f compose.stack.yaml --profile parsers --profile heavy --profile calamine --profile pdf-backends --profile poppler pull`).
```

### 2. Check the branch before basing work

Default branches are `main` except `grpc-lol-html` (`master`) and the
chatnoir repos (`develop`); `grpc-calamine` moved its GitHub `HEAD` to `main`
but has carried long-lived branches. A checkout may be sitting on a feature
branch: run `git -C <repo> branch --show-current` first, never assume.

### 3. Verify the wire contracts agree

`document.proto` in this repo is the fleet's source of truth. Every collector
and shell peer that speaks the Document plane vendors a byte-identical copy at
`proto/ai/pipestream/document/v1/document.proto`. Check the family before
touching any proto and after every schema change:

```bash
cd gRParse
md5sum document.proto ../grpc-*/proto/ai/pipestream/document/v1/document.proto \
  | awk '{print $1}' | sort -u | wc -l          # must print 1
```

A schema change is a fleet sweep: edit `document.proto` here, re-copy it into
every vendoring repo (the eight collectors whose contracts import it, so all
but grpc-lol-html and fastwarc-grpc, plus grpc-enrich and grpc-vlm-convert),
run each repo's own gate (`buf format`/`buf lint` are CI gates in the Rust
repos), commit and push each one to both remotes. The same rule runs the
other way for `collectors/`: each collector owns its service contract, the
copy here is never edited, and a copy that drifts is worse than none because
the tests dial fakes built from the same stubs.

The demo shell vendors a second set of copies: `examples/web-demo/peer-protos/
<repo>/<include-root>/` holds each peer's whole proto include tree, byte-
identical, listed by `examples/web-demo/peers.js` (the registry the shell dials
with) and written by `examples/web-demo/sync-peer-protos.sh`. Any peer
contract change, and the last leg of a `document.proto` sweep, ends with that
script, a commit of `peer-protos/`, and a shell image rebuild;
`sync-peer-protos.sh --check` exits 1 naming every drifted path, and the
script notes any sibling whose `document.proto` copy differs from this one
(the sibling's fix). The image build runs `node server.js --check-protos`, so
a contract that fails to load fails the build rather than the tab.

### 4. Build and test gRParse

The container is the supported build environment (Ubuntu with CUDA, ONNX
Runtime GPU, gRPC; see README "Development"). Three images exist:
`Dockerfile` (CUDA, tag `latest`), `Dockerfile.cpu` (multi-arch,
`latest-cpu`), `Dockerfile.openvino` (Intel GPUs, `latest-openvino`).
The CUDA image runs every image model on native TensorRT (`src/tensorrt/`,
README "NVIDIA GPUs (TensorRT)"); ONNX Runtime is the last resort on this
project, never a fallback behind a native runtime. It has no GPU test in
CI: `scripts/test/gpu-placement-cuda-test.sh <image> <models-dir>` on krick
(RTX 4080, `--gpus all`) is its receipt, and a first start without
`GRPARSE_TENSORRT_CACHE_DIR` builds the engines for several minutes before
it listens.

```bash
GRPARSE_REVISION=$(scripts/revision.sh) docker compose build   # CUDA image + tests, commit labelled
scripts/build-image.sh cpu                             # one flavor, labelled, tag grparse-local-cpu
ctest --test-dir /build --output-on-failure -L grparse # inside the build; the label scopes it
scripts/smoke-test.sh pipestreamai/grparse:latest      # boot-proof a built image
```

Optional test tiers that skip silently without their prerequisite: the
layout golden (needs the model file), the VLM oracle eval (test `vlm-oracle-eval`, label `eval`,
needs `VLM_ENDPOINT`), the structural scorecard (test `structural-scorecard`, label
`eval`, needs a running gRParse at `GRPARSE_TARGET`; see `eval/README.md`), the
vlm-convert golden. A green run proves nothing about a tier that skipped; read
the skip counts. The scorecard is the gate for any change to parsing output:
run it twice after a deploy (the first run carries warm-up latency), read the
Changes section, and re-record a legitimate move in the same change with
`--record --repeat 2 --only <docs> --reason "<commit>: why"`. It scores
against hand-derived truth files (`eval/scorecard/truth/`) whose floors only
ratchet up, gates latency (`EVAL_LATENCY=off` on CPU instances) and
stability (`--repeat 2`), and `EVAL_REQUIRE=1` makes a skip a failure for
release runs. Two more gates sit next to it. The anti-drift battery (ctests
`assembly-determinism-test`, `geometry-order-determinism-test`,
`repair-idempotence-test`, `data-contract-map-test`,
`data-contract-origin-test`, plus the `test_corpus_integrity`,
`test_truth_integrity` and `test_fixture_generators` modules under
`eval/scorecard/tests/`) pins what the passes must keep producing offline:
the same canonical JSON across runs and input permutations, fixed points for
repair, the chart and sheet shapes, the mimetype precedence, no
colon-keyed custom field from the office fold (an unplaceable cell is a
typed `TableData.unplaced_cells` entry, not `cell:?`), a sha256 manifest
of the fixtures (`eval/scorecard/fixtures/write_manifest.py` updates it on
purpose), truth files that validate and floors never above their baseline.
The S3 corpus eval (`eval/s3/run.py`, `eval/s3/README.md`) is the third
gate: it runs every object of a chosen S3-compatible bucket through the
unary parse and a battery of named shape checks on the merged Document,
grouped by (parser type x file type), and exits 1 on any failure and 77
when the bucket or gRParse is unreachable. Configuration is environment
only (`EVAL_S3_ENDPOINT`, `EVAL_S3_BUCKET`, the credential pair,
`GRPARSE_TARGET`); the corpus stays in the bucket and is read into memory.
Seed a private RustFS (`compose.stack.s3.yaml`, profile `s3`, credentials
from the environment) with `eval/s3/seed_from_workspace.py` from the
family's own fixtures, run it twice after a deploy (the second run is the
verdict), and triage every finding to a test in `tests/` and a fix, a
collector's repo, or a corrected check; `uv run python
eval/s3/tests/run_tests.py` covers the tool itself.
The Playwright suite (`e2e/`, section 5) drives the shell and every service
UI in the compose stack; it runs with one worker until the shell proxy bug
in `e2e/specs/proxy.spec.ts` is fixed.

The build tree lives in a BuildKit cache mount keyed by toolchain. Two builders
on one host that share it (a developer build and a local CI run of the same
Dockerfile) used to leave each other's objects newer than the sources, and
ninja then skipped a recompile while the in-build ctest passed on the old
binary. Since 2026-09-01 every Dockerfile runs `scripts/stamp-sources.sh`
before cmake: it keeps a sha256 manifest of the first-party sources, headers,
tests, patches and CMake files in the build tree and touches any file whose
content changed since the previous build, so ninja recompiles it whatever the
mtimes say (`stamp: N file(s) newer than their objects` in the log; 0 on an
unchanged tree). Still give a second builder its own tree with
`--build-arg GRPARSE_BUILD_CACHE_SCOPE=-<feature>` so parallel lanes do not
serialise on the shared lock, and still read `grep 'Building CXX'` for the
file you changed: the stamp covers content, not a CMake list that forgot the
file. The ccache mount (`grparse-ccache-<flavor>-<arch>`) is deliberately
not scoped: ccache keys objects on content, flags and compiler, so a fresh
scope reuses its hits safely, and `ccache --show-stats` in the build log says
how many it found. Build with an absolute context path (`docker build ... -f
/work/main/grpc-services/gRParse/Dockerfile /work/main/grpc-services/gRParse`);
a shell whose cwd drifted into a worktree once built the wrong tree.

### 5. Run the stack

```bash
cd gRParse
docker compose -f compose.stack.yaml up --build                             # core: grparse, pdfium, libreoffice, lol-html, pdf-inspector, shell
docker compose -f compose.stack.yaml --profile parsers --profile heavy up   # + every collector and the shell peers
# overlays, stackable:
#   -f compose.stack.expose-grpc.yaml   publish gRParse gRPC on the host (50051)
#   -f compose.stack.cpu.yaml           CPU image
#   -f compose.stack.openvino.yaml      Intel GPU image (OpenVINO, /dev/dri)
#   -f compose.stack.jetson.yaml        8 GB Jetson Orin Nano (docs/JETSON.md)
```

Only the nginx proxy publishes a port (8080); services reach each other by
compose service name. The shell bakes the protos into its image, gRParse's
four and every peer's include tree from `examples/web-demo/peer-protos`
(no bind mounts): after any schema or peer contract change, run
`examples/web-demo/sync-peer-protos.sh`, commit, then `build shell` and
`up -d shell`; a restart is not enough.

The stack has a browser-level gate: `scripts/stack-e2e.sh` brings it up and
runs the Playwright suite in `e2e/` through the `e2e` profile
(`compose.stack.e2e.yaml`, `E2E_BASE_URL=http://proxy:8080`), exiting with
the suite's code; against a stack that is already up, `cd e2e && npm ci &&
E2E_BASE_URL=http://127.0.0.1:<proxy port> npx playwright test`. Fixtures
come only from `tests/golden/corpus`.

A second host runs the same stack from the same files. The Intel host
krick-1 (Arc GPU, no NVIDIA runtime) runs it from `~/parse-stack/`
(`compose.stack.yaml`, `compose.stack.openvino.yaml`,
`compose.stack.expose-grpc.yaml`, `compose.stack.standalone.yaml`,
`compose/nginx.conf`, `.env` with the two VLM URLs, `models` linked to
`~/grparse-models`, filled by `scripts/fetch-models.sh` or by the
`pipestreamai/grparse-models` image through `compose.stack.models.yaml`
instead of rsync (both check the files with `models/MANIFEST`), and
`protos/grpc-asr/models` with the whisper weights, see the standalone
overlay's header; the peers' proto trees are baked into the shell image and
need no host copy. Without the overlay dockerd creates an empty root-owned
stub for the `../grpc-asr/models` bind source). Images travel by `docker save
<images> | zstd | ssh krick-1 'zstd -d | docker load'`, not by a registry
push from a workstation; the
gRParse image is `pipestreamai/grparse:latest-openvino` from
`Dockerfile.openvino`, built in a fresh cache scope like any acceptance
build (the OpenVINO cache mount trips the same stale-object trap as the
CUDA one). Score it with `GRPARSE_TARGET=krick-1.taild24b1c.ts.net:50051
EVAL_LATENCY=off` (latency budgets are the CUDA stack's) and run the e2e
suite with `E2E_BASE_URL=http://krick-1.taild24b1c.ts.net:8080`. The
OpenVINO kernel cache must live on a real disk (the overlay's named
volume): the GPU plugin compiles per input size, and a full tmpfs ends in
an OpenCL abort (exit 139).

### 6. Work in worktrees

Non-trivial work happens in a worktree, never in the sibling checkout:

```bash
git -C gRParse fetch origin
git -C gRParse worktree add ../worktrees/gRParse-<feature> -b <feature> origin/main
```

A branch that will go into `develop` starts from `origin/develop`.

Commit inside the worktree; merge and push from the main checkout. Remove the
worktree and the local branch when the feature lands. A private instance of a
worktree's image runs against the stack's collectors without touching the
stack: `docker run --network parse-stack_default -e GRPARSE_ORT_EP=cpu` with
the `GRPARSE_*_TARGET` values from `compose.stack.yaml` and the models
directory mounted, then `run.py --target localhost:<port>`.

## Reviews and merges

- **A pull request that stands on its own goes straight to main**, once it
  passes the gate below. It needs no new run when the last one at its head is
  recent and main has hardly changed since.
- **Changes that need testing together go into `develop`.** `develop` starts
  from main, and one pull request takes it to main for everything in it. A
  draft gets a compile check at most. Make it ready when the work is done; a
  ready one with a green compile check is merged into `develop`. `docs/CI.md`
  lists what runs when, with two exceptions for drafts.
- **For `develop` the long checks and the reviews are for the merged version.**
  Every image with its tests (the arm64 CPU one only after the merge) and the
  sanitizer battery run for the pull request from `develop` to main, and its
  reviews are posted there: two passes, three when the change is a complex one.
  That pull request stays a draft while others still come in, so all of it runs
  once. A branch cut from `develop` at the reviewed commit runs the same and
  lets `develop` go on meanwhile: open its pull request to main as a draft, add
  the `ci:full` label, then make it ready. A label added later starts nothing.
  A batch that changes nothing the images are built from and nothing the
  sanitizer battery runs needs no label.
- **Every pull request shows its receipts:** the tests its author wrote for the
  change, and the run where they passed.
- **The gate to main:** each review has a `PASS` at the head it is merged at,
  from at least two reviewers who did not write it, no `BLOCK` is unresolved,
  every other finding is fixed or answered, and the checks are green: every one
  that `docs/CI.md` lists for this kind of pull request has run and passed. A
  `PASS` says that the reviewer checked the author's tests: they call the
  function that changed, reach its edge cases, and fail without the change
  where it changes what the code does. No script checks this gate in this
  repository yet.
- A `BLOCK` means a problem in the code, and the reviewer names it: the file
  and the behaviour that is wrong. CI that has not finished, a reviewer
  standing aside or recusing, and a conflict are not a `BLOCK`. A new commit
  alone does not resolve one. Its reviewer withdraws it with a later `PASS`,
  or a reviewer of the new head says in the `PASS` that the finding is fixed.
- **One pull request that breaks `develop` does not hold the others.** Revert
  its merge there (`git revert -m 1 <merge>`). It comes back as a new pull
  request whose branch first reverts that revert: git takes its old commits
  for merged.
- **Merge main back into `develop`** after anything that reached main another
  way: a pull request of its own, the version bump of `docs/RELEASING.md`, a
  dependency bump, the merge of `develop` itself. At the latest this is done
  before the reviews of the merged version start.
- Whoever merges a pull request into `develop` closes the issues it settles;
  GitHub does so by itself only for main. What a review finds is fixed in the
  pull request or in `develop`, not put off to a new issue.
- A reviewer may fix a draft, and comments on it first, so that two do not
  work on the same thing.
- `[ci skip]` is for a pull request that changes documents only. Leave it out
  of the message of the merge commit: GitHub looks at the last commit of a
  branch, and would skip every check of the pull request from `develop` to
  main.
- Dependency bumps keep the rule at the top of this file, here and in the
  sister repositories. This section comes before any other line in this
  repository that says to push or merge to `main`, or that sends pull
  requests to another branch.

## Rules that hold across the family

- **Diskless while parsing.** Document bytes never touch a filesystem in a
  service: uploads stay in memory, page renders are in-memory buffers, and a
  service that needs a path (LibreOfficeKit) uses a RAM-backed tmpfs and
  refuses to start without one. The only sanctioned sink is S3, and only when
  a request explicitly configures an `S3Target`; credentials come from the
  request, are never logged and never appear in errors. Model files and
  compiled kernel caches (`GRPARSE_MODELS_DIR`, `GRPARSE_OPENVINO_CACHE_DIR`)
  are not document data.
- **Push to both remotes** after every commit: `git push origin` and
  `git push github`. GitHub prints "Bypassed rule violations" for direct
  pushes; that is expected. Release tags (`v<version>`) go to both as
  well; the version is the `project()` line in `CMakeLists.txt` and
  nothing else (`docs/RELEASING.md`).
- **Docs-only commits carry `[ci skip]`** in the message. GitHub Actions
  honors the skip keywords natively on push triggers, so a README or
  `docs/` change does not need the 45-minute publish legs. Manual
  `workflow_dispatch` still runs regardless. The skip marker is read from
  the HEAD commit of the pushed ref, so a mixed push whose newest commit
  says `[ci skip]` silences CI for the code commits beneath it: land docs
  in their own push, or put the code commit on top.
- **Commit messages carry no em dashes** (a commit-msg hook rejects them) and
  no tool or model attribution.
- **Exit codes are the verdict.** Never pipe a build or test through a grep
  filter to judge it; a stale binary makes `ctest` say "passed" on a failed
  build.
- **Typed claims, never keyed strings.** Conflicting collector data lives in
  `Document.claims` plus `field_sources`; there are no `poi:title`-style keys.
- **Copy from a sibling, do not invent.** New collectors copy the process of
  an existing one (diskless, health RPC, `UiInfo` block with the same shape,
  buf-managed protos, own default port from the workspace table) and own
  their contract; gRParse vendors it.
- **Images are `pipestreamai/<service>:latest`** on Docker Hub, built by each
  repo's own CI; multi-arch legs share buildx cache mounts by id, so key the
  ids on the target architecture.
