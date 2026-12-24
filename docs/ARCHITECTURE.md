# gRParse architecture

**Status:** product freeze + epic map (tracked as GitHub issues on this repo)  
**Updated:** 2026-07-21

## Thesis

**C++/gRPC owns streaming parse, pixels, boxes, and every ONNX model.**  
**Java owns language intelligence, pipelines, and policy.**  
**Collector services own the other formats** (office, email, XML, EPUB, markup; see [COLLECTORS.md](COLLECTORS.md)).  
**Web UI owns highlights and heatmaps from offsets + geometry.**  
**Wire shape:** JSON-compatible document contract (pages, texts, tables, pictures, body refs, provenance bboxes).

```text
ONNX + pixels + bboxes + stream parse  →  C++ gRParse (ORT EP pools: NVIDIA CUDA and/or Intel)
language / policy / pipelines          →  Java
office / email / XML / EPUB / markup   →  collector services (gRPC)
highlights / heatmaps                  →  Web UI (consumes offsets + boxes)
JSON document shape                    →  shared contract (MIT-shaped schema)
```

The repair pass (`src/document_repair.cpp`) sits after the additive merge and
before every renderer: it is the first point at which the whole `Document`
exists, so it is where facts that no single page or collector can see get
acted on. It demotes running headers, footers and page numbers from the body
tree to furniture, rejoins words a line break hyphenated, and merges a
paragraph a page or column break split into its predecessor with references
renumbered through the same `rewrite_references` the merge uses. It changes
labels, tree membership and text only; it never invents items, touches
geometry, or reads anything but the `Document`, which keeps it identical for
the CV path and every collector. `GRPARSE_REPAIR=off` removes it entirely.

The opt-in structural repairs (`src/structure_repair.cpp`, docling-core
#810) run at the end of the same pass when a request's `structure_repairs`
asks for them, even with `GRPARSE_REPAIR=off`: furniture tree to body,
orphaned captions back under their item, list children wrapped, empty
groups removed. The structural rules (`include/grparse/structure_rules.h`,
implemented beside `integrity_check`, whose parent-link walk they reuse)
then check the final `Document` when `structure_validation` asks; the
request plumbing for both is `src/structure_validation.{h,cpp}`.

## Boundary tests

| Question | Layer |
|---|---|
| Needs page/table/picture **pixels**? | C++ |
| Needs **ONNX Runtime**? | C++ |
| Needs **bbox provenance** updated? | C++ emits; Java consumes |
| Needs **span layers** on assembled text? | Java |
| Can run with **no image**, only string? | Java |

No dual ORT stacks. No torch runtime in this service. No document CV nets in the JVM.

## Inference hardware (ONNX Runtime execution providers)

The target architecture is **ORT-first**, not CUDA-only. Sessions will bind to
the configured **Execution Provider** at process start.

Native runtimes come first and ONNX Runtime is the last resort: the CUDA image
(`Dockerfile`) runs every image model on native TensorRT, with no ONNX
Runtime session behind it (README "NVIDIA GPUs (TensorRT)"), and ONNX
Runtime remains the CPU image's runtime. The Intel image
(`Dockerfile.openvino`) runs every image model on its own Level Zero graph
runtime on a GPU device (`src/levelzero/`, README "Intel GPUs"), and carries
ONNX Runtime with the OpenVINO execution provider for the `NPU` and `CPU`
devices. `GRPARSE_ORT_EP` selects the
provider at startup from what the linked runtime actually offers, and the
server fails loudly when the requested provider is absent or cannot
initialize.  An OpenVINO session build (NPU and CPU devices) retries with
bounded backoff and then fails loudly; no image model degrades to CPU on any
device, and table structure refuses to start on the NPU and CPU devices
(README "Intel GPUs").

| Target | Typical EP | Notes |
|---|---|---|
| NVIDIA GeForce (e.g. 4080 SUPER) | native TensorRT (`Dockerfile`), no ONNX Runtime session | Default image (`latest`) |
| **Intel Arc B70** (and other Intel GPUs) | gRParse's Level Zero graph runtime (`Dockerfile.openvino`, `GPU` device), no ONNX Runtime session; ONNX Runtime's OpenVINO provider on the `NPU` and `CPU` devices | First-class target alongside NVIDIA |
| CPU | `CPUExecutionProvider` (`Dockerfile.cpu`), chosen explicitly with `GRPARSE_ORT_EP=cpu` | Never a fallback for a GPU that failed; still pooled warm sessions |
| Windows-only experiments | DirectML | Not required for Linux product path |

**Rules**

1. One process may ship **multiple EP builds or runtime-selected EP**, but Java still never loads document CV nets.
2. Worker pool sizing (`GRPARSE_PAGE_WORKERS`, per-model leases) is bound by **device memory of the active EP**, not a hardcoded NVIDIA assumption.
3. Model export stays ONNX opset-compatible with **both** CUDA and OpenVINO where practical; document any EP-specific ops in model tasks.
4. CI/smoke: at least one NVIDIA CUDA path and one **Intel OpenVINO (B70 or CPU skylake-avx512 class)** path as they become available.
5. Fail loud if the configured EP cannot init (same spirit as today’s CUDA fail-fast).

**Pool sizing (measured, RapidOCR PP-OCRv3 at 200 DPI)**

`GRPARSE_PAGE_WORKERS` sets both the inference worker count and the warm OCR
session count; each session is a det/cls/rec model triple resident on the
device. Reference numbers for one 12-page image-only PDF, 28 lines/page,
default 2 workers, end to end over gRPC including upload and render:

| Device | Wall time | Notes |
|---|---|---|
| NVIDIA RTX 4080 SUPER (CUDA) | 4.2 s | 2 GiB arena cap per session (hook default) |
| Intel Arc B-series / Battlemage G31 (OpenVINO GPU) | 6.0 s | first inference pays a one-time GPU kernel JIT (~10 s); steady state shown |

Scaling rule: raise `GRPARSE_PAGE_WORKERS` until the metrics line shows
inference busy% saturating or `ocr_pool wait_ms` climbing (workers starved for
sessions), and stop before device memory does — each added worker adds one
full session triple on the device. The same rule applies to both vendors; only
the memory budget differs.

**ONNX opset portability**

The PP-OCRv3 model set runs unmodified on both shipped runtimes (CUDA EP on
ONNX Runtime 1.30.0; OpenVINO EP 2025.4.1 on ONNX Runtime 1.24.1). Future
models (layout, tables, figures) must stay within opsets both EPs support and
avoid EP-specific custom ops. Note ONNX Runtime silently places nodes the
OpenVINO EP cannot handle onto CPU — after adding a model, check the metrics
line for an unexplained inference busy% drop on Intel rather than assuming
full-device execution.

Env knobs:

- `GRPARSE_ORT_EP=cuda|openvino|cpu` — `cuda` is the default and fails
  loud (native TensorRT in the CUDA image); `openvino` targets Intel devices
  through the OpenVINO build; `cpu` is an explicit choice, never a silent
  fallback. `auto` fails startup by name (#409): it started on the CPU when
  a GPU failed to initialize.
- `GRPARSE_TENSORRT_CACHE_DIR=<dir>` — where built TensorRT engines are kept
  between starts; unset (the default) builds them at every start. Requesting a provider the linked
  ONNX Runtime does not offer fails with the list that is available.
- `GRPARSE_TENSORRT_RUNS=<1..64>` — TensorRT runs at once per card, sharing
  one activation arena across every engine (default `GRPARSE_PAGE_WORKERS`,
  else 2; src/tensorrt/run_leases.h).
- `GRPARSE_TENSORRT_MEMORY_WAIT_SECONDS=<0..86400>` — how long a TensorRT
  run waits for device memory held by other processes before the request
  fails with RESOURCE_EXHAUSTED (default 300).
- `GRPARSE_LEVEL_ZERO_MEMORY_WAIT_SECONDS=<0..86400>` — the same wait for
  the models that run on an Intel GPU through Level Zero (default 300;
  src/levelzero/memory_wait.h).
- `GRPARSE_PAGE_MEMORY_MIB`, `GRPARSE_STARTUP_MEMORY_MIB=<0..1048576>` —
  host memory that must be free before a page or the model load starts
  (default 0, off; the arm64 CUDA image sets 768 and 1536).
  `GRPARSE_MEMORY_WAIT_SECONDS=<0..86400>` is how long they wait for it
  before failing (default 300; include/grparse/host_memory_gate.h).
  While less than `GRPARSE_PAGE_MEMORY_MIB` is free, the server also hands
  back heap memory it no longer uses, for the other processes on the host:
  every five seconds, and at once when an eighth less is free than after the
  last time.
- `GRPARSE_PDF_PAGE_BYTES_PER_PIXEL`, `GRPARSE_IMAGE_PAGE_BYTES_PER_PIXEL=<0..4096>`
  — a page larger than `GRPARSE_PAGE_MEMORY_MIB` covers asks for its pixels
  times this instead (default 44 and 16; 0 ignores the size). On an Orin Nano
  a PDF page with text and a picture took up to 36 bytes per pixel, with the
  PDF service's share, and an image up to 15. A page that needs more than the
  host has in all fails at once. Raise the PDF figure with
  `GRPARSE_OCR_IMAGE_DPI`. All of this is off while
  `GRPARSE_PAGE_MEMORY_MIB` is 0.
- `GRPARSE_OFFICE_PAGE_WINDOW=<1..64>` — page renders of one office document
  held as pixels at once while figures are looked for on them (default 8).
  Each such window waits for `GRPARSE_PAGE_MEMORY_MIB` as a page does.
- `GRPARSE_OPENVINO_DEVICE=GPU|GPU.<n>|NPU|NPU.<n>|CPU` — one OpenVINO
  device; `AUTO:`/`HETERO:`/`MULTI:`/`BATCH:` lists are refused because they
  let OpenVINO move work to CPU on its own. Placement is strict: a model the
  selected provider refuses fails startup; only an in-code pin
  (`make_pinned_cpu_session`, with a reason) runs on CPU under a GPU EP.
- existing `GRPARSE_PAGE_WORKERS`, `GRPARSE_MODELS_DIR`


## Performance doctrine (anti-seesaw)

Do **not** serialize the machine: parse page → wait GPU → idle CPU → next stage → idle GPU.

| Principle | Mechanism |
|---|---|
| **Page pipeline** | Device ORT on page *N* while CPU parses/renders/assembles *N+1*; Java may decorate *N-1* |
| **Warm singleton sessions** | OCR, layout, table, figure ORT nets loaded once per EP; leased from pools |
| **No per-document CPU serialization** | A PDF's pages are fetched from the PDF backend service per page (text cells and raster by content hash), so render and digital extraction of different pages of the *same* file overlap; a single large PDF must still saturate the render workers |
| **Bound by device memory / RAM** | `GRPARSE_PAGE_WORKERS` (+ per-model pool sizes); respect CUDA VRAM **or** Intel Arc memory — never unbounded fan-out |
| **Diskless hot path** | Request bytes → memory → response; office LO spill only on tmpfs if needed |
| **Selective OCR** | Digital PDF text wins; OCR only image-only / low-text pages |
| **Early stream emit** | Completed pages are emitted in document order; each arena is dropped after its asynchronous write completes |
| **Overlap Java** | Gateway annotates streamed pages while C++ still chews later pages |

```mermaid
graph LR
  subgraph cpp [gRParse C++ process]
    In[Ingress bytes] --> R[Router digital vs raster]
    R --> D[Digital parse CPU]
    R --> V[Render CPU]
    V --> O[OCR ORT device pool]
    D --> L[Layout ORT device pool]
    O --> L
    L --> T[Table ORT optional]
    L --> P[Figure ORT optional]
    T --> A[Assemble + order]
    P --> A
    D --> A
    O --> A
    A --> S[Stream PageEvent]
  end
  subgraph jvm [Java]
    S --> G[Geometry bridge]
    G --> N[OpenNLP layers]
    N --> U[UI overlays]
  end
```

Stages use separate globally bounded document, render, inference, and assembly
queues. CPU and GPU workers pull from their stage queue when free. Inference
workers release the raster and enqueue an OCR result; they never wait on a
client write. Each completed stream write returns one page credit to the
scheduler. A slow reader therefore stops only its own document at the bounded
page window instead of accumulating results or occupying an inference worker.

## Coordinate space (normative)

Every provenance box the service emits — digital PDF text and OCR alike — lives
in one shared space:

- **Origin top-left, y grows downward,** integer pixel units.
- **Scale is the 200 DPI render raster:** PDF user-space points (72 DPI) are
  multiplied by 200/72 and rounded to the nearest integer, so digital text
  boxes land on the same pixels OCR measures on the rendered page.
- **Page size is post-rotation.** A page's intrinsic `/Rotate` is applied
  before anything is reported: the advertised width/height, the raster, and
  every box already agree on the rotated orientation.
- Each `PageItem` carries its page width/height in this same space; every
  provenance `BoundingBox` is `l/t/r/b` with `r >= l`, `b >= t`, and carries
  an explicit `coord_origin = COORD_ORIGIN_TOPLEFT` — consumers should assert
  on it rather than assume.

Raster image inputs (PNG/JPEG/TIFF) use their native pixel grid unscaled —
one page whose size is the decoded image size, and one page per image of a
multi-page TIFF. Each page's header size is checked against
`GRPARSE_MAX_IMAGE_PIXELS` (default 200 megapixels) before it decodes; a
larger page fails the document as `INVALID_ARGUMENT`.

## Geometry bridge contract (for Java / UI)

What a consumer of the page stream may rely on:

1. `TextOffset.utf_start/utf_end` are **Unicode codepoint offsets** into the
   assembled plain-text document, not byte offsets.
2. Text items are joined with a single `\n` in assembly order; offsets are
   **append-only across page events** — a later page never renumbers an
   earlier one.
3. `#/texts/N` refs are stable once emitted; `#/body` children reference them
   in reading order (top-to-bottom, then left-to-right by box position).
4. Every text unit carries page number + bbox in the coordinate space above,
   its source (`DIGITAL_PDF` or `OCR`), and OCR confidence when the model
   reports one; digital text has no confidence rather than a fake 1.0.
5. Page events arrive in page-number order, followed by exactly one
   `complete` event carrying the document origin and content hash.

## Offset contract (product differentiator)

Search highlights and semantic heatmaps require stable text offsets mapped to page boxes.

| Space | Producer | Use |
|---|---|---|
| Digital PDF text space | native PDF parse | born-digital words |
| Raster pixel space | render + OCR | scans |
| Provenance bbox | gRParse normalize | wire interoperability |
| Assembled document string | assemble (C++/Java) | search / NLP body |
| OpenNLP spans | Java annotators | decoration layers |
| UI overlay rects | Java/UI via geometry bridge | highlights / heatmaps |

**Rules**

1. Every searchable character maps to ≥1 provenance box (or an explicit hole).
2. Streaming pages carry stable text ids / running offsets for append-without-renumber.
3. Prefer word boxes when cheap; line boxes minimum.
4. Digital path must keep coordinates, not “string only.”
5. Heatmaps score **spans/regions**, then paint geometry — never per-pixel nets in Java.

Conceptual bridge record:

```text
TextUnit {
  ref                  // e.g. #/texts/17
  page_no
  bbox
  text
  utf_start, utf_end   // into assembled document string
  source               // DIGITAL_PDF | OCR | OFFICE_BRIDGE
  confidence?
}
```

## Office path (collector services; not inside this process)

Office bytes are never converted to PDF in order to parse them. gRParse streams
them to a collector service and folds the typed events into the `Document`:

| Format | Collector | What it gives |
|---|---|---|
| Word processing, presentations | grpc-libreoffice (`GRPARSE_LIBREOFFICE_TARGET`) | typed events with geometry, native tables, page renders |
| Spreadsheets | grpc-libreoffice; an xls, xlsx, xlsm, xlsb or ods also goes to grpc-calamine when `GRPARSE_CALAMINE_TARGET` is set, except an encrypted Microsoft workbook (an encrypted ods is not detected, so it goes to both) | libreoffice places the sheets; calamine's cells replace theirs |
| CSV | grpc-libreoffice | sheet cells |

A native office table keeps the cells of its source file. The table structure
net runs only on table crops of pages that take the CV path. The merge is
additive, so there is no "need geometry" escalation. Routing, fan-out and the
result when a leg fails are in [COLLECTORS.md](COLLECTORS.md).

LibreOffice can crash, so it stays in its own container. Do not embed it here.

## Models (all C++ ORT; CUDA and Intel OpenVINO)

| Stage | Shape | Priority |
|---|---|---|
| OCR | RapidOcrOnnx (have) | done |
| Layout OD | 17-label detector (default), 5-label legacy | done |
| Table structure | SLANet-plus (have); the printed rules for a ruled PDF table; geometry word→cell v0 fallback | done |
| Picture class | 26-class EfficientNet-B0 classifier (have) | done |
| Barcode | ZXing, class-triggered or forced, no model | done |

Layout is parent: table/picture crops come from layout regions.
`crop_region` returns clipped zero-copy views of the page raster, so a
structure or classifier net only ever sees its region, never the full page;
inference clones any crop that assembly still needs (PNG encode, barcode
decode) and then releases the raster. The geometry word→cell pass needs no
pixels at all: it runs on the already-extracted line boxes during assembly,
on the CPU, overlapping the next page's device inference.

## C++ ownership (this repo)

- gRPC unary + streaming
- In-memory PDF/image ingest
- Digital PDF text + coordinates
- Render + selective OCR
- Layout / table / figure ONNX pools
- Assemble + reading order
- Post-merge repair (running furniture, hyphenation, paragraph continuation)
- Stream page JSON with provenance
- Backpressure, limits, pipeline metrics

### Source layout (after the 2026-09-01 decomposition)

One unit, one job; no source file over about 800 lines, no function over
about 60 unless it is a flat table. Public headers under `include/grparse/`
are the stable include paths; the units below sit behind them.

- `src/main.cpp` wires the server; every environment read lives in
  `src/server_config.{h,cpp}` (names, defaults and messages are the contract).
- Unary and streaming surfaces: `src/document_parser_service.cpp` (unary;
  the chunk and task RPCs and the call reactors are in `src/parser_service/`),
  `src/document_streaming_service.cpp` (its RPCs; the reactors they start are
  in `src/streaming/`: `document_stream_reactor` for one document, a file
  per step of its life, `source_stream_reactor` for a batch of sources),
  `src/source_parse.{h,cpp}` (the per-source pipeline both share; its parts
  are in `src/source_parse/`: the option checks, a file per group of fields,
  what the options resolve to, one request read into its inputs, the
  collectors planned for it, the CV collector, the merged document's last
  steps, and the identity every parse carries),
  `src/parse_support.{h,cpp}`, `src/collector_endpoints.cpp` (channels and
  their message limits).
- Repair pass: `src/document_repair.cpp` (the entry point and its counters)
  over `src/document_repair/`: `running_furniture`, `hyphenation`,
  `continuations`, `text_retirement`.
- Heading levels: `src/heading_hierarchy.cpp` (the pass) over
  `src/heading_hierarchy/`: `heading_numbering`, `heading_levels`,
  `bookmark_levels`.
- Enrichment: `src/chart_derender.cpp` (the call) over `src/chart_derender/`:
  `candidates` (what is sent), `annotation_folds` (what comes back).
- Remote PDF backend: `src/remote_page_source.cpp` (channels, the factory)
  over `src/remote_page_source/`: the parse stream, and the page source in
  three parts, its session, its text and its raster.
- Chunkers: `src/chunking/chunker.cpp` (the hierarchical and the hybrid one)
  over the rest of `src/chunking/`: `document_walk`, `heading_content` and
  `table_text` (the document into chunks), `hybrid_options`,
  `hybrid_passes`, `pack_spans`, `sentence_rules` and `token_counter`
  (joining and splitting them to a token budget), `chunk_proto`,
  `chunk_options`, `text_offsets`.
- Collector legs: `src/collectors/<name>.cpp`, one per remote collector, over
  `src/collectors/collector_support.{h,cpp}` (stream drain, status text,
  deadlines). The lol-html leg's fold is in `src/collectors/lol_html/`.
- Office fold: `DoclingMapper` (`src/docling_map.cpp`) routes office stream
  events to `src/office_fold/`: `arena` (the growing Document and its append
  primitives), one fold per plane (`page_fold`, `writer_fold`, `shape_fold`,
  `sheet_fold`, `chart_fold`, `form_fold`, `annotation_fold`, `object_fold`),
  `anchor_index` (the character-space resolution pass), `integrity_check`
  (also the docling-core structural rules of `structure_rules.h`).
- Exports: `src/render/`, one renderer per format over `renderer_base`;
  markdown is `markdown_renderer` (per-item emission) over `markdown_walk`
  (structure) with `value_repr`, `meta_repr`, `text_class`, `table_markdown`,
  `markdown_text`; latex is `latex_renderer` (the docling LaTeXDocSerializer
  port); canonical JSON is `canonical_json_renderer` over
  `canonical_json_parts` and `canonical_json_labels`; the protobuf JSON and
  YAML exports (`src/document_render.cpp`) run through `json_key_order` so map
  fields print in content order.
- Confluence storage format: `src/confluence/` (text helpers, node types,
  parser, block rules, table placement, the Document builder) behind
  `src/confluence_storage.cpp`.
- Mimetype: `src/content_sniff.cpp`, a flat signature table walked in
  precedence order plus the extension table.
- Tests: `tests/<unit>_test.cpp`, plain executables over
  `tests/support/check.h` (`require`, `require_equal`, `run_test_main`) and
  `tests/support/document_builder.h`; registered in blocks in
  `CMakeLists.txt` under the `grparse` label. A test too long for one file
  keeps `main()` there and has its cases in `tests/<unit>/`, a file per
  subject, listed in `cmake/TestCases.cmake`; it is still one executable. A
  case there that nothing runs fails the build
  (`cmake/CheckTestCases.cmake`), so the helpers of one file are in an
  anonymous namespace. What several of the files share is in `common.h` and
  `common.cpp`, which holds no case.
- Build: `CMakeLists.txt` lists the core sources and the tests. The files it
  includes from `cmake/` hold a subject each: `Dependencies` (what every build
  fetches or finds, and the libraries that sit right on it: `miniz`,
  `rapidocr`, and this repository's `grparse_ort_ep`), `Contracts` (the
  contracts every build shares), and one per optional leg, with its contract,
  its sources and its tests. A leg that needs something of its own, such as
  HiGHS or an accelerator SDK, fetches or finds it in its own file.

## Java ownership (external; tracked with `area:java` here)

- Consume page stream / final document JSON
- Geometry bridge + OpenNLP `Document` + research annotators
- Policy on picture classes (PII, RAG filters)
- Chunk/index pipelines

Landing zones (org): OpenNLP research arm, Java gateway services, `parser-protos` (the PDF backend contract lives there).

## UI ownership (`area:ui`)

- Page image + bbox overlays
- Lexical highlight via offsets
- Semantic heatmaps via span/region scores
- Stream-friendly paint (page N before doc complete)

Landing zone: `pipestream-frontend` (or successor UI).

## Explicit non-goals

- Torch/VLM caption stacks as default
- LibreOffice inside the OCR process
- Second ORT runtime in Java for page CV
- Universal office clone in C++
- Unbounded page fan-out

## Related docs

- [EPICS.md](EPICS.md) — epic/task map and milestone order
- [../README.md](../README.md) — run/build

## GitHub tracking

All epics/tasks: [ai-pipestream/gRParse issues](https://github.com/ai-pipestream/gRParse/issues)

| Epic | Issue | Milestone focus |
|---|---|---|
| A Chassis & provenance | #1 | M1 |
| B Pipeline runtime + multi-EP ORT | #2 | M1 (includes **B6 Intel Arc B70**) |
| C Layout ONNX | #3 | M3 |
| D Tables | #4 | M4 |
| E Pictures | #5 | M4 |
| F Collector scatter-gather | #6 | M5 |
| G Geometry + OpenNLP | #7 | M2 / M6 |
| H UI highlights/heatmaps | #8 | M2 / M6 |
| I Contract/packaging | #9 | continuous; **I1 schema low priority (gRPC toJSON)** |

Full task ID → issue number table: [EPICS.md § Issue number map](EPICS.md#issue-number-map).
