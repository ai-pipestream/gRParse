# gRParse

C++ gRPC document parse service: **diskless document to page-streamed protobuf** with boxes and stable offsets. PDFs and images go through RapidOCR and document layout detection on **ONNX Runtime** (CPU, NVIDIA CUDA or Intel OpenVINO); office files, email, EPUB, XML and markup go to sister collector services, and everything merges into one `ai.pipestream.document.v1.Document`. Layout labels, reading order, table items with model or geometry cell grids, picture items, and figure classification are live.

## Quickstart (no build, no GPU)

Docker with Compose v2 is all it takes; every image is published for amd64 and arm64, so this runs natively on Linux, macOS (Apple Silicon included) and WSL.

```sh
git clone --depth 1 https://github.com/ai-pipestream/gRParse.git && cd gRParse/quickstart
docker compose pull      # about 0.9 GB, once
docker compose up -d     # gRParse on the CPU, models, PDF, office, markup, EPUB, XML and email collectors
./parse sample.pdf       # Markdown on stdout
```

`./parse` takes any document on this machine and prints Markdown; `--to text|html|json|doctags|yaml` picks another export. It runs its client in a container, so nothing is installed on the host, and it starts the stack itself if `up` has not been run.

```sh
./parse ~/Downloads/report.docx --to text > report.txt
```

Open <http://localhost:8080> for the demo shell: drop a PDF and watch pages stream in with their boxes, tables, figures and barcodes. gRPC clients dial `localhost:50051` (`ai.pipestream.parse.v1.ParseService`; see [examples/](examples/)). Both ports bind to 127.0.0.1 only. `docker compose down` stops everything (`-v` also drops the models volume).

Scanned pages run OCR on the CPU at roughly 10 to 30 s a page on a 4-core machine; for throughput use a GPU image (below). The sample's first page has a text layer and is read from it; its second page is a 150 dpi scan, read by the installed PP-OCRv3 recognizer, which on that page returns `Figure l` for `Figure 1` and `RapidoCR` for `RapidOCR`. Those are the model's reads, not the render's: each line crop is rescaled to the recognizer's 48 px input height, a scan carries no detail beyond its own 150 dpi, and a sweep of `render_scale` from 108 to 432 dpi leaves `Figure l` at every setting from 150 dpi up while `RapidoCR` comes and goes between neighbouring settings. The scorecard scores the page as `pdf-quickstart-sample` ([eval/README.md](eval/README.md)), so a recognizer change that reads it correctly shows up there. [quickstart/compose.yaml](quickstart/compose.yaml) says what each service does and how to pin a release with `GRPARSE_TAG`. On Windows without WSL, run the client directly: `docker compose run --rm -T parse --filename my.pdf < my.pdf` from `cmd`.

## More

- Architecture (runtime split, anti-seesaw pipeline, offset contract): [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md)
- Collector strategy (gRPC-first fleet, coordination, stream joining): [docs/COLLECTORS.md](docs/COLLECTORS.md)
- Epics & tasks (C++ vs Java ownership, milestones): [docs/EPICS.md](docs/EPICS.md), tracked as [epic issues](https://github.com/ai-pipestream/gRParse/issues?q=is%3Aissue+label%3Aepic)
- The full stack (every collector, their UIs, CUDA and OpenVINO images, local builds): `compose.stack.yaml`, [Run](#run) below, [CPU-only hosts](#cpu-only-hosts-multi-arch), [Intel GPUs](#intel-gpus-openvino)

**Speed thesis:** pipelined pages, warm ORT session pools, selective OCR, and early page emission keep CPU and GPU busy.

gRParse turns PDF pages and raster images into text with the maintained C++ [RapidOcrOnnx](https://github.com/RapidAI/RapidOcrOnnx) implementation. The image models run on native TensorRT on NVIDIA GPUs ([below](#nvidia-gpus-tensorrt)), on Level Zero on Intel GPUs ([below](#intel-gpus-openvino)) and on ONNX Runtime on the CPU; `GRPARSE_ORT_EP` selects which. Compose's `gpus: all` setting exposes an NVIDIA GPU to the container.

## Architecture

The parse pipeline: document bytes stream in over gRPC (nothing touches
disk), route by format — with grpc-pdf-inspector as an optional routing
oracle for PDFs — into one or more collectors, and every collector's output
merges additively into one page-streamed `Document`:

```mermaid
flowchart LR
    in["document bytes<br/>(gRPC stream, diskless)"] --> route["format routing<br/>+ optional PDF inspector oracle"]
    route --> cv["CV collector (in-process)<br/>PDF pages from the PDF backend / OpenCV decode<br/>RapidOCR + layout detection<br/>SLANet tables, figure classes, ZXing barcodes"]
    cv --- ort["ONNX Runtime<br/>CUDA or OpenVINO"]
    cv --- pdfb["PDF backend service<br/>(PdfBackendService: grpc-pdfium,<br/>grpc-qparse, grpc-poppler)"]
    route --> lo["libreoffice collector<br/>(office formats; typed events<br/>folded client-side, renders re-enter CV)"]
    route --> lol["lol-html collector<br/>(explicit CSS-selector extraction,<br/>folded client-side)"]
    route --> fw["fastwarc collector<br/>(WARC archives,<br/>folded client-side)"]
    route --> rest["email / xml / epub / markup /<br/>ebcdic / asr / pdf collectors<br/>(each emits its own source-tagged Document)"]
    cv --> merge["additive merge<br/>(CollectorSource-tagged items,<br/>references renumber, no overwrites)"]
    lo --> merge
    lol --> merge
    fw --> merge
    rest --> merge
    merge --> out["page-streamed<br/>ai.pipestream.document.v1.Document<br/>(page / collector / complete events)"]
```

The demo shell (`examples/web-demo`) fronts the whole grpc-services family:
registered frontends proxy under `/ui/<name>/`, and headless services get
native tabs bridged in the shell's own server:

```mermaid
flowchart LR
    browser["browser<br/>(tab bar + iframes, NDJSON)"] --> shell["demo shell<br/>examples/web-demo server.js"]
    shell -- "/api/parse relay" --> grparse["gRParse :50051"]
    shell -- "/ui/&lt;name&gt;/ reverse proxy" --> proxied["proxied frontends<br/>lol-html, libreoffice, calamine, ..."]
    proxied --> theirs["their gRPC services"]
    shell -- "native bridges<br/>/api/fastwarc /api/asr<br/>/api/enrich /api/vlm-convert" --> native["fastwarc-grpc :50060,<br/>grpc-asr :50055, grpc-enrich :50056,<br/>grpc-vlm-convert :50058"]
    shell -. "/api/uis GetServiceInfo probes" .-> theirs
```

A one-minute screencast walks the shell end to end: the family tab bar, a
live page stream with provenance boxes, and table and figure extraction on a
real paper. [Watch it here](docs/images/demo-shell-screencast.mp4).

## Run

Building from source with an NVIDIA GPU. For a pull-only start on any host, see the [Quickstart](#quickstart-no-build-no-gpu) above.

1. Fetch the model files: `scripts/fetch-models.sh` downloads every file in
   [models/MANIFEST](models/MANIFEST) into `models/`, sha256-checked
   ([models/README.md](models/README.md) has the per-model notes and the
   `pipestreamai/grparse-models` image alternative).
2. Build and start the service:

   ```bash
   docker compose up --build
   ```

The service listens on `localhost:50051` and implements `ai.pipestream.parse.v1.ParseService` from the local `parse.proto` contract. `ConvertSource` currently accepts one source: a `FileSource` containing base64-encoded PDF, PNG, JPEG, or TIFF bytes, or an Azure Blob, Google Cloud Storage, Google Drive or plugin source that resolves to one such file (see [Storage sources and targets](#storage-sources-and-targets)). It renders every `OutputFormat` the wire declares from the merged document: TEXT, MARKDOWN, HTML, HTML_SPLIT_PAGE, JSON, CANONICAL_JSON, GDOCS_JSON, YAML, DOCTAGS, DOCLANG, DCLX (the DocLang archive), VTT, and LATEX (an empty `to_formats` keeps the plain-text default alone), and returns `INVALID_ARGUMENT`, naming the offender, for populated options it does not implement and for unrenderable format values.

gRParse links no PDF engine. Every PDF is read through the PDF backend service `GRPARSE_PDF_BACKEND` names (a `PdfBackendService` target such as grpc-pdfium, which the compose stacks start; a comma list of targets runs the consensus vote across them, see [docs/pdf-backend-services.md](docs/pdf-backend-services.md)). The engines run as separate services so their licenses stay with their own containers: the default stack is Apache-2.0 throughout, and the GPL grpc-poppler is an opt-in compose profile. The client probes each document once, then addresses it by content hash for every page's text cells and raster, so render and digital-text extraction for different pages of the same document proceed in parallel. With no backend configured a PDF fails with `FAILED_PRECONDITION` naming `GRPARSE_PDF_BACKEND`, the way an unconfigured collector fails; raster input never needs a backend. Recognition is selective by default: full native-text pages skip raster OCR, while weak/partial digital layers keep their native boxes and still run OCR, and geometry merge drops overlapping OCR duplicates so headers and scan body can coexist. Two `ConvertDocumentOptions` fields override the default per request: `do_ocr = false` disables recognition entirely, so only the embedded text layer is read and a page with no text layer yields no text; `force_ocr = true` recognizes every page at full-page scope and the recognized text replaces the embedded layer. `do_ocr = false` with `force_ocr = true` is contradictory and rejected by name. Pages rasterize at 200 DPI by default; `render_scale` sets a per-request scale in multiples of 72 DPI (accepted range [1.0, 8.0], rejected outside it by name), and all digital-line geometry scales with it so downstream boxes stay consistent. Raster inputs decode with OpenCV from request memory and are already pixels, so they ignore `render_scale`. Nothing is written to disk on the hot path.

The rest of the accepted `ConvertDocumentOptions` mirror the reference converter's (docling-serve) semantics. `pipeline` accepts `STANDARD` (the default routing) and `NATIVE`, which takes the pdf collector's model-free text-layer extraction whatever the inspector classified (a warning names the pages the models would have run for), fails with `FAILED_PRECONDITION` when that extraction fails or when the input is raster, and never runs the CV models (`force_ocr = true` contradicts it and is rejected); `VLM` and `ASR` are rejected by name. `include_page_images` overrides the server's `GRPARSE_PAGE_IMAGES` default per request, attaching a level-1 PNG of each page raster to its `PageItem` (`false` suppresses the previews a server has on). `md_page_break_placeholder` and `md_compact_tables` steer the Markdown export exactly as the reference serializer's parameters do: a placeholder part between items whose first provenance moves to a later page (before a list or inline group whose first provenanced item opens a page), and tables without column padding with a bare `| - |` rule. `image_export_mode` also steers the two DocLang exports, with docling-core's per-format defaults: `DOCLANG` writes no picture source by default (`PLACEHOLDER`), the picture's existing image uri with `REFERENCED`, and that uri or else a PNG data URI cropped from the page image with `EMBEDDED`; the `DCLX` archive defaults to `REFERENCED`, storing each picture's image (its own data-URI bytes, or a crop of its page image) as `assets/image_<NNNNNN>_<sha256>.<ext>` and pointing the picture at it, stores none with `PLACEHOLDER`, and rejects `EMBEDDED` with `INVALID_ARGUMENT`; page images go under `pages/<page_no>.<ext>` in either mode. The archive is built in memory and packs deterministically (fixed timestamps, members in path order). `doclang_include_namespace` (default true, where docling-core defaults to off) declares the DocLang namespace on the root of both; false writes a bare `<doclang>` root for byte parity with docling. `do_pdf_heading_hierarchy` and `pdf_heading_hierarchy_options` tune the section-header level pass: `enabled` (off, every undecided header is level 1 and no title is elected), `use_numbering` (read `1.1`, `A.`, `IV`, `Appendix B`, and all-caps section words as depth), `use_style` (cluster measured sizes for what numbering did not decide, and elect a title by size), `max_level` (1..6), and `style_size_tolerance` (a heading founds the next depth below `1 - tolerance` of the current depth's founding size; 0.15 is the historical 85% rule). Contradictory switches (`do_pdf_heading_hierarchy` against `pdf_heading_hierarchy_options.enabled`) are rejected by name, as is any populated option the service does not implement.

A CV conversion reports its read quality on `ConvertDocumentResponse.confidence` (and `DocumentComplete.confidence` on the live stream) as the reference's `ConfidenceReport`: per axis, `ocr_score` is the mean recognizer line score over recognized lines, `layout_score` the mean layout-region score, `table_score` the mean table-structure score, and `parse_score` the consensus vote's winner score, each absent when nothing measured it; `mean_score` averages the per-page means and `low_score` the per-page minima, and both are bucketed into `QualityGrade` (`POOR < 0.5 <= FAIR < 0.8 <= GOOD < 0.9 <= EXCELLENT`). Collector failures on `errors[]` and `collector_failures[]` carry a `FailureCategory` derived from the leg's gRPC status (`TIMEOUT` for a deadline, `CAPACITY` for `RESOURCE_EXHAUSTED`, `BACKEND_FAILURE` for a collector that was unavailable or refused the input, `INTERNAL` for the rest; target delivery reports `TARGET_UNAVAILABLE`) beside the message. Each `Chunk` carries its metadata typed, in `typed_metadata` (`map<string, ScalarValue>`): `min_confidence` as a double, `text_source`, and the source document's `binary_hash` (uint64) and `mimetype`; `Chunk.text_source` names the same source as the `ChunkTextSource` enum (`DIGITAL`, `OCR`, `MIXED`). The stringified `Chunk.metadata` map was removed; its number and name are reserved.

Options Docling clients populate that no leg here reads pass only at their Docling defaults, and any other value is rejected by name with `INVALID_ARGUMENT` rather than silently ignored: `ocr_lang` may name only the languages the installed PP-OCRv3 models read (`en`, `english`, `ch`, `chinese`, `zh`); `table_cell_matching = false`; `abort_on_error = true` outside the VLM pipeline (the standard path always degrades to a partial result); `table_structure_preset`, `layout_preset`, and `picture_classification_preset` other than `default` (`ocr_preset` resolves through the OCR preset policy below); a `chunking_preset` other than `default` or `hierarchical` (there is no preset catalog, and every chunking preset falls back to the hierarchical defaults); a non-empty `table_structure_custom_config` or `layout_custom_config`; any `ocr_custom_config` key other than a `lang` naming one of those languages; any `picture_classification_custom_config` key other than `threshold`; `vlm_pipeline_model_api` `headers` or `params`, which the VLM convert dial does not forward; and a `picture_description_api.params` name the enrich service has no typed field for. The `picture_description_api` `prompt`, `params`, and `headers` travel to grpc-enrich typed: the prompt as `EnrichOptions.picture_description_prompt`; the params `model`, `max_tokens` (or its alias `max_completion_tokens`, not both), `temperature`, `top_p`, and `seed` as `VlmGenerationParams`, each checked for its type and range; and each header as a `VlmHeader`, sent only to the request's own endpoint. `picture_description_api.timeout` (seconds) is the limit on one model call, not on the document: it replaces `GRPARSE_ENRICH_ITEM_TIMEOUT_MS` for every enrichment call of the request, and a call that runs out of it fails the whole request with `DEADLINE_EXCEEDED` naming the option, where it used to leave a warning on a successful response. A caller that sends a short one should raise it or leave it unset. A header name HTTP does not allow, one the HTTP client sets itself (`Host`, `Content-Type`, `Content-Length`, `Expect`, the hop-by-hop names), two names differing only in case, or a value holding a control character is `INVALID_ARGUMENT` naming the header; header values are never logged or put in an error. grpc-enrich sends the headers to every per-request endpoint of the job, so headers beside a chart-extraction preset that names a different endpoint, with the chart leg on, are `INVALID_ARGUMENT` naming the preset rather than sent there. `table_mode` and `pdf_backend` are accepted at every value: one table model and the deployment's own PDF backend serve them all. An option that is accepted and not applied as named is never silent: the response lists each one as a typed `OptionNotice` (option path, `OptionNoticeReason`, and the same in words) in `option_notices`, on `ConvertDocumentResponse`, on `StreamDocument`'s `source_outputs`, on the chunk responses and on `StreamChunks`' summary. The reasons are `IGNORED_SINGLE_IMPLEMENTATION` (`table_mode`, `pdf_backend`, and an `ocr_preset` whose preset names languages), `IGNORED_NOT_FORWARDED` (`picture_description_local.prompt` and `.generation_config`, which the enrich dial does not carry) and `READ_BY_ANOTHER_STAGE` (`picture_classification_custom_config.threshold`, which is read as the picture-description confidence gate and never by the figure classifier). `document_timeout` (seconds) caps every leg of the parse, the in-process CV pipeline included, which cancels its remaining pages and fails with `DEADLINE_EXCEEDED` once it passes. A `FileSource` without a filename is named `document`, with no extension, so its bytes rather than an assumed `.pdf` decide its type and route; likewise a PDF is recognized by a `%PDF-` header in its first kilobyte before its name is consulted.

A request may not name its own remote model endpoint unless the operator
allows it, which matches docling-serve's
`DOCLING_SERVE_ENABLE_REMOTE_SERVICES`: `picture_description_api.url`
(forwarded to grpc-enrich as its VLM endpoint) and an `http(s)`
`vlm_pipeline_model_api.url` (forwarded to grpc-vlm-convert) would have a
peer call whatever address the caller chose, internal ones included, so
they are refused with `FAILED_PRECONDITION` naming
`GRPARSE_ENABLE_REMOTE_SERVICES` unless that variable is `on` (default
`off`; the startup log states it). The operator's own endpoints
(`GRPARSE_ENRICH_VLM_ENDPOINT`, `GRPARSE_VLM_CONVERT_ENDPOINT`) are
configuration, not requests, and are unaffected.

Scanned pages fed in sideways or upside down are read upright. After a
layerless page's first recognition pass the scheduler judges the read: line
boxes that are tall rather than wide vote a quarter turn, the angle
classifier flipping every line says the page is upside down, and a poor read
(mean confidence under 0.5 over at least three lines) says nothing is known.
The raster is then recognized again turned 90 and 270 degrees clockwise for a
quarter-turn vote, 180 for an upside-down one, and all three for a poor read,
each turn at most once, and the best read wins (text over none, upright over
turned, then mean confidence). A quarter turn tries first the direction the
angle classifier points at (270 when it left the tall lines alone, 90 when it
flipped them), and the first upright read at or above that confidence ends
the search, so a sideways page usually costs one extra read. When a turn wins, the turned raster replaces the
original for everything that follows, so layout regions, table and figure
crops, the page preview, the page size and every text box are in the upright
frame together, and the turn is recorded in the page's typed
`PageItem.quality.rotation_degrees` (clockwise) for a client that renders the
source itself. Pages with any digital text layer are never re-read: the source
already applied the page's own rotation. `GRPARSE_OCR_ROTATION=off` disables
the recovery; the counters are `pages_rerecognized`, `rerecognition_passes`
and the kept turns by degrees, on the stdout metrics line and in the
Prometheus exposition (`grparse_pages_rerecognized_total`,
`grparse_rerecognition_passes_total`,
`grparse_page_rotations_total{degrees="90"|"180"|"270"}`), and
`GRPARSE_DATA_LOG=on` prints one line per re-read page with what was tried
and kept.

`GRPARSE_PAGE_TIMINGS=on` prints one `gRParse page timing:` line per page the
CV pipeline delivers: the document (numbered by submission), the page, its
wall time from scheduling to delivery, and the milliseconds it spent waiting
for a render worker, reading the digital layer, rendering, waiting for the
inference worker, in OCR, in orientation re-reads (with the pass count), in
layout, table structure and figure classification, encoding crops and the
preview, waiting for assembly, and being delivered to the stream, with the
page's OCR line, region, table and figure counts. A page that is slow names
its stage, and the counts say whether the page is simply denser.

`ConvertSource` returns the contract's `ConvertDocumentResponse`, populated with a native `Document`. Each OCR line becomes a `TextItem`, with its page and bounding box in `provenance`; pages, `TableItem`/`PictureItem` entries from layout, and the `#/body` reference graph are also populated. `ConvertSourceStream` runs the same conversion and answers with it as a stream of one message, written when the conversion is done; it is kept for existing clients, and `StreamDocument` (below) is the envelope feed.

### Async tasks

`ConvertSourceAsync`, `ChunkHierarchicalSourceAsync` and `ChunkHybridSourceAsync` check the request the way their synchronous RPC does before it parses, register a task, queue the same work on the unary executor, and answer at once with the task's `TaskStatusPollResponse` (`TASK_STATUS_PENDING`, its `task_id`, `task_kind`, and `task_position`, the number of pending tasks ahead of it). The work moves the task to `STARTED`, then to `SUCCESS` with the result stored or `FAILURE` with `error_message` and a classified `failure`. `PollTaskStatus` returns the current status; with `wait_time` it answers as soon as the task finishes or when that many seconds pass, without holding a thread. `GetConvertResult` and `GetChunkResult` return the stored result as many times as asked: `FAILED_PRECONDITION` while the task runs, the task's own failure status when it failed, `INVALID_ARGUMENT` for a task of the other kind, and the `GRPARSE_MAX_RESPONSE_BYTES` cap as on the unary RPCs. `WatchConvertSource`, `WatchChunkHierarchicalSource` and `WatchChunkHybridSource` submit the same task and stream every status it takes, from the pending one to the terminal one, each once and in order, then close OK; the result is read with the `task_id` every message carries. `ClearResults` drops the finished tasks older than `older_than` seconds (3600 when unset, every finished task at 0); `ClearConverters` is acknowledged, since this server keeps no per-task converters.

Tasks live in memory only, in keeping with the diskless rule: ids are per process, and a poll after a restart answers `NOT_FOUND`, as does an unknown, expired or cleared id. The registry holds at most `GRPARSE_MAX_TASKS` tasks (default 256, 1 to 65536; finished ones included until they go) and a submission past it is refused with `RESOURCE_EXHAUSTED` naming the variable; a finished task is kept for `GRPARSE_TASK_RESULT_TTL_SECONDS` (default 3600, 1 to 604800), then expires; at most `GRPARSE_MAX_WATCHERS` (default 256, 1 to 65536) watch streams and waiting polls run at once (a watcher's place is returned before its call ends, and a waiting poll of a task that already finished takes none, so a client can poll or watch again the moment it has its answer). A stored result is charged to `GRPARSE_MAX_INFLIGHT_BYTES` for its serialized size until it expires or is cleared, and a result the budget has no room for fails its task with `RESOURCE_EXHAUSTED`. The request is charged while its task is queued or running, as on the unary RPCs. A task's document passwords come from the submitting call's metadata, read at submission. No RPC cancels a task; on shutdown, queued and running tasks are cancelled before the executor drains.

Table exports are bounded per document, because a table's declared size and spans are untrusted. Each table's grid keeps at most 4,194,304 positions (its leading rows and columns), and all tables of one document share 8,388,608; a table built after that keeps no positions and renders empty. A spanned cell repeats at every position it covers only while the document's span budget lasts (8,388,608 extra positions and 64 MiB of repeated text); past it the cell renders once, at its first position (a Markdown cell that references another item renders empty at its later positions instead). A rendering that reaches one of these budgets says so on the response, typed: `DocumentExports.omissions` carries one `ExportOmissions` entry per export format that was cut (the formats read a table differently, so one export can be cut while another is whole), and `chunk_omissions` on `ConvertDocumentResponse`, `ChunkDocumentResponse`, the `StreamChunks` summary and `StreamDocument`'s `StreamSourceOutputs` says the same for the chunk list. Each is a `RenderOmissions`: the tables cut and the rows and columns they lost, the spanned cells that did not repeat, and the first 64 tables by `self_ref` with their declared and kept grid. For chunks it also counts the subtrees nested deeper than the 256 levels the chunker follows and the key-value and form items, which hold graph cells and have no chunk serialization. An absent report means the rendering holds everything its format serializes. The server still writes one stderr line per document for the operator.

### Chunking

`ChunkHierarchicalSource` and `ChunkHybridSource` parse the source exactly the way `ConvertSource` does and chunk the document that comes out of it. Their asynchronous and watch variants run the same work as tasks (see "Async tasks" above).

`StreamChunks` takes either chunk request (`hierarchical` or `hybrid`) and returns the same chunks as a server stream: one `chunk` message per chunk in `chunk_index` order, then one `summary` with the chunk count, `documents`, `chunker_settings` (the chunker and the options it ran with) and `processing_time`. The parse and any embedding finish before the first message, so the stream saves the consumer from holding the whole chunk list in one response, not from waiting for the parse. Each chunk message is one chunk; with `include_converted_doc` the summary carries the whole `Document`, which can be as large as a unary response and can still exceed a client's default 4 MiB receive limit. Any failure, including a missing chunker, closes the stream with its status before a single message is sent.

Determinism is the point: the same input bytes produce the same chunk bytes on every machine and every run. There is no tokenizer download, no locale, and no budget of our own choosing, and every boundary rule is versioned. Each chunk carries the version it was produced under in `rules_digest`:

| Rule set | Digest | What it decides |
|---|---|---|
| hierarchical walk | `grparse-hier/2` | one chunk per item or list group in body-tree order, with the heading trail in force; a list chunk carries what its items hold (nested lists, paragraphs) |
| hybrid | `grparse-hybrid/2;tok=T;sent=sentence/1;max_tokens=N;merge_peers=B` | the walk, then peer merging under the budget, then a sentence-wise split; T is the tokenizer in force. A chunk whose heading trail alone reaches the budget goes out unsplit, with a log line |
| tokenizer (default) | `wordish/1` | one token per run of alphanumeric code points, per CJK or kana code point, and per punctuation or symbol code point; needs no files |
| tokenizer (opt-in) | `hf/1` | a real HuggingFace tokenizer.json (for example all-MiniLM-L6-v2), so the budget is measured in the embedding model's own units |
| tokenizer (opt-in) | the model's name, `sentence-transformers/all-MiniLM-L6-v2` | the same with the tokenizer.json of that model, one of several in the tokenizer directory |
| sentences | `sentence/1` | a boundary after `.`, `!`, `?`, or `…` plus any closing quotes, when whitespace or the end follows; no abbreviation handling by design |

`ChunkHybridSource`, and `ConvertSource`'s `hybrid_chunking` with `OUTPUT_FORMAT_CHUNKS`, take a `tokenizer`, which is `wordish/1`, `hf/1` or the name of a Hugging Face model, and a `max_tokens`. With `wordish/1` they return `INVALID_ARGUMENT` naming `max_tokens` when it is absent. With a model's tokenizer it may be left out: the budget is then the longest input the model takes, less the special tokens the model puts around every input (256 less 2 for all-MiniLM-L6-v2). The limit is read from what the model publishes beside its tokenizer.json: `max_seq_length` in `sentence_bert_config.json` or, when that states none, `model_max_length` in `tokenizer_config.json`, and `max_position_embeddings` in `config.json`, or in the `text_config` there, in its place where that is less. A whole number over a million is no limit: a tokenizer that knows none writes a huge one. A model that states none needs `max_tokens`, and so does one whose limit is there and cannot be used: a text, a fraction, zero, or a number beyond the range of a double. The numbers are read as doubles, so a fraction too small for one (`512.00000000000001`) is none. `chunker_settings` and the `rules_digest` state the budget the chunks were cut to. A model's name finds its tokenizer.json in the folder `<organization>--<model>` of the tokenizer directory, or in `<model>` when the name has no organization; nothing is downloaded. `hf/1` resolves its tokenizer.json in this order: the request's `tokenizer_path`, then `$GRPARSE_CHUNK_TOKENIZER`, then `$GRPARSE_MODELS_DIR/chunk/tokenizer.json`; a file that is missing or holds no JSON object fails the request with `INVALID_ARGUMENT` before any parsing starts. The tokenizer is built when the chunking starts, so a JSON file that is no tokenizer fails the request there (on the asynchronous calls the task, on `StreamDocument` the source): with the same `INVALID_ARGUMENT` when the request named it, with `INTERNAL` when it is the server's own. So does a text the tokenizer cannot encode, with `INVALID_ARGUMENT`: it has no token for one of the letters, say, and does not define its unknown token either. A request's `tokenizer_path` must name a regular file inside the tokenizer directory, `$GRPARSE_TOKENIZER_DIR` (default: `$GRPARSE_MODELS_DIR`, itself `/models` by default); a relative path resolves against that directory, and symlinks or `..` that lead outside it are refused. Every refusal of a tokenizer the request names, by model or by path, reads the same, whether the file is missing, outside the directory, not a regular file, or malformed, so the options tell no more of the server's files than that one inside the directory holds a JSON object. Only the refusal of a limit says what is wrong with it, and a limit is looked for only beside a tokenizer.json that holds one. Only regular files of at most 64 MiB are read, from any source. The file's own `padding` and `truncation` settings are stripped on load (a chunking counter measures the text it is given, and the fixed-length padding some published tokenizer.json files ship would count pads), and special tokens are never added to the count. The `rules_digest` names the tokenizer as the request does and not the resolved file, so two deployments with different tokenizer.json files chunk differently under the same digest. Both RPCs accept `use_markdown_tables` (pipe tables instead of the default `rowLabel, colLabel = value` flattening) and `include_raw_text`. `include_converted_doc` returns the parsed document alongside the chunks; without it, a parse in which some collector failed still adds one `documents` entry with `CONVERSION_STATUS_PARTIAL_SUCCESS` and the failures in `errors`, but no content. The chunk responses have no target result, so a `target` asking for delivery (anything but unset or `inbody`) is rejected with `INVALID_ARGUMENT`.

A chunk reports `start_offset` and `end_offset` as UTF-8 code point positions in the document's text stream: the plain-text export, every text item in arena order joined by a single `\n`, furniture included. Every parse path builds the offset table from the finished document, and `ConvertSource` returns it as `text_offsets` (one row per text item, in stream order), so the spans hold for office, markup, email, EPUB and fast-path PDF documents as well as CV pages. Only the CV path's rows say how the text was read (`source`), and only when that collector is the whole document. A chunk whose items have no row carries neither field rather than a guess. Rows are keyed by arena position (`#/texts/N`) and run in arena order, so an item with an empty or repeated `self_ref` still gets its own row. Offsets count Unicode code points; a UTF-16 consumer such as OpenNLP converts with `String.offsetByCodePoints`. `TextOffset` and `TextSource` live in `parse_types.proto`: wire and JSON names are unchanged from when they sat in `parse_stream.proto`, but Python code must import them from `parse_types_pb2`.

Every `Document` that `ConvertSource` and the chunk RPCs return names the parse that produced it in `parse`, the VLM pipeline included; the `StreamProcessDocument` stream does not stamp one. `producer` is the service version `GetServiceInfo` reports (`grparse-<version>-<flavor>`). `build` is a SHA-256 of the source tree taken when CMake configures, so an unbumped version still tells builds apart. `settings_digest` is a SHA-256 of the server environment that changes output: the configured collector targets, the CV model and OCR tuning variables, the image policy and `GRPARSE_REPAIR`, plus the SHA-256 of the models directory's `MANIFEST`, so swapping the models image changes it. It names those settings, not the builds of the remote collectors behind them. `options_digest` is a SHA-256 of the request's conversion options with the output-neutral fields removed first (output formats, export styling, timeouts, API headers, structure validation, chunking) along with unknown fields. An option set explicitly to the value the server would use anyway still digests apart from unset, which can only cause an unneeded re-embed, never a stale hit. Each chunk repeats the `producer` and carries a `chunk_key`: a SHA-256 over the length-prefixed source `binary_hash`, every `parse` field, the `rules_digest` and the `chunk_index`. Equal keys mean byte-identical chunk text. A vector or annotation stored under a key that a fresh chunking no longer produces is stale. Item `self_ref`s are positions (`#/texts/12`) and can shift between builds, so store derived data against `chunk_key`, not `self_ref` alone.

A chunk's `typed_metadata` carries `language` when every text item in it has the same one: the item's own `meta.language`, else the document's `source_meta.language`, as a BCP 47 tag in canonical case (`zh-Hant-TW`). The key is absent when the items disagree, when one has no language, or when a tag is malformed. A chunk with no text item, such as a lone table, takes the document's language. It reports what the document's fields hold, which is a source's declaration (an Office run, an HTML `lang`, a PDF's catalog `/Lang`) or a collector's detection (grpc-asr). gRParse runs no language detection itself.

#### Optional local embeddings

The two synchronous chunk RPCs accept `embedding_options.enabled=true` to attach
`Chunk.embedding` after chunking. Without that opt-in, chunk output and model
usage are unchanged. `StreamChunks` and the async and watch chunk tasks accept
the same options. Embeddings live in `parse_types.proto`; the
fleet's `document.proto` is unchanged.

The supported model is `sentence-transformers/all-MiniLM-L6-v2`, FP32 revision
`826711e54e001c83835913827a843d8dd0a1def9`: 384 dimensions, attention-mask mean
pooling, L2 normalization, no text prefixes, and at most 256 tokens including
CLS/SEP. CPU uses ONNX Runtime CPU; Intel uses native OpenVINO on a GPU;
NVIDIA uses native TensorRT. All three use the same tokenizer and pooling
contract. Floating-point results can differ across runtimes; the chunk boundary
determinism guarantee above applies to the preexisting chunk fields.

Server configuration is independent of `GRPARSE_ORT_EP`:

```bash
GRPARSE_EMBEDDING_BACKEND=cpu          # off (default), cpu, openvino, tensorrt, turboembed (below)
GRPARSE_EMBEDDING_MODEL_DIR=/models/embeddings # default: $GRPARSE_MODELS_DIR/embeddings
GRPARSE_EMBEDDING_DEVICE=GPU           # OpenVINO: GPU or GPU.<index>
GRPARSE_EMBEDDING_GPU_INDEX=0          # TensorRT GPU ordinal
GRPARSE_EMBEDDING_BATCH_SIZE=32        # capped by the loaded engine's limit
GRPARSE_EMBEDDING_BATCH_BYTES=1048576  # UTF-8 input bytes per batch
GRPARSE_EMBEDDING_RESPONSE_BYTES=67108864 # sum of serialized embedding messages
```

Explicit backend selection fails startup if the backend or verified model files
are unavailable; there is no backend fallback. The startup placement lines and
`grparse_ort_sessions` list the model as `embeddings`, with the device the
runtime reports after the build: OpenVINO's execution device for the compiled
model, the CUDA device the TensorRT engine was built on, none on the CPU.
`compose.stack.embeddings.yaml` has no default backend; compose stops until
`GRPARSE_EMBEDDING_BACKEND` names one. `GetServiceInfo.embeddings`
reports the loaded model and effective bounds, and is absent when disabled.
A turboembed server can compute the vectors instead of a model loaded here.
`GRPARSE_TURBOEMBED_TARGET` selects that backend by itself; naming a local
backend beside it stops the startup:

```bash
GRPARSE_TURBOEMBED_TARGET=turbo-host:8081   # host:port of the turboembed server
GRPARSE_TURBOEMBED_MODEL=all-minilm-l6-v2   # the served bundle's name (default)
GRPARSE_TURBOEMBED_DEVICE=gpu               # device kind the bundle must run on: gpu (default), npu, cpu
GRPARSE_TURBOEMBED_CONNECT_SECONDS=60       # how long startup waits for the server
GRPARSE_TURBOEMBED_BATCH_SECONDS=120        # cap on one batch
GRPARSE_TURBOEMBED_CHUNK_SECONDS=300        # cap on one Document's chunk call
GRPARSE_CHUNK_ENGINE=builtin                # hybrid chunker for a request that names none: builtin (default), turboembed
```

gRParse reads the bundle from the server's capability listing at startup and
stops when the server does not answer in time, does not serve the bundle,
serves it for another task, or runs it on another device kind than the one
required. The model identity it reports is the server's: the model id, the
bundle's SHA-256 as the revision, backend `turboembed`
(`EMBEDDING_BACKEND_TURBOEMBED`). The placement line and
`grparse_ort_sessions` list the model as `embeddings` with actual
`TurboEmbed`, the device as the server names it (`levelzero:0`) and the
device its runtime reports. Each batch goes over one bidirectional
`AnalyzeStream` with truncation off, so an over-long text is the same
`INVALID_ARGUMENT`. Each batch also reads the listing again first: a server
restarted with another bundle, or on another device kind, fails the batch
(`INTERNAL`) instead of answering under the identity reported at startup. A
server that cannot be reached, or a stream that breaks, is `UNAVAILABLE`.
Both are logged and counted in
`grparse_embedding_failures_total{backend="turboembed"}`.
`compose.stack.turboembed.yaml` layers this onto the stack and has no default
target.

The same server can cut the chunks. A hybrid chunk request picks its chunker
with `HybridChunkerOptions.engine`: `CHUNK_ENGINE_BUILTIN` is gRParse's own,
`CHUNK_ENGINE_TURBOEMBED` is the turboembed server's chunker with the
tokenizer of the model it serves, and unset is the server's default,
`GRPARSE_CHUNK_ENGINE`. The parsed Document goes to the turboembed server
in one `AnalyzeDocumentProgressive` call, without its image bytes, and each
chunk row of the answer becomes a `Chunk`:

- `text` is the server's text of the chunk and `num_tokens` its count of that
  text under the served model's tokenizer, special tokens included.
  `max_tokens` is the server's chunk budget; unset is the model's window.
- `over_budget` marks a chunk the server found no place to cut (it keeps a
  table row in one piece). When such a chunk is also more than the model's
  window takes, asking for its embedding fails the request; nothing is
  truncated.
- `doc_items`, `page_numbers`, `captions` and the typed metadata come from the
  items the chunk covers. `headings` is the trail in force where the chunk
  starts, without a heading the chunk begins with. Offsets are set when
  every text item of the chunk has a place in the text stream.
- Chunks of page headers and footers alone are left out, as the built-in
  chunkers leave them out, and so are chunks that cover no item of the
  Document (the rows of a table with no cell text). A body item no chunk
  covers is counted and named in `chunk_omissions`.
- `rules_digest` is `turboembed-chunk/1;model=...;rev=...;max_tokens=...;rules=...`,
  the last part a hash over the version and configuration of every step the
  server ran, so `chunk_key` changes when its rules do.

The chunk text is the server's serialization of the Document, so the options
that shape gRParse's own (`use_markdown_tables`, `use_markdown_images`,
`image_placeholder`, `tokenizer_path`, a `tokenizer` other than the served
model, `merge_peers: false`) are `INVALID_ARGUMENT` under this engine. The
budget counts the chunk's text alone: with
`EMBEDDING_TEXT_MODE_CONTEXTUALIZED` a full chunk and its headings can be
more than the model takes, which fails the request.

There is no fallback between the chunkers. With
`GRPARSE_CHUNK_ENGINE=turboembed` gRParse chunks a one-line Document at
startup and stops when the server cannot do it (a server from before the
`turbo:clause-boundaries` step or the `turbo:source-items` layer). With the
built-in default it starts, logs the reason, and answers a request that
names `CHUNK_ENGINE_TURBOEMBED` with `FAILED_PRECONDITION` and that reason.
A request the server does not answer is `UNAVAILABLE`, one over its request
size limit `RESOURCE_EXHAUSTED` with the Document's size, a `max_tokens` it
does not take `INVALID_ARGUMENT` in its words. The hierarchical chunker is
always gRParse's own.

gRParse sends and reads messages of up to 1 GiB on its channel to the
turboembed server. What the server takes in one request is its own setting,
`--max-message-bytes` (`TURBO_KSERVE_MAX_MESSAGE_BYTES`), which is 64 MiB
unless set: start the server with `TURBO_KSERVE_MAX_MESSAGE_BYTES=1073741824`
so the two agree. The server's answer for a Document is many times the
Document's text, and its reply limit follows the same setting. A Document
with more text than the server's graph limit (64 MiB) is
`RESOURCE_EXHAUSTED` too, in the server's words.

Requests may assert `embedding_options.model_id` and choose a smaller positive
`batch_size`. `text_mode=EMBEDDING_TEXT_MODE_TEXT` (also the default) embeds
`Chunk.text` verbatim. `EMBEDDING_TEXT_MODE_CONTEXTUALIZED` prepends each heading
followed by a newline. Every result carries that exact tokenizer input as
`embedded_text`, plus the artifact revision, backend, dimensions and pooling
identity. Other options alongside `enabled=false` are rejected.

Invalid options fail before parsing. Oversized tokenized input fails with
`INVALID_ARGUMENT`, never truncation; byte-budget exhaustion returns
`RESOURCE_EXHAUSTED`. Requesting embeddings on a disabled server returns
`FAILED_PRECONDITION`. Batches run in order, check cancellation before and
after inference, and attach no embeddings unless every batch succeeds. Native
device calls may finish before cancellation can be observed; their results are
discarded when the request is cancelled. Inference failures fail the RPC rather
than returning an apparently complete set of partially embedded chunks.

For token-aware chunking, select hybrid
`tokenizer="sentence-transformers/all-MiniLM-L6-v2"` and leave `max_tokens`
out: chunks are cut to the model's 256 tokens less CLS and SEP. Its files come
with `scripts/fetch-models.sh --tokenizer`, the `tokenizer.json` being the one
pinned here. Or select `tokenizer="hf/1"`, point `tokenizer_path` at the pinned
file, and state `max_tokens=254`. The chunk counter includes headings and
excludes special tokens. It is guidance rather than an acceptance guarantee:
unsplittable content or an oversized heading trail can still exceed the model
limit, which the embedding tokenizer checks independently.

The `Health` RPC reports readiness. The server intentionally fails at startup if a required model is absent or the OCR sessions cannot initialize on the configured provider, instead of silently running CPU OCR. The same holds for the layout, table, and figure models: placement is strict, so a provider that will not build one of those graphs, or fails its first inference, stops startup with the provider's own error and a count in `grparse_ort_ep_fallbacks_total`; no model is ever rebuilt on CPU. On OpenVINO every session also sets ONNX Runtime's `session.disable_cpu_ep_fallback`, so a node the GPU plugin does not claim fails the build instead of running on CPU. The startup log prints one `gRParse model placement:` line per model, and `grparse_ort_sessions{model,requested,actual,device,name,pci,pin}` exports the same: `device` is what the configuration named, `name` and `pci` the device the native runtime reports the model was built on (empty for ONNX Runtime sessions). `grparse_model_runs_total{model}` counts each model's calls. The `GetServiceInfo` RPC reports the service name, build version, and the shared-shell UI advertisement (`UiInfo`: tab title, mount path, tooltip).

To stream a PDF with the supplied client, start the service and run:

```bash
docker compose up -d
./scripts/parse_pdf.sh /path/to/document.pdf
```

The helper invokes the compiled bidirectional-streaming client. It reads the
source and sends fixed-size chunks directly to gRPC; it does not base64-encode
the document or create temporary files.

### Encrypted documents

A password-protected PDF or Office document opens when the call carries its
password. Passwords travel in the call's initial metadata, never in the
request message: the message is what clients log, recapture and replay, and
the metadata is read once and goes nowhere else. That also makes one
convention serve every RPC, `StreamProcessDocument` included, since a
streaming call has its initial metadata before its first chunk.

| Metadata key | Carries |
|---|---|
| `document-password` | one printable-ASCII candidate per entry |
| `document-password-bin` | one candidate of any bytes (UTF-8 and the rest) per entry; gRPC base64-encodes it on the wire |

Either key may repeat. The plain key's candidates are tried before the
binary key's, each in the order sent; empty values are ignored; more than 16
candidates, or one over 1024 bytes, fails `INVALID_ARGUMENT`. A document that
opens without a password never uses them. Otherwise the PDF backend's
opening Probe tries each candidate until one opens the document and sends
that one on every later backend call, and an encrypted Office document goes
to grpc-libreoffice with the candidates on the same metadata keys. When none
opens it the call fails `INVALID_ARGUMENT` with the same
`LOAD_STATUS_PASSWORD_REQUIRED` token as before, saying how many candidates
were tried and never which. The server stores, configures and logs no
passwords; a deployment that puts a proxy in front of gRParse must keep its
access log from recording these two headers.

```python
stub.ConvertSource(request, metadata=[("document-password-bin", "s\u00e9same".encode())])
```

An encrypted PDF skips the pdf inspector's fast path (its contract takes a
single password and gives up page streaming with one), so it reads through
the PDF backend on the CV path, which still takes each page's embedded text
layer where it is good.

### OCR presets

`ocr_preset` resolves through a server-side registry with docling-serve's semantics (docling-jobkit's OCR registry, and docling-serve #723 for custom presets). `default` (also an unset or empty `ocr_preset`) is always present and resolves to `GRPARSE_DEFAULT_OCR_PRESET`, a built-in kind (`auto` unless set). The built-in kinds are the ones this server runs, `auto` and `rapidocr` (both RapidOCR with the installed PP-OCRv3 models); `GRPARSE_ALLOWED_OCR_PRESETS` narrows them, and names outside them drop out as upstream. `GRPARSE_CUSTOM_OCR_PRESETS` is an `OcrPresetRegistry` in protobuf text format, for example `presets { key: "chinese_doc" value { kind: OCR_ENGINE_KIND_RAPIDOCR lang: "ch" lang: "en" } }`; custom presets stay selectable whatever the allow list says. Each `OcrPresetSpec` must name an `OcrEngineKind`, and every `lang` must be one the installed models read (`en`, `english`, `ch`, `chinese`, `zh`); an unknown field (an engine option this server does not honour), a wrong type, a padded id or an unreadable language stops startup. A preset is a name and policy gate: it decides which ids a request may name and which kinds they map to, and selects no model. Both kinds run the one installed PP-OCRv3 set, which reads Chinese and English whatever a preset's `lang` or a request's `ocr_lang` names, so a preset's `lang` is checked at startup and has no further effect. `GRPARSE_ALLOWED_OCR_KINDS` limits the kinds a resolved preset may use, with `GRPARSE_DEFAULT_OCR_KIND` (default `auto`, and like `GRPARSE_DEFAULT_OCR_PRESET` it must be a kind this server runs, checked at startup) always allowed. Both list settings, `GRPARSE_ALLOWED_OCR_PRESETS` and `GRPARSE_ALLOWED_OCR_KINDS`, take a comma-separated list such as `rapidocr,auto`, or a `ServerSettingNameList` (parse_types.proto) in protobuf text format such as `names: "rapidocr" names: "auto"`; a value that starts with `[` (a JSON array) stops startup with a message showing the comma form. A name outside the registry, or a kind the allow list excludes, is `INVALID_ARGUMENT` with an `OptionRejection` on `ocr_preset` and `OPTION_REJECTION_REASON_NOT_ALLOWED` (message `ocr_preset '<name>' is not allowed. Allowed values: [...]`, as docling-serve words it); a custom preset of a kind this server cannot run (`easyocr`, `tesserocr`, `tesseract`, `ocrmac`) is `OPTION_REJECTION_REASON_NOT_IMPLEMENTED`. `scripts/test/ocr-presets-e2e-test.sh <image> <models-dir>` proves it against the server image.

### Result targets

`ConvertSource` takes an optional `Target` naming where the result goes besides the response body. Targets are additive delivery, never a replacement: a response that carries a `target_result` still carries its full `DocumentResponse`.

| Target | What it does |
|---|---|
| `inbody` (or unset) | the default: the response body alone |
| `zip` | returns the result bundle as a ZIP in `TargetResult.archive` |
| `s3` | writes the same bundle to an S3-compatible store and returns one `StoredObject` (key, ETag, size) per member |
| `azure_blob`, `google_cloud_storage`, `google_drive` | writes the same bundle to that store, one `StoredObject` per member (`store_id` is the Drive file id) |
| `plugin` | hands the bundle to a registered connector plugin |
| `repository` | saves the `Document` as a typed parser result, and `response.pb` beside it, in a document repository over gRPC (protomolt's `DocumentService`); an add-on, see [Repository target](#repository-target) |
| `put`, `presigned_url` | `UNIMPLEMENTED`, named in the status message |

The bundle is one canonical file set, identical whichever target delivers it:

| Member | Contents |
|---|---|
| `manifest.pb` | a `BundleManifest`, deterministically serialized: every member below with its SHA-256 and byte size, plus the generator and schema version. This is the index a program reads |
| `manifest.json` | the same message in protobuf's JSON mapping, for people; it is rendered from `manifest.pb`'s message and never says anything else |
| `document.pb` | the `Document`, deterministically serialized |
| `document.json` | the canonical JSON dialect of the same document, only when the request asked for that output format; it is the same bytes as `exports/canonical_json.json`. A request that asks for no canonical JSON gets `document.pb` alone |
| `response.pb` | a `ConvertDocumentResponse`, deterministically serialized: the conversion's `status`, `errors`, `chunks`, `structure_findings`, `confidence`, `text_offsets` and `option_notices`, `document.filename`, and `target_result.image_issues` |
| `exports/<name>.<ext>` | one file per output format the request asked for |
| `pages/page_NNNN.<ext>` | each page image the document embeds |
| `pictures/pic_NNNN.<ext>` | each picture image the document embeds |

`response.pb` is what a reader of the bucket has in place of the RPC response, so a `CONVERSION_STATUS_PARTIAL_SUCCESS` conversion and its error items read as partial there too. It does not repeat the document or the exports (they are the members above), and it carries no `processing_time`, `timings` or `profiling`, which would differ between two runs. A delivery that fails after the bundle is built is reported on the RPC response alone.

An image member's extension is what the bytes' own signature says, else what the document declares for the image (`ImageRef.mimetype`, or for a producer that still spells the bytes as a data URI, that URI's media type first), from a closed table: `png`, `jpg`, `tif`, `webp`, `gif`, `bmp`, `svg`, `jp2`, `emf`, `wmf`. An image neither names is written as `.bin`, never as a guessed `.png`. Every image the document carries that did not become a member of a known type is listed as a typed `BundleImageIssue` in `TargetResult.image_issues` and, identically, in `response.pb`: `BUNDLE_IMAGE_ISSUE_REASON_NOT_EMBEDDED` (the `uri` is a reference, not a `data:` URI; no member), `BUNDLE_IMAGE_ISSUE_REASON_UNDECODABLE` (the payload is not readable base64; no member) or `BUNDLE_IMAGE_ISSUE_REASON_UNKNOWN_TYPE` (the `.bin` member, with its `path`), each naming its `page_no` or `picture_index`. These do not change the conversion's `status`.

Determinism is the point here too: members are sorted by path, archive timestamps are fixed at the MS-DOS epoch, the compressor is held to one setting, and the manifest carries no clock in either form (`manifest.json` also no whitespace, and its keys sorted). The same conversion and the same requested formats produce a byte-identical archive on every machine and every run.

`S3Target` signs each PUT with AWS Signature V4 over libcurl; path style, no SDK, no ambient credential chain by default. The credentials come from the request, are never logged, and never appear in an error message. A request that omits both keys is rejected unless the deployment sets `GRPARSE_S3_AMBIENT_CREDENTIALS=1`; only then do the server's own `AWS_ACCESS_KEY_ID`/`AWS_SECRET_ACCESS_KEY` (and `AWS_SESSION_TOKEN`) sign for the caller's bucket, and only on an endpoint listed in `GRPARSE_S3_AMBIENT_ENDPOINTS` (comma-separated `host[:port]`, a scheme is allowed and ignored; unset lists none), so enable it only where every caller may write wherever that identity can on those endpoints. A session token is never sent over `http://` or with `verify_ssl: false`, and ambient credentials are never used over `http://`, with `verify_ssl: false`, or for an unlisted endpoint: such a target is refused as `INVALID_ARGUMENT`. An endpoint carrying userinfo, whitespace or a control character is refused the same way. `endpoint` may name any S3-compatible store (with or without a scheme, defaulting to https), and the region is read from the endpoint host (`s3.<region>`, `s3-<region>`, past a `dualstack` or `fips` qualifier) or defaults to `us-east-1`; `region` on the target overrides both. TLS peer and hostname verification is ON unless the request explicitly sets `verify_ssl: false` for a self-signed internal store; an absent field means verify. Uploads run on their own pool, sized by `GRPARSE_UPLOAD_WORKERS` (default 4) and `GRPARSE_UPLOAD_QUEUE` (default 32). A store that refuses an upload does not cost the caller the conversion: the response keeps its full `DocumentResponse`, the failure lands as an error item, the objects already written before the refusal are still listed in `target_result.objects` so the caller can clean up or retry, and the status reports partial success; only a misconfigured target itself (missing bucket, unusable endpoint) fails the RPC, as `INVALID_ARGUMENT`.

Security posture: the target's endpoint and credentials are caller-supplied, which makes `ConvertSource` an egress writer to wherever the caller points it. That is the intended shape for the trusted-internal deployments this server assumes (the same trust the request's source URLs already get); an internet-facing deployment must put an endpoint policy in front of this RPC or keep the target surface disabled.

### Repository target

`RepositoryTarget` saves a conversion in a document repository: the parts-based store behind protomolt's `ai.protomolt.proto.repo.v2.DocumentService`, over gRPC and in protobuf end to end. It is an add-on, not a dependency. A server with no repository configured builds, starts and parses exactly as before, opens no channel, and refuses the target by name before any fetch or conversion (`INVALID_ARGUMENT`, `OptionRejection` for `target.repository`, `OPTION_REJECTION_REASON_NOT_ALLOWED`); nothing falls back to another target.

| Setting | Meaning |
|---|---|
| `GRPARSE_REPOSITORY_TARGET` | `host:port` of the repository's gRPC listener. Unset or blank: no repository |
| `GRPARSE_REPOSITORY_API_TOKEN` | the credential sent as `api_token` call metadata; never logged, never in an error message. Unset sends none |
| `GRPARSE_REPOSITORY_TLS` | `1` or `true` dials with TLS against the system roots; unset, `0` or `false` dials plaintext, which is what the repository's stock listener speaks. The token then crosses the network in the clear, so keep a plaintext repository on a trusted network |
| `GRPARSE_REPOSITORY_TIMEOUT_SECONDS` | the deadline of each repository call, 1 to 86400, default 300 |

A value outside the table stops the server at startup. The startup log says whether a repository is configured and how it is dialled. A deployment that sets `GRPARSE_ALLOWED_TARGET_TYPES` must list `repository` there too.

The deployment says where the repository is and how the server authenticates; the request says which document the result is. `account_id`, `datasource_id` and `doc_id` name the intake address `(doc_id, datasource_id, account_id, "intake:<account_id>")`, and the save is attributed to that datasource as its intake writer. The request also says what it expects to find there, because the repository has no unconditional save and this server does not guess: `create: true` for a document that must not exist yet, or `revision: N` for the exact current revision of one that does.

The save stores two members of the result bundle, each with the bundle's own bytes, so they are identical to the same members in a ZIP or a bucket:

| Member | Where it is stored | Contents |
|---|---|---|
| `document.pb` | the document's parser result `grparse`: `parser_results["grparse"].document.shape`, an `Any` of `ai.pipestream.document.v1.Document` | the `Document`, typed. The repository decodes it, validates it and can read into it |
| `response.pb` | the blob `grparse:response.pb` of the document's blob bag, schema subject `ai/pipestream/parse/v1/parse_types.proto` | the `ConvertDocumentResponse` that says how the conversion went (status, errors, chunks, findings, confidence) |

Beside the `Document`, the parser result names the parser (`grparse`), this server's version, and the outcome: `PARSE_STATUS_OK` for a successful conversion, `PARTIAL` for a partial one and `FAILED` for a failed one, with the conversion's error messages as its error text when it is not OK. It records no parse time, so the same conversion is the same bytes and a repeated save replays. Nothing is copied out of the `Document` into the result's untyped fields.

A typed result needs a repository that has the `Document`'s schema, exactly as this server writes it. gRParse serves that descriptor over gRPC server reflection, and protomolt's repository reads it from there: name this server in its `DOCUMENT_PLATFORM_REFLECTED_SCHEMA_TARGETS` and it asks for the type on each save that carries one, so a `document.proto` change needs nothing copied and no restart on either side. A repository without the schema refuses the save (`REJECTED`, `rejection_raw` `REJECTION_REASON_SCHEMA_MISSING`), and one whose schema source is down answers `UNREACHABLE`; nothing is stored as an untyped file instead. The repository also bounds a typed part (64 MiB and one million values on protomolt's stock settings), and a `Document` beyond the bound is refused the same loud way.

The blob declares its length and SHA-256, which the repository verifies. The bundle's other members are not stored: page and picture images are already inside the `Document`, and exports return in the response body. The parser result is streamed as the document's `PARSED` part (`UploadDocument`), so it is not bound by a message limit; `response.pb` rides the same call, which makes the save one accession. Only a `response.pb` over 4 MiB takes a second accession, recorded under the operation id plus `/response`, that streams it onto the revision the first one committed.

A save onto an existing revision replaces what an earlier repository target wrote there (the parser result `grparse` and every blob whose id starts with `grparse:`, which includes the `grparse:document.pb` blob of servers before this layout) and keeps everything else as it is: every other blob, so another writer's source file is never dropped, and every other parser's result. The repository replaces a part whole, so the save reads the revision's blob list first and, when the revision has parser results, all of them, and sends the ones it keeps back. It writes no CORE content: the document's identity and metadata carry forward untouched.

Saves are idempotent by `operation_id`. A request may name one; otherwise it is derived from the address, the expectation and the SHA-256 of `document.pb` and of `response.pb`, so the same conversion saved twice to the same place replays the recorded outcome (`RepositorySave.replayed`) and sends no bytes.

`TargetResult.repository` carries the committed accession (address, revision, the revision it replaced, operation id, commit time) and `objects` lists the one blob, `response.pb`. A save that did not commit never reads as success: the conversion keeps its `DocumentResponse` and reports partial success with a `TARGET_UNAVAILABLE` error item, and `TargetResult.repository_failure` says why, typed: the reason (`UNREACHABLE`, `DEADLINE_EXCEEDED`, `NOT_AUTHORIZED`, `REVISION_CONFLICT` with the document's current revision, `OPERATION_REUSED`, `REJECTED` with the repository's own rejection reason, `RESOURCE_EXHAUSTED`, `NOT_FOUND`, `PROTOCOL`, `OTHER`), the repository's status code and message verbatim, and the operation id for an outcome lookup. A commit that names another operation or no revision is a `PROTOCOL` failure, not a save.

The contract is vendored byte-identical under `repository/` (the service file and the 17 files it imports) and pinned to its protomolt commit in `collectors/PINS.tsv`, so drift fails the `proto-contract` check.

`repository-target-test` runs the target against an in-process `DocumentService` built from the vendored contract, in every build. `repository-target-e2e-test` runs it against a real repository and reads everything back: the `Document` with a typed `GetDocument`, which must report it decoded with the `Document`'s schema, and `response.pb` with `ReadBlob`. Point `GRPARSE_E2E_REPOSITORY` at the repository's gRPC listener, `GRPARSE_E2E_REPOSITORY_API_TOKEN` at its token and `GRPARSE_E2E_REPOSITORY_ACCOUNT` at an account it knows (protomolt's `DOCUMENT_PLATFORM_SEED_ACCOUNT_ID`). The repository needs a schema source for the `Document` (a running gRParse named in protomolt's `DOCUMENT_PLATFORM_REFLECTED_SCHEMA_TARGETS`). It skips (77) without the first, and CI starts no repository, so it runs by hand.

### Storage sources and targets

Docling's Azure Blob, Google Cloud Storage and Google Drive coordinates are typed protobuf messages here, one per store, used by both the source and the target: `AzureBlobCoordinates` (`account_name`, `container`, `connection_string`, `blob_prefix`, `max_num_elements`), `GoogleCloudStorageCoordinates` (`bucket`, `key_prefix`, `max_num_elements`, `project`, the ten-field `GoogleCloudStorageServiceAccountKey`, and an optional `endpoint` for an emulator), and `GoogleDriveCoordinates` (`path_id`, `refresh_token`, the typed `GoogleDriveCredentials`, and an optional `api_endpoint`). Secrets (`connection_string`, `private_key`, `private_key_id`, `client_secret`, `refresh_token`) are marked `debug_redact` and never appear in a log or an error. Docling's `token_path` and `credentials_path` name files on the server and are deliberately absent.

A source resolves to exactly one document, because `ConvertSource` converts one: the prefix must name one object, or a folder holding exactly one (folder markers ending in `/` do not count); zero or several objects is `INVALID_ARGUMENT` naming the prefix field. A Drive source names one file by id; a folder (docling-serve takes those in batch only) or a native Google document with no bytes is `INVALID_ARGUMENT` naming `path_id`. A target writes the result bundle under the prefix with the same member paths the S3 target uses (a Drive target writes each member into the folder `path_id` names). Azure requests are signed with Shared Key from the connection string's `AccountKey` (API version 2021-08-06; `BlobEndpoint` is honored, `UseDevelopmentStorage` is refused because it names no endpoint); Cloud Storage uses the JSON API with a service-account JWT (RS256, signed with the BoringSSL the server already links) exchanged at the key's `token_uri`, and reaches a bucket anonymously only when an explicit `endpoint` says it is an emulator; Drive exchanges the refresh token at the credentials' `token_uri`. Every JSON body those services speak is read and written through typed messages (`src/storage/storage_wire.proto`). A store that cannot be reached is `UNAVAILABLE` for a source and a partial success with the written objects listed for a target, as for S3. `S3Source` reads the one object under `key_prefix` with ListObjectsV2 and GetObject, signed with SigV4 like the target, and takes credentials by the same rule (the request's pair, both or neither, else the opt-in ambient identity). `verify_ssl` is honoured: unset or true verifies the endpoint's certificate, and only an explicit false skips it. `HttpSource` fetches `url` (http or https only) with its `headers`, always verifying the certificate (Docling's `HttpSource` has no `verify_ssl`), follows up to 5 redirects that stay within http and https, each hop its own guarded request with the request's `headers` sent only to the origin `url` names (a hop to another origin goes without them), and stops at `GRPARSE_SOURCE_MAX_BYTES`. `headers` and both `secret_key` fields are `debug_redact`. A header name HTTP does not allow, one the client sets itself (`Host`, `Content-Length`, `Transfer-Encoding`, `Expect`, the hop-by-hop names) or a value holding a control character is `INVALID_ARGUMENT` naming the header. The filename comes from `Content-Disposition` (`filename*` before `filename`, directory parts dropped), else the last segment of the final URL, else `document`. A 4xx answer is `INVALID_ARGUMENT` on `sources[0].http.url`; a 5xx, a refused certificate, a redirect loop or an oversized body is `UNAVAILABLE`. Both sources make the server an egress reader to caller-chosen URLs, so they fetch under the network policy above: public addresses only unless `GRPARSE_STORAGE_ALLOW_PRIVATE_ENDPOINTS=1`, and a blocked address is `INVALID_ARGUMENT` on the url or the source. Narrow the kinds further with `GRPARSE_ALLOWED_SOURCE_TYPES`. `scripts/test/remote-sources-e2e-test.sh <build-dir|image>` proves both against RustFS over http and over https with a self-signed certificate, and against local http and self-signed https origins; `remote-sources-test`, which the in-build ctest runs, covers the fetch, redirect, header, limit, guard and SigV4 listing paths against loopback origins in process.

Plugins follow docling-serve's connector plugin design: `PluginSource` and `PluginTarget` carry a `kind` and a `google.protobuf.Any` config that must pack the protobuf message the plugin registered (`storage::register_connector_plugin` in `src/storage/connectors.h`); any other type is `INVALID_ARGUMENT` naming `config` with the packed type URL, and an unregistered kind is `UNKNOWN_VALUE`. The policy mirrors docling-serve's settings: `GRPARSE_ALLOWED_SOURCE_TYPES` and `GRPARSE_ALLOWED_TARGET_TYPES` (comma-separated kinds; unset allows the built-in kinds and no plugin) and `GRPARSE_ALLOW_EXTERNAL_PLUGINS=true`, without which no plugin kind is usable even when listed. A refused kind is `INVALID_ARGUMENT` with `OPTION_REJECTION_REASON_NOT_ALLOWED`, checked before any fetch or conversion.

Every endpoint a request names is fetched under one network policy (`src/storage/http_call.h`), the S3 target's uploads included. The peer is checked on the socket libcurl actually connected, before any byte of the request is sent: a loopback, private (RFC 1918, IPv6 unique local), link-local (cloud metadata at 169.254.169.254), CGNAT, multicast or reserved address is refused as `INVALID_ARGUMENT`, so a hostname that resolves inward is refused too, and redirects are never followed. `GRPARSE_STORAGE_ALLOW_PRIVATE_ENDPOINTS=1` lifts that for deployments whose stores are emulators or in-cluster services (RustFS, MinIO, Azurite), and it is also what lets a Google token endpoint be plain `http://`; without it a `token_uri` must be https, because it receives the private-key assertion or the client secret. Behind an HTTP proxy the check sees the proxy's address, so such a deployment sets the variable and enforces egress at the proxy. An endpoint with userinfo, a query or a fragment is refused, since the request path is appended to it. A downloaded document is capped at `GRPARSE_SOURCE_MAX_BYTES` (default 268435456, 256 MiB; past it the source fails `UNAVAILABLE`), every other reply (listings, metadata, tokens) at 16 MiB, and finding the single object under a prefix lists at most 1000 names. At most `GRPARSE_REMOTE_FETCH_CONCURRENCY` sources (default 4) fetch at once, and a fetched document is charged to `GRPARSE_MAX_INFLIGHT_BYTES` before it is parsed (see the in-flight budget under Page-streaming OCR).

`scripts/test/storage-connectors-e2e-test.sh <build-dir|image>` proves the connectors against fake-gcs-server, Azurite, RustFS (the S3 layout parity check) and a mock Google token endpoint and Drive API. Both scripts, and `scripts/test/chart-outputs-e2e-test.sh <build-dir|image> <grpc-enrich-image>`, take a build tree or an image built with `docker build -f Dockerfile.cpu --target e2e`, which carries the three test binaries on the runtime base; the GitHub `cpu-image` CI job builds that image and runs all three for every pull request to main, and a skip or an emulator that never comes up fails the job.

### Examples: browser demo and other-language clients

[`examples/`](examples/README.md) holds working consumers of the streaming
contract: a browser demo that paints each page event live (boxes, reading-order
text, tables, picture classes, barcodes) plus terminal clients in Python and
Go. The demo runs with the service in one command:

```bash
docker compose --profile demo up --build   # service on :50051, demo on :8080
```

The page ships a bundled two-page sample (digital text + table on page 1, a
scanned-style OCR page with a classified figure and a decodable QR code on
page 2), so one click exercises every feature with no document at hand, and
the full parse result downloads as JSON when the stream completes:

![The web demo after parsing the bundled sample: streaming stats, provenance boxes, table grid, figure classes, and the decoded QR payload](docs/images/web-demo.png)

### Runtime image

All three images (CUDA, CPU, OpenVINO) share one runtime-stage pattern: the
runtime stage is minimal-base compatible. It runs no package manager and no
ldconfig, ships its complete shared-library closure from the build stage
(`scripts/stage-runtime-closure.sh` walks `ldd` over the binaries and over
every library they dlopen: ONNX Runtime's providers, cuDNN, the OpenVINO
plugins, the Intel NEO compute runtime), copies the pinned fonts and the
prebuilt fontconfig cache, runs as the numeric non-root user 65532, and asks
the base only for glibc, plus the accelerator's own runtime libraries where
there is one. `LD_LIBRARY_PATH=/usr/local/lib` stands in for ldconfig. Each
Dockerfile exposes the base through a `GRPARSE_RUNTIME_IMAGE` build arg:

| Image | Build stage | Default runtime base | Base requirement |
|---|---|---|---|
| `Dockerfile` (CUDA) | `nvidia/cuda:13.3.1-devel-ubuntu26.04` | `nvidia/cuda:13.3.1-runtime-ubuntu26.04` | CUDA 13 runtime libraries, glibc >= 2.43 (ubuntu 26.04) |
| `Dockerfile.cpu` | `ubuntu:26.04` | `ubuntu:26.04` | glibc >= 2.43 |
| `Dockerfile.openvino` | `ubuntu:26.04` | `ubuntu:26.04` | x86_64, glibc >= 2.43 |

```bash
docker build --build-arg GRPARSE_RUNTIME_IMAGE=docker.io/<org>/dhi-nvidia-cuda:<tag> .
docker build -f Dockerfile.cpu --build-arg GRPARSE_RUNTIME_IMAGE=<hardened base with glibc >= 2.43> .
```

None of the defaults is a Docker Hardened Image yet, and the reason is
glibc: dhi.io publishes Debian 13 (`debian-base:trixie-debian13`, glibc
2.41) and no ubuntu or gcc image, a binary built on ubuntu 26.04 (glibc
2.43) does not load there, and building on Debian 13's own toolchain fails
because its gcc 14 libstdc++ lacks the C++23 `{:?}` format spec the sources
use. The OpenVINO image has a second blocker: Debian 13 has no Intel NEO
packages to stage the GPU compute runtime from. So all three keep a plain
distribution base by default while the runtime stages already meet the
hardened contract (no package manager, no ldconfig, non-root); a hardened
base with glibc 2.43 or newer (or a Debian 14 base once dhi.io has one)
drops in through the build arg. The CUDA image's base must also match the
build stage's CUDA major (13).

Running as 65532 means the models mount only has to be world-readable, and
anything the server is meant to write (the OpenVINO kernel cache, see
below) has to be writable by that uid. `scripts/smoke-test.sh` gates every
image on the closure resolving inside the image, the server reaching its
own `main`, and the image's user being 65532; it asks the dynamic loader
directly, so it needs no shell in the image. The compose files run the
container read-only with a tmpfs `/tmp`, all capabilities dropped, and
privilege escalation disabled.

## Page-streaming OCR

`ai.pipestream.parse.v1.ParseStreamingService/StreamProcessDocument` accepts a
stream of `DocumentChunk` messages. Send the same `document_id`, filename, and
content type with the chunks, then set `complete = true` on the last one. The
server accepts any format the collector routing does (below), up to 500 MiB.
`collectors`
values validate like the unary options: an unknown value fails the stream
with `INVALID_ARGUMENT` naming it. The chunk fields
`do_ocr`, `force_ocr`, and `render_scale` carry the same recognition mode and
rasterization scale as the unary options, each resolved from the first chunk
that sets it (the same doctrine as `collectors`); an invalid value fails the
stream with `INVALID_ARGUMENT` naming the offender.
`DocumentChunk.options` carries the same `ConvertDocumentOptions` the unary
`ConvertSource` accepts, taken from the first chunk that sets it. Fields the
stream has no surface for (`to_formats`, the chunking options) fail with
`INVALID_ARGUMENT` naming the field. Setting an option both as a chunk
scalar and inside `options` on any chunk fails naming both fields. The
scalars stay for existing clients.

A client that knows the upload's size sets `total_bytes` on the first chunk
(at the latest on a chunk before any data; later chunks may repeat it
unchanged). The server then reserves the buffer once, checks the size
against the 500 MiB limit and the `GRPARSE_MAX_INFLIGHT_BYTES` budget before
it accepts any data (both refusals are `RESOURCE_EXHAUSTED`, the same
statuses the per-chunk checks return), and charges the budget once instead
of chunk by chunk. The chunks' data must then add up to exactly
`total_bytes`: more, or a complete chunk short of it, fails the stream with
`INVALID_ARGUMENT` naming `total_bytes`, and so does zero. Without it the
checks run per chunk as before. `grparse-stream-client` sets it from the
file's size. Either way the server hashes each chunk as it arrives (the
origin's `binary_hash`, and for a PDF the SHA-256 its backend handshake
addresses the document by), so neither costs another pass over the upload
once it ends. A PDF routed through the pdf inspector whose info event
recommends OCR for the whole document starts the CV run at that event,
while the inspector's stream still drains, instead of after its trailer. A
stream with `force_ocr = true` starts it at once, before the inspector has
said anything.

The CV pipeline emits one `DocumentStreamEvent.page` per page in page-number
order. Each other collector's finished document arrives as page events
projected from it, interleaved with the CV pages, and then whole as one
`DocumentStreamEvent.collector_document`. The stream ends with one
`DocumentStreamEvent.complete`. A page event contains the supplied
`PageItem` and the page's supplied `BaseTextItem` records. `TextOffset` carries
append-only UTF offsets, source type, and OCR confidence when available. The original
`Document` shape is unchanged: this is only a transport envelope for
incremental delivery.

Page events are deltas a client can fold back into the `Document`: each item
sits at the arena index its `self_ref` names, `body_order` gives the page's
body items, and `groups` carries each list or section group on the page of
its first item. Pages go out before anything whole-document runs, so the
stream follows them with one `DocumentStreamEvent.repair` when the repair
pass (running headers and footers demoted, page-split paragraphs rejoined)
or, for CV pages, the list grouping changed something: the refs it renamed,
the items it changed, the arena sizes, and the new top-level children. Fold
the pages, apply the complete event's `section_header_levels`, then apply
the repair event, and the result equals the collector document (for CV
pages, what the unary path returns); `DocumentRepairDelta` in
`parse_stream.proto` gives the exact rules. A client that rebuilds from the
pages can set `slim_collector_documents` on the first chunk, and each
collector document whose pages streamed then omits the arenas, page map
and children the pages already carried.

To compute the repair event the server folds every page it streams, a
second copy of the document's items held until the stream ends. A client
that does not fold pages (one that indexes them as they arrive and reads
the collector document for the tree) sets `repair_delta = false` on the
first chunk: the server then keeps no fold, sends no repair event, and
sets `repair_delta_omitted` on the complete event. The page events,
collector documents and `section_header_levels` are unchanged, so pages
that streamed before the whole-document passes stay unrepaired; combined
with `slim_collector_documents`, nothing on the stream carries the
repaired items. Unset or `true` keeps the repair event. A stream that
asks for `structure_validation` keeps the fold either way, since the fold
is the document the check reads; `repair_delta = false` then only drops
the repair event.

A PDF the CV path reads, because the inspector classifies it for that or
because the request says `force_ocr`, has no collector document, so the
complete event carries what `ConvertSource` puts on that Document from the
inspector's read: `source_meta` (title, authors, dates, language) and, last
in `typed_warnings`, the route's `WARNING_CODE_ROUTED_TO_CV` statement. The
links and page labels are on the page events, or on the repair event for
pages that went out before the inspector had answered, which is the rule
when the CV run did not wait for it. The outline, the attachments and the
named anchors have no event on such a stream; `ConvertSource` returns them.

The AcroForm widgets of a PDF reach a stream as they reach `ConvertSource`:
the same PDF backend (`GRPARSE_PDF_BACKEND`) is asked for them and the same
field items come back, on the repair event (`DocumentRepairDelta.
field_regions` and `field_items`, with the key and value texts in `texts`
and the regions in `body_children`) and, on the inspector's fast path, in
the PDF collector document as well. A widget read that fails is a typed
`WARNING_CODE_FORM_FIELDS_UNREADABLE` on the complete event.

The enrichment leg (`GRPARSE_ENRICH_TARGET`) runs on a stream as well, with
the jobs `ConvertSource` runs under default options (the tables of raster
charts): on each collector document before its events go out, and on the CV
path's pages once they are all recognized, where the chart's table reaches
the client as the changed picture on the repair event. What the leg could
not add it says on the complete event, in the words the unary Document
carries. The picture, code and formula annotations are `ConvertSource`
request options, and a stream has none.

`DocumentComplete.omitted_steps` names a step only when the stream had no
event to carry what it adds, so neither service was asked for nobody:
`repair_delta = false` on a document whose pages the CV path produced, or
`repair_delta = false` together with `slim_collector_documents`. A reader
can then tell that field items or chart tables are absent because of what
the request turned off, not because of the document. Links and page labels
that came after their pages had gone out, with `repair_delta = false`, are
named there as well.

Each outbound event and its nested protobuf messages are allocated in a
short-lived `google::protobuf::Arena`. The arena stays alive until the
asynchronous gRPC write completes. Protobuf Arena does not own OpenCV or ONNX Runtime buffers;
those libraries release their own in-memory buffers at the page boundary. The
server never writes input documents, rendered pages, OCR intermediates, or
results to disk. It only reads the installed binaries and OCR model files. The
server has globally bounded document, render, inference, and assembly queues.
RapidOCR inference workers never perform gRPC writes. A stream that does not
consume events stops returning page credits to the scheduler, so that document
cannot advance beyond its configured page window. Other admitted documents can
continue through the global queues, and a stalled document keeps its scheduler
state until the client's credits return or the stream ends. The reactor's
in-flight write buffer is sized from `GRPARSE_PAGE_WINDOW`, so raising the page
window raises both bounds together.

**Memory.** The images set `MALLOC_ARENA_MAX=2`. By default glibc opens
up to eight heaps per core for its threads, and each heap retains what its
largest document needed, so the server's memory climbs for thousands of documents.
Over the same 1,810 documents the peak was 8.1 GB with the default and
3.4 GB with this limit, at the same output and CPU time. Set it when you run
the binary outside the images.

The server has two CUDA RapidOCR sessions by default. Tune concurrency and
queue memory with `GRPARSE_PAGE_WORKERS`, `GRPARSE_RENDER_WORKERS`,
`GRPARSE_ASSEMBLY_WORKERS`, `GRPARSE_DOCUMENT_QUEUE`, `GRPARSE_RENDER_QUEUE`,
`GRPARSE_INFERENCE_QUEUE`, `GRPARSE_ASSEMBLY_QUEUE`, `GRPARSE_PAGE_WINDOW`,
and `GRPARSE_MAX_ACTIVE_DOCUMENTS`. `GRPARSE_MAX_IMAGE_PIXELS` (default
200000000) caps one PNG, JPEG, or TIFF page's pixel count, checked against
the image header before decode; a multi-page TIFF reads as one page per
image. `GRPARSE_FORM_KEYING_MAX_PAGE_WIDGETS` (default 10000, max `INT_MAX`),
`GRPARSE_FORM_KEYING_MAX_PAGE_WORDS` (default 100000, max `INT_MAX`),
`GRPARSE_FORM_KEYING_MAX_PAGE_PAIRS` (widgets x words, 100000000) and
`GRPARSE_FORM_KEYING_MAX_PAGE_SEGMENTS` (painted path segments, default 2000000,
max `INT_MAX / 2`) bound the PDF pages the `GEOMETRIC` form field keying reads:
a page past one keeps its fields without keys and says so in a warning
(`src/form_keying_limits.h`; a malformed or out-of-range value stops startup). `GRPARSE_INTRA_OP_THREADS` caps how many threads
one pooled ONNX Runtime session uses inside a single operator; it defaults to
cores divided by `GRPARSE_PAGE_WORKERS`, because ONNX Runtime's own default is
every core per session and a pool of those is oversubscribed by exactly the
worker count - on a small machine that costs more than the extra worker earns.
The shared layout session is exempt and takes all cores, since there is only
one of it. Select the NVIDIA device with
`GRPARSE_CUDA_DEVICE`. `GRPARSE_ORT_EP` picks where the image models run:
`cuda` (default, fails startup if CUDA cannot initialize; in the CUDA image
this is native TensorRT, not an ONNX Runtime provider, see "NVIDIA GPUs
(TensorRT)" below; on ONNX Runtime CUDA builds `GRPARSE_CUDA_CONV_SEARCH`
selects cuDNN convolution search: `heuristic` (default), `exhaustive`, or
`default`, rejected at startup if malformed), `openvino` (Intel GPU/CPU/NPU through the OpenVINO
build, see below) or `cpu` (explicit CPU inference on ONNX Runtime). `auto`
fails startup by name: it used to start on the CPU when a GPU failed to
initialize. The `gRParse listening on` line names the runtimes the models
were built on (for example `TensorRT`, or `LevelZero, OpenVINO`), read from
the same placement list as the `gRParse model placement` lines. `GRPARSE_OCR_BATCH` (1 to 256) sets how many line
crops the angle classifier and recognizer take per call: 16 under CUDA and
where the OCR nets run natively through Level Zero (the Intel image on a GPU
device), 1 under CPU (where padding costs more than batching saves) and on
the OpenVINO provider (whose GPU plugin compiles kernels for every new input
shape). On Level Zero the angle classifier takes 256 crops per call unless
`GRPARSE_OCR_BATCH` is set: all of them are resized to one size, so batching
changes no result. A recognizer batch does change a little: on the 96
acm-table documents 297 of 39,313 text items read differently at 16 than at
1, on the CPU provider as on a GPU.
Crops are sorted by width before batching, and each batch is padded to its
widest crop; 1 reads one crop per call. Requesting a provider the linked ONNX Runtime does not
offer fails with the list that is actually available. An OCR session that
throws during inference is destroyed and rebuilt on next use instead of
staying in the pool poisoned. Optional RapidOCR detect knobs:
`GRPARSE_OCR_PADDING`, `GRPARSE_OCR_MAX_SIDE`, `GRPARSE_OCR_BOX_SCORE`,
`GRPARSE_OCR_BOX_THRESH`, `GRPARSE_OCR_UNCLIP`, and the low-score rescue
`GRPARSE_OCR_RESCUE_BOX_SCORE` (default 0.5) with `GRPARSE_OCR_RESCUE_CONFIDENCE`
(default 0.9): a box scoring under `GRPARSE_OCR_BOX_SCORE` (0.6) but at least the
rescue score is kept when its mean character score reaches the rescue confidence,
which brings back underlined lines without the noise a lower box score lets in.
A PDF's text layer can draw characters that have no Unicode text. When the PDF
backend lists them, gRParse reads only those places from the page's pixels and
keeps the rest of the text layer. `GRPARSE_UNMAPPED_PAGE_OCR_SHARE` (default 0.1)
is the share of a page's characters above which the whole page is recognized
instead, and `GRPARSE_UNMAPPED_MIN_CONFIDENCE` (default 0.9) is the mean character
confidence a read needs. A character that stays unread is counted in a warning on
its page. When the pdf inspector finds a broken font encoding, a page of that
document keeps its text layer only if its words still read as language and it is
under that share; the other pages are recognized. These are read and range-checked
once at startup: a malformed or out-of-range value fails the server immediately
rather than being silently ignored per page. gRPC memory, thread,
and stream limits use `GRPARSE_GRPC_MEMORY_MIB`, `GRPARSE_GRPC_MAX_THREADS`,
and `GRPARSE_MAX_CONCURRENT_STREAMS`. Those bound transport buffers and calls,
not the documents behind them, so `GRPARSE_MAX_INFLIGHT_BYTES` (default 4 GiB,
printed at startup) caps the document bytes every parse holds at once across
the process: a unary call is charged on admission for its request message
plus the copy its base64 source decodes to (the chunk RPCs also for the
sources they copy into the parse), a stream each chunk as it arrives (or
its declared `total_bytes` once, up front), and a
call that would pass the cap is refused with `RESOURCE_EXHAUSTED`. A remote
source (S3, HTTP, Azure Blob, Cloud Storage, Drive, a plugin) is a small
request whose document is only known once fetched, so the parse charges the
fetched copy the moment the fetch returns: its base64 copy plus the bytes
it decodes to, about 2.3 times the document, held until the call is done.
A fetched copy the cap has no room for fails the call with
`RESOURCE_EXHAUSTED` before anything parses it. While a fetch runs, its body
and base64 copy (up to `GRPARSE_SOURCE_MAX_BYTES` and a third more) are not
yet charged; `GRPARSE_REMOTE_FETCH_CONCURRENCY` (default 4, 1 to 1024,
printed at startup) bounds how many fetches run at once, so at most that
many times about 2.3 x `GRPARSE_SOURCE_MAX_BYTES` sits outside the cap. A
remote source waits on its unary worker for a free slot, and gives up with
`CANCELLED` (the client sees its own deadline) once its call is cancelled
or its deadline passes. Slots are not handed out in arrival order. The wait
parks that worker: with the defaults, while four slow fetches hold the
slots (a fetch may hold one for up to 300 seconds, the transfer timeout),
each further remote request parks one of the sixteen
`GRPARSE_UNARY_WORKERS`, up to all twelve that are left, and inline uploads
then queue behind them in `GRPARSE_UNARY_QUEUE`. Keep the slot count well
under the worker count, so that inline uploads always find a worker, and
raise both together for a remote-heavy load; the memory bound above is what
the slot count costs. The merged Document a parse builds is not charged.

A unary call returns the whole conversion in one message: the Document, every
requested export and the chunks. `GRPARSE_MAX_RESPONSE_BYTES` (default 520 MiB,
the size the server accepts itself, printed at startup) caps that message; a
conversion whose response would be larger is refused with `RESOURCE_EXHAUSTED`
naming both sizes, once the parse is complete and before anything is sent,
and the status points at `StreamProcessDocument`, which delivers the same
conversion as a sequence of messages. A 20 MB CSV once produced a 770 MB
unary response, which no client could receive.

Every RPC is served on gRPC's callback API. A unary conversion blocks for as
long as the document takes, so it never runs on the thread that reacted to the
call: it is handed to a pool sized by `GRPARSE_UNARY_WORKERS` (default 16) and
finished from there, which is what keeps a slow parse from pinning an
event-manager thread. `GRPARSE_UNARY_QUEUE` (default 64) bounds the conversions
waiting for a free worker; past it a conversion is refused with
`RESOURCE_EXHAUSTED` rather than queued behind its own deadline. A worker
spends nearly all its life waiting on the page scheduler or on a collector, so
both numbers bound concurrent conversions rather than CPU use.

`StreamProcessDocument` has bounds of its own. `GRPARSE_MAX_ACTIVE_STREAMS`
(default 64, 1 to 4096) caps the streams open at once across the whole
server, where `GRPARSE_MAX_CONCURRENT_STREAMS` is a per-connection HTTP/2
setting; one more stream finishes `RESOURCE_EXHAUSTED` naming the variable
before it reads a chunk. A stream's slot is returned before its final status
is sent, so a client that has seen its stream end can open the next at once.
Each admitted stream's plan and every collector leg
it starts run on a pool sized by `GRPARSE_STREAM_WORKERS` (default 64) with
`GRPARSE_STREAM_QUEUE` (default 256) waiting tasks, instead of a thread of
their own; a leg the full queue refuses fails that collector with a capacity
failure on the complete event while the other collectors' output still
arrives. Size the pool at or above the stream cap times the usual leg count
(two for a workbook with its calamine leg), or streams queue behind each
other's legs. A stream that ends early (a client cancel, a client that
stopped reading, a failed finish) cancels every outbound call its legs have
open at that moment, rather than each leg noticing on its own poll.

When the layout model is present (see
[models/README.md](models/README.md)), every page also runs layout detection
on the configured execution provider. `GRPARSE_LAYOUT_MODEL=heron|picodet`
picks the detector: `heron` (the default, `models/layout_heron.onnx`) predicts
seventeen labels, `picodet` (`models/layout_publaynet.onnx`) the legacy five.
Both decoders are compiled in; the choice is made once at startup.

Text lines inside a labelled region take that region's label, so headings,
list items, captions, footnotes, formulas, code, document indexes,
checkboxes, forms, and key-value regions all reach the `Document` with their
own `DocItemLabel` instead of collapsing into plain text. Running headers and
footers land on the furniture content layer under `#/furniture` rather than
in the body. Table and picture regions are additionally emitted as
`TableItem`/`PictureItem` entries with provenance boxes so downstream table
and picture extraction have crops to work from.

Text streams in reading order: a recursive XY-cut over layout regions (or the
lines themselves when no model is present) splits pages at the widest
whitespace gap, so multi-column pages read column by column instead of
interleaving rows, and UTF offsets follow that order. A unit sits where its
lines are, not where the detector drew its box, and a vertical gap only
counts as a column gutter when the two sides run beside each other: a
signature block's "Signed:" / "Dated:" labels with the signer's name in the
whitespace between them, or a case number beside a caption's party list,
read row by row. Tables and pictures anchor into that order: before the
lines they own, else before the first block of their own column that starts
below them, else (when nothing runs beside them) before the first block
below their top edge anywhere on the page, else after their column. Control layout with
`GRPARSE_LAYOUT=on|off`. `on`, the default, requires the selected model's
file: when it is missing, startup stops with a message naming the setting and
the path it looked at. `off` is the only way to run without layout, and
`auto` (the default before #410, which ran without the pass when the file was
missing) is refused at startup. Full-digital pages are still rasterized when
layout is active, but continue to skip OCR.

A deployment that runs with a pass off says so on every document that pass
would have worked on, once per document, as a typed `Document.warnings` entry
under source `grparse-cv` (on the page stream, in
`DocumentComplete.typed_warnings`): `WARNING_CODE_LAYOUT_PASS_DISABLED` on
every document the CV path reads, `WARNING_CODE_TABLE_STRUCTURE_PASS_DISABLED`
when the document holds a table, `WARNING_CODE_FIGURE_CLASSIFICATION_PASS_DISABLED`
when it holds a picture. A request that sets `do_table_structure` or
`do_picture_classification` to `true` while that pass is off is turned down
with `INVALID_ARGUMENT` and an `OptionRejection`
(`OPTION_REJECTION_REASON_NOT_IMPLEMENTED`); unset takes the document without
the pass, with the warning, and `false` asks for nothing. The `Health` RPC
reports each pass as a component (`layout`, `table-structure`,
`figure-classifier`) in state `LOADED` or `DISABLED`. `GRPARSE_LAYOUT=off`
takes the regions away from the other two passes, so they are off with it
when their own setting is unset; setting one of them to `on` beside it stops
startup.

The layout model loads once into a single ONNX Runtime session that every
inference worker shares, rather than one session per worker: `Run` is
thread-safe and the decoders hold no state between calls, so pooling only
bought another full copy of the weights.

Every `TableItem` additionally carries cell structure in `data`. With table
structure on (`GRPARSE_TABLE_STRUCTURE=on|off`, same contract as layout:
`on` is the default and needs `models/slanet_plus.onnx`), SLANet-plus runs on
each detected table crop and
supplies the real grid: cell spans, `<thead>` rows as `column_header`, and
model cell boxes, with text lines bound to cells by box center. A page's
table crops run as one batched device call when the loaded graph has a free
batch dimension, capped at `GRPARSE_OCR_BATCH`. On a page with a digital
text layer, layout starts beside OCR; layerless pages keep layout after
orientation recovery, which may rotate the raster. A table
that a PDF draws with rules is read from the rules instead
(`include/grparse/ruled_table.h`): the page source asks the PDF backend for
the page's painted paths with its text, and where the straight rules inside
a table region form a grid, the cells are the printed ones, a rule that
stops short leaving a spanning cell and a side without a rule closing at
the region's box. Rules that only frame groups of rows or columns (a table
ruled around its header and frame, with the rows set apart by white space)
do not draw the grid: when the model's cells show several rows or columns
with text across them inside one ruled band, or a ruled column keeps a clear
gutter between text on both sides, the model's cells stay. Rasters, scans
and backends that read no paths have no rules, and nothing changes for
them. With it off
(or for a request that sets `do_table_structure` to `false`), a geometry
fallback clusters the table's text lines into row bands by
vertical overlap and columns by merging horizontal spans (a gap wider than
about half the median line height counts as a column gutter) with unit spans
and no header flags. Both paths give `num_rows`/`num_cols`, a rectangular
`grid`, and per-cell text with bounding boxes. Table interior text still
streams as ordinary `TEXT` items too, so UTF offsets stay contiguous for
clients that ignore tables.

With figure classes on (`GRPARSE_FIGURE_CLASSES=on|off`, same contract: `on`
is the default and needs `models/figure_classifier.onnx`), each picture crop
also runs the MIT-licensed
figure classifier (EfficientNet-B0, 26 classes such as bar_chart, qr_code,
signature, photograph, engineering_drawing, scatter_plot) and every
`PictureItem` carries a `classification` annotation with the full sorted
class distribution, which is what downstream policy hooks (signature routing,
barcode triggers, icon filtering) key on. The stream never blocks on
classification: a page's picture crops run as one batched device call
inside the inference stage, capped at `GRPARSE_OCR_BATCH`.

Barcode and QR payloads decode without any model: ZXing is compiled in.
By default (`GRPARSE_BARCODES=auto`) a picture crop is decoded when the
classifier's top class is `bar_code` or `qr_code`; `on` decodes every picture
crop (needs only layout, no classifier); `off` disables it. Each decoded
payload rides on the `PictureItem` as one typed `barcode` annotation
(`BarcodeAnnotation`) holding `format` (the ZXing symbology name, for
example `QRCode` or `Code128`), `value`, and `provenance`; the legacy
`misc` annotation with a `kind: "barcode"` struct is no longer written. The
canonical JSON export projects the typed arm into `pipestream__barcodes`.
Decoding is pure CPU in the assembly stage, after inference has cloned the
picture crops and released the page raster.

With `GRPARSE_PICTURE_IMAGES=on` (default off) each picture region's pixels
are cropped from the page raster in the inference stage, then PNG-encoded
in assembly and attached to its `PictureItem` as `image/png` bytes
(`ImageRef.data`) with the pixel size. Inference clones the crops and
releases the raster before encode starts, so no full page outlives its
device work. Leave it off for figure-heavy corpora where embedded images
would inflate every page event; picture bounding boxes are always present
either way.

With `GRPARSE_PAGE_IMAGES=on` (default off) every page event additionally
carries a downscaled PNG preview of the page raster on its `PageItem`, so
clients can paint provenance boxes over the real page (the web demo does
exactly this). Inference clones the downscaled preview and releases the
raster; assembly encodes the PNG. Full-digital pages are rasterized for it
even when layout is off. The
preview's pixel size rides its `ImageRef`; the page size stays in the
page's own coordinate space (PDF points for digital pages), same aspect
ratio.

### Source streams (`StreamDocument`)

`ParseStreamingService/StreamDocument` is the source-based entry to the same
service: it takes a `ConvertDocumentRequest` (inline, HTTP or storage
sources, the unary options) and answers with a server stream of
`StreamDocumentResponse` envelopes. Each source is fetched and parsed
exactly as `ConvertSource` parses it (the same remote fetch slots,
in-flight budget, collectors, merge and repair), one source after another
on a pool sized like the unary one (`GRPARSE_UNARY_WORKERS`,
`GRPARSE_UNARY_QUEUE`). The stream is `status` `PHASE_QUEUED`, then
`PHASE_STARTED`; per source in request order a `PHASE_PROCESSING` status,
then either a `PHASE_EXPORTING` status, the merged `final_document`, its
`source_outputs` and a successful `source_result`, or an `error` (typed
`code` and `failure`) and a failed `source_result`, after which the next
source runs; and last `PHASE_COMPLETED` when any source converted, else
`PHASE_FAILED`. The call then finishes OK. `source_outputs`
(`StreamSourceOutputs`) carries the rest of the conversion as
`ConvertDocumentResponse` does for the same request, filled by the same
code: the `exports` `to_formats` asked for, the `chunks` and what they
left out (`chunk_omissions`), the
`structure_findings`, the `confidence` and the `text_offsets`. It is sent
for every converted source, so an empty field means the conversion
produced nothing for it. A source whose outputs fail to render, or whose
`final_document` or `source_outputs` is past the message limit, fails as a
whole. Every `source_result` types how its source ended in `status`, with
the `ConversionStatus` the unary response uses: `SUCCESS`,
`PARTIAL_SUCCESS` when a collector failed while another produced the
Document, or when a time limit cut part of the work short (a form read, an
email's HTML bodies, an EPUB's chapters, a workbook's sheets, page images or
crops: what finished is kept and the error names the limit), or `FAILURE`. A partial conversion lists each failed collector in
`collector_failures` (its `Collector`, error and `FailureCategory`, the
classification the unary `ErrorItem` carries). `success` says only that a
Document was produced, so it is true for a partial conversion too, and
`error_message` repeats the typed fields as one line for older readers.
Every
envelope echoes `request_id` and carries `sequence_number`, counting from 1
with no gaps, and `timestamp_ms`; source-scoped envelopes set
`source_index`. The `part` arm is not sent: what streams is each source's
result, not its pages (`StreamProcessDocument` streams pages). A request
with no source, a `target` to deliver to (a typed `OptionRejection` on
`target`: the stream has no envelope for a delivery result), invalid
options, or no room in the budget or the pool is refused with its status
and no envelope; a client that cancels or stops reading ends the call
`CANCELLED`. The server writes one source's envelopes before it parses the
next, so a slow reader holds at most one finished `Document` and its
outputs.

## Collector scatter-gather

gRParse is the coordinator of a set of parser collectors. Two of them parse
in process and need no configuration at all: the CV path above
(`COLLECTOR_GRPARSE_CV`) and the wiki storage handler
(`COLLECTOR_CONFLUENCE`). The rest are remote services, each configured with
a `GRPARSE_<NAME>_TARGET=<host:port>` environment variable and left
unconfigured otherwise:

| Collector | Target env | Routed by default for |
|---|---|---|
| `COLLECTOR_LIBREOFFICE` | `GRPARSE_LIBREOFFICE_TARGET` | office formats (doc/x, xls/x, ppt/x, odf, rtf, csv, ...). The only collector for word processing and presentation formats: when its leg fails, the request fails with that leg's status (unary) or ends the stream with it (streaming), the message naming `libreoffice` and the cause. On workbooks libreoffice gives the document its shape (sheet groups, charts, pictures, metadata) and the calamine leg below gives the sheet tables their cells; with libreoffice down, calamine's reading is the whole body |
| `COLLECTOR_CALAMINE` | `GRPARSE_CALAMINE_TARGET` | the cell reader for workbooks: a routed workbook plan (xls/xlsx/xlsm/xlsb/ods, never CSV) runs a calamine leg beside libreoffice when configured, and calamine's cells replace libreoffice's in every sheet table (`src/workbook_cells.cpp`). One bidirectional `ParseWorkbook` stream uploads the bytes and streams every sheet back with no handle left on the server; each sheet folds client-side into a sheet group holding one `TableItem` cut to the sheet's used range (`TableData.origin` says where grid cell (0, 0) sits in the sheet, unset at A1), with the merged areas the range header lists (XLS, XLSX) spanned and the header band marked. A server that answers `UNIMPLEMENTED` gets the older handle path (`OpenWorkbook`/`StreamWorksheetRange`/`CloseWorkbook`, the handle closed on every path), recorded as `CollectorProtocol::kLegacyFallback` on the outcome and as a warning |
| `COLLECTOR_ASR` | `GRPARSE_ASR_TARGET` (+ optional `GRPARSE_ASR_MODEL` fallback) | audio and video; a request-level ASR model or preset takes precedence over the deployment fallback. Unsupported selectors return an explicit error from grpc-asr. `AsrPipelineOptions.audio_events`, `speaker_embeddings`, `language_id`, `audio_embeddings` and `audio_captions` (grpc-asr's own option messages, forwarded as they are) each ask for one of the audio models grpc-asr runs beside the transcript; what the model heard arrives on grpc-asr's typed stream and gRParse folds it onto the Document as `media.sound_events`, `media.speaker_embeddings`, `media.spoken_languages`, `media.audio_embeddings` and `media.audio_captions` (`src/collectors/asr_audio_fold.cpp`), one entry per model with its summary and every window. A model the server has not loaded fails the leg with grpc-asr's message, and a trailer whose window count is not the number of windows that arrived is a `WARNING_CODE_COLLECTOR_COUNT_MISMATCH` |
| `COLLECTOR_EMAIL` | `GRPARSE_EMAIL_TARGET` (+ `GRPARSE_MARKUP_TARGET` for HTML bodies) | `.eml`, `.msg`, `message/rfc822`. The email fold maps `text/plain` bodies only; for a message with no plain body gRParse dials the markup collector with each HTML body part and folds its items into the message body ahead of the attachment list. Without a markup target such a message has no body text and a warning names the variable. Attachments are listed by name; their content is not parsed |
| `COLLECTOR_XML` | `GRPARSE_XML_TARGET` | `.xml`, `.nxml`, `.xbrl`, `application/xml`, `text/xml` (never the `+xml` suffix family), plus the archive forms `.dclx` and `.tar.gz` (METS/GBS) |
| `COLLECTOR_UNLIMITED_OCR` | `GRPARSE_UNLIMITED_OCR_TARGET` | explicit selection only for whole PDFs and raster images. Requires grpc-unlimited-ocr (default port 50073) and, for PDFs, the usual PDF backend |
| `COLLECTOR_EBCDIC` | `GRPARSE_EBCDIC_TARGET` | never routed; explicit selection with `ConvertDocumentOptions.ebcdic_layout` (the collector's typed `ai.pipestream.ebcdic.v1.EbcdicLayout`) only. The retired JSON spelling (tag 45, once `ebcdic_layout_json`) is reserved; a request that still sends it is `INVALID_ARGUMENT` naming `ebcdic_layout` |
| `COLLECTOR_EPUB` | `GRPARSE_EPUB_TARGET` (+ `GRPARSE_MARKUP_TARGET` for the chapters) | `.epub`. The epub collector returns the book's skeleton by contract (metadata, outline, one empty chapter group per spine item, pictures by `epub:<href>` reference); gRParse keeps the chapter XHTML and image bytes its stream carries, dials the markup collector once per XHTML chapter, plugs each chapter's items under its group in spine order, and inlines the images as `data:` URIs (manifest media type wins; an image above 16 MiB keeps its reference, with a warning, and is not fetched unless it is itself a page of the spine). Without a markup target the skeleton is the result and a warning names the variable |
| `COLLECTOR_MARKUP` | `GRPARSE_MARKUP_TARGET` | text markup: `.md`, `.html`/`.htm`/`.xhtml`, `.adoc`, `.tex`, `.vtt`, `.boxnote`, and `.json` (Docling JSON re-ingest); the dial carries a format hint from the filename, and the collector sniffs when none resolves |
| `COLLECTOR_LOL_HTML` | `GRPARSE_LOL_HTML_TARGET` | never routed; explicit selection with `ConvertDocumentOptions.lol_html_options` (the collector's typed `lolhtml.v1.ExtractOptions`) only. The retired JSON spelling (tag 46, once `lol_html_options_json`) is reserved; a request that still sends it is `INVALID_ARGUMENT` naming `lol_html_options`. Targeted CSS-selector extraction from HTML: identified matches fold into a group per element instance under each rule, with nested groups, visible text, typed source attributes and links over that text. Start/end tag transcripts stay as code in furniture. Raw text chunks coalesce per instance before entity decoding (16 MiB text budget; truncation is warned). Older servers without match ordinals retain the legacy transcript shape. HTML with no selection routes to `COLLECTOR_MARKUP` |
| `COLLECTOR_FASTWARC` | `GRPARSE_FASTWARC_TARGET` | `.warc`, `.warc.gz`, `.warc.zst`, `.warc.lz4`, `application/warc`. WARC archive parsing via fastwarc-grpc: records fold client-side into a group per record (metadata plus the payload when it reads as text, capped at 64 KiB; a cut payload raises a typed `WARNING_CODE_PAYLOAD_TRUNCATED` with the kept and full sizes, and a body still stored under a `Content-Encoding` is left out under `WARNING_CODE_PAYLOAD_NOT_DECODED`); recoverable record errors become warnings and a framing error keeps the records already parsed under a typed `WARNING_CODE_ARCHIVE_TRUNCATED` warning; an archive in which no record could be read fails the leg `INVALID_ARGUMENT` |
| `COLLECTOR_PDF` | `GRPARSE_PDF_TARGET` | PDF, when configured (the CV path stays the default otherwise). The routing oracle for PDF: its classification decides the parse, see below |
| `COLLECTOR_CONFLUENCE` | none: in process | `application/vnd.atlassian.confluence.storage+xhtml`, `.confluence`, `.storage.xhtml`. The wiki storage dialect (XHTML plus the `ac:`/`ri:` macro layer), parsed here rather than dialed: headings, inline formatting and links, lists, tables with their spans, code and task macros, panels, and attachment pointers. A bare `.xhtml` stays with `COLLECTOR_MARKUP` |

A request selects collectors explicitly (`ConvertDocumentOptions.collectors`,
or `DocumentChunk.collectors` on the streaming RPC); an empty selection
routes by format as above, with PDF and raster inputs staying on the CV
path. No code path converts office bytes to PDF in order to parse them.

To run Unlimited OCR, set `GRPARSE_UNLIMITED_OCR_TARGET` to the gRPC
address of a running service and include `COLLECTOR_UNLIMITED_OCR` in
`collectors`. On either `ConvertDocumentOptions` or `DocumentChunk`, the
optional `unlimited_ocr_options` message selects `view_mode` (BASE or
TILED), `page_window`, `max_tokens_per_page` and `abort_on_error`.
Unset mode means BASE and zero limits use the service defaults. Setting
options alone leaves routing unchanged. This leg needs the whole document,
so an explicit `page_range` returns `UNIMPLEMENTED`. Combining it with the
model-free NATIVE pipeline or the separate VLM pipeline returns
`INVALID_ARGUMENT` before any collector runs. The stream labels its page
text as OCR. Unary offsets use the collector tags on each item, so text
from other legs keeps its own attribution.

gRParse renders one full page at a time in memory, sends PNGs in page
order and merges the service's folded Document. Each page contributes one
`generation_traces` record, including every EOS step and any empty decode
on a failed page. Each page failure adds a warning under `unlimited-ocr`.
An incomplete or inconsistent decode fails the leg with `DATA_LOSS` on an
otherwise successful stream. A gRPC error keeps the peer's status. The
demo shell knows the `unlimited-ocr` peer through `GetServiceInfo` (UI
path `/ui/unlimited-ocr`). The stack does not start that service.

`GRPARSE_POI_TARGET` is no longer read; a deployment that still sets it gets
a one-line startup warning saying grPOIc is not used.

The libreoffice collector streams typed events that gRParse folds into a
`Document` itself, the epub collector's skeleton is completed here from its
typed chapter and resource events plus one markup leg per chapter
(`src/epub_book.cpp`), and the lol-html collector's match stream is likewise
folded client-side (its forward-only wire deliberately has no document
event); calamine folds client-side too (its contract carries no
document event), while every other remote collector projects its own typed
stream into a source-tagged `Document` server-side (their `emit_document`
option), so gRParse asks for the Document event, drains the typed events,
and merges what the collector itself attributed. The vendored wire
contracts live in `collectors/` (see its README); each collector repo owns
its contract.

Each remote collector is dialed over a pool of `GRPARSE_COLLECTOR_CHANNELS`
channels (default `2`, 1 to 64; anything else stops startup naming the
variable), each its own HTTP/2 connection, handed out round-robin per leg.
One connection carries at most the peer's `SETTINGS_MAX_CONCURRENT_STREAMS`
calls at once (grpc-java's Netty default is 100, so grpc-email and
grpc-enrich cap there) and queues the rest inside the client, where no
admission gauge sees them; two connections let 150 concurrent legs to such a
peer all start. The pool's channels differ in one channel argument
(`grparse.channel_index`) so grpc-core gives each its own subchannel instead
of sharing one connection. The startup log prints the pool size and the
keepalive in one line (`gRParse collector channels: ...`). The enrich and
vlm-convert and lighton legs keep one channel each; they are peers, not
collectors.

Every collector, enrich, vlm-convert and PDF backend channel carries
keepalive: while a call is open, a connection that has read nothing for
`GRPARSE_COLLECTOR_KEEPALIVE_TIME_MS` (default `330000`, 10000 to 7200000)
sends a ping, and a ping unanswered for
`GRPARSE_COLLECTOR_KEEPALIVE_TIMEOUT_MS` (default `20000`, 1000 to 600000)
closes the connection and fails its calls `UNAVAILABLE`. A value outside
its range, or not a plain integer of milliseconds, stops startup naming the
variable; the startup line `gRParse collector channels: ...` shows both. A
collector container that compose restarted, or an idle NAT or Tailscale
path that dropped the connection without a reset, therefore ends the leg
within the time plus the timeout instead of at its deadline. Idle
connections are not pinged, pings between data frames are not capped, and
grpc-core's own retries are off (a leg's retry is the coordinator's
policy).

The default is 330 s because every server in the fleet runs a default ping
policy that punishes anything faster. A grpc-core server (the C++
collectors, such as pdfium and poppler) accepts a ping on a call it writes
nothing on at most every 5 minutes
(`GRPC_ARG_HTTP2_MIN_RECV_PING_INTERVAL_WITHOUT_DATA_MS`) and allows two
strikes, which reset only when the server writes data; grpc-java (email,
enrich) does the same with `permitKeepAliveTime` of 5 minutes. Pinging every
30 s would draw GOAWAY `ENHANCE_YOUR_CALM` (`too_many_pings`) about 90 s
into a quiet call and kill a long libreoffice, asr or VLM leg. 330 s stays
above the 5 minutes with margin. A 30 s keepalive becomes safe once every
collector permits pings every 20 s (grpc-core
`GRPC_ARG_HTTP2_MIN_RECV_PING_INTERVAL_WITHOUT_DATA_MS=20000`, grpc-java
`permitKeepAliveTime(20, SECONDS)`), as gRParse's own port already does.

grpc-core's internal ping timeout (`grpc.http2.ping_timeout_ms`) is set to
the keepalive timeout on every channel and on the server. In grpc 1.84 the
keepalive watchdog arms only when one is already armed
(`grpc_chttp2_end_write` in `writing.cc`), so a connection's first
unanswered keepalive ping is caught by the ping timeout alone, whose
default is one minute; without the setting a dead peer would be detected a
minute after the ping instead of after the keepalive timeout.

The server's own port pings an idle client after 30 s (10 s timeout) and
accepts client pings as often as every 20 s, with or without calls open.

The `PROCESSING_PIPELINE_VLM` body comes from one of two peers. The
grpc-vlm-convert leg (`GRPARSE_VLM_CONVERT_TARGET`) gets
`GRPARSE_VLM_CONVERT_PAGE_TIMEOUT_MS` (default `120000`, up to `3600000`)
for every page in its span, never more than
`GRPARSE_VLM_CONVERT_TIMEOUT_MS` (default `3600000`, up to `86400000`) for
the document, and never past the request's own deadline: a VLM endpoint
decodes one page at a time, so a fixed leg time would either fail long
documents or wait out a dead peer on short ones. When that time runs out
the request fails `DEADLINE_EXCEEDED` with an error naming the setting that
ran out and how many sent pages were answered; no partial document is
returned. grpc-vlm-convert may work on several pages at once and answer them
as they finish; the page documents still merge in page order, so the body,
every export, the generation traces of unmapped pages and the page warnings
read by page whatever order the answers came in. A page the peer answers
as failed fails alone, as a typed warning on that page in
`Document.warnings`, while the other pages still merge:
`WARNING_CODE_PAGE_TOO_LARGE` for a page whose PNG is over the peer's
byte cap (`PAGE_ERROR_CODE_PAGE_TOO_LARGE`, the peer's
`GRPC_VLM_MAX_PAGE_BYTES`; the model never saw it),
`WARNING_CODE_PAGE_MODEL_CALL_FAILED` for a failed model call and
`WARNING_CODE_PAGE_OUTPUT_UNMAPPED` for an answer that could not be mapped.
Under `abort_on_error` any of them is the leg's failure. A request
whose selection resolves to the LightOnOCR model (`VLM_MODEL_TYPE_LIGHTONOCR`)
goes to grpc-lighton-ocr when `GRPARSE_LIGHTON_TARGET` names it
(`GRPARSE_LIGHTON_TIMEOUT_MS`, default `300000`, caps the leg;
`GRPARSE_LIGHTON_MODEL`, `0.8b` or `4b`, names the checkpoint the service
serves). Pages render here and go up one at a time on the bidirectional
`ParseDocument` stream while the page documents come back; they merge in
page order under the claimant `lighton-ocr`, a page failure is a document
warning (and fails the leg under `abort_on_error`), and the leg's warnings
name `lighton-ocr` as their source. Once chosen there is no fallback: a peer
error, a stream with no `ParseComplete` trailer, or no converted page fails
the request with that status. With the variable unset the model stays on
grpc-vlm-convert's LightOnOCR preset (`GRPARSE_VLM_CONVERT_TARGET`), like
every other model.

Two family members are *not* collectors, whatever `compose.stack.yaml` runs
next to them: grpc-enrich and grpc-vlm-convert are dialed by the demo shell
directly and never by gRParse as collectors (enrich is dialed after the
merge for the chart derender leg when `GRPARSE_ENRICH_TARGET` names it).
grpc-calamine stopped being shell-only when its leg was wired in above; the
merge ranks `calamine` claims above libreoffice's on spreadsheets and below
gRParse's own stamp (see `document_claim_rank`). The fan-out leg reads the
same bytes as the routed libreoffice default, so beside a live primary its
body does not merge as a second copy: its cells move into the sheet tables
libreoffice already placed (`adopt_calamine_cells` in
`src/workbook_cells.cpp`), matched by sheet name, and the rest of its
reading drops to its document-level account (`retain_claims_only` in
`src/document_merge.cpp`). The adopted cells keep a libreoffice cell's
presentation at the same place (alignment, number format, a formula's
source) and libreoffice's merged areas where calamine reads none (ODS,
XLSB), and the header band is marked again over them. The values and text
are calamine's because it reads what the file stores, where libreoffice's
import re-parses text cells (a reference such as `1-31-16` becomes a
date) and shows numbers in their display format. Only a sheet calamine read
to its end is adopted: when a sheet's read fails or the calamine stream ends
early, that sheet and every sheet not yet read keep libreoffice's cells, and
each one raises a `WARNING_CODE_SHEET_CELLS_NOT_ADOPTED` warning whose
`item_ref` is the sheet's table. A `#VALUE!` cell in an XLSX file that
lists pictures inside cells costs a second `ParseWorkbook` call for the
pictures part: Excel writes that error in
place of a picture inside a cell, and such a cell then holds the picture
(`TableCell.ref`) and no text. An explicit
collector selection stays verbatim, readings and all, and a fan-out leg
whose primary failed keeps its full reading, which is what keeps a workbook
parsing when libreoffice fails on it (a partial success with the
libreoffice failure listed under `collector:libreoffice`). fastwarc is
both: gRParse dials it as a collector (`GRPARSE_FASTWARC_TARGET`) and the
shell keeps its native tab. Both speak the contract of the fastwarc-grpc
crate the stack pins (2.1.0 on crates.io).

The libreoffice leg is a hybrid: office text, tables, and typed content are
exact from the office core, so gRParse does not OCR office documents — but
the collector's page renders (the `PageImage` PNGs it streams anyway) run
through the same layout, figure-classification, and barcode engines the CV
path uses, sharing its session pools. Detected figures land as additional
source-tagged `PictureItem` entries with their class distributions and
decoded barcode payloads, boxes converted into the document's own
coordinate space — so a chart or QR code inside a DOCX is spotted and
decoded even though the office core cannot see it. The enrichment follows
the same knobs as the CV path: it needs the layout model, and barcode
decoding honors `GRPARSE_BARCODES`.

The pdf collector is a routing oracle rather than another source of pages.
When `GRPARSE_PDF_TARGET` is configured, a PDF that no request explicitly
routes becomes the inspector's call: gRParse streams the bytes to
grpc-pdf-inspector and reads the classification that opens its stream. A
text-based document takes the fast path — the collector's own folded
`Document` is the parse result and the in-process CV/ONNX pipeline is
skipped entirely. A scanned, image-based, or mixed document falls through
to the CV pipeline with recognition restricted to the inspector's
`pages_needing_ocr` (1-indexed, the same numbering the page scheduler
uses, so the set passes through verbatim), widened by what its extraction
pass found: the trailer's `extraction_ocr_reasons`, each page's
`needs_ocr`, and every page whose markdown came back empty although it drew
a picture or the document drew invisible text (a searchable scan's OCR
layer, which extraction leaves out). A text-based document that names any
such page, or whose fold carries no body text at all, takes the CV path
too rather than returning an empty Document: exactly those pages hit the OCR
engines, and every other page trusts its embedded text layer instead of
the per-page coverage heuristic deciding. When the inspector sets
`ocr_recommended` on its classification (images carry essential context, or
a dense newspaper layout whose reading order the text layer cannot be
trusted to keep), the answer covers the whole document: a text-based
document does not take the fast path even with no page named, and the CV
path recognizes every page in place of the embedded layer, as it does when
the trailer reports encoding issues. A mixed document that names its pages
is the exception when `ocr_recommendation_reasons` gives `SCANNED_PAGES`
as its only reason: the named pages are then all the recommendation covers,
so only they are recognized and the born-digital pages keep their exact
layers (the quickstart sample is this shape). Any other reason (text over a
page-sized image, a scan's own OCR layer, a dense layout), or no reason at
all from an inspector older than that field, keeps every page recognized.
Explicit `do_ocr`/`force_ocr`
request options still outrank the classification: with `force_ocr = true` a
text-based document is recognized too, every page of it, and with
`do_ocr = false` no page is, whatever the inspector named. If the inspector is
unreachable or errors, the parse degrades to the unrouted CV path with the
failure noted, never to a failed parse; unconfigured, nothing changes at
all. When a request names `COLLECTOR_PDF` alongside other collectors, the
routing step does not apply and the inspector is a plain Document-emitting
leg like the rest.

Every collector's output is an `ai.pipestream.document.v1.Document` whose items carry a
`CollectorSource` tag, and the coordinator merges them additively: item
references renumber, sources never overwrite each other, and choosing a
winner among sources is a downstream concern. On the streaming RPC each
out-of-process collector's document is emitted as a `CollectorDocument`
event the moment that collector finishes, while CV page events keep
streaming; the terminal event lists any `collector_failures`. A failed
collector degrades to an error entry (unary) or a failure entry (stream)
instead of failing the parse while any collector succeeds; the parse fails
only when every selected collector fails.

Once the merge is complete, a post-merge repair pass runs on the finished
`Document` before anything renders from it (and on each collector's
`Document` before the streaming RPC projects it into page events). It is
format-agnostic and works on the model alone: a body text item whose text
repeats in the top or bottom band of enough pages, or that is nothing but a
page number, is relabelled `PAGE_HEADER` / `PAGE_FOOTER` and moved to the
furniture tree; a word a line break hyphenated is rejoined inside its item
(known compounds such as `well-known` and `re-enter` keep their hyphen, a
suspended hyphen such as `short- and long-term` keeps its own, soft hyphens
go, and inline spans move with the text); and a paragraph a page or column
break split, where the first part ends without terminal punctuation and the
next body sibling starts lowercase, is merged with its provenance appended
and every reference renumbered. The line break is a newline, or in text a
collector joined from lines (the `pdf` text layer, grparse's own OCR and
layout assembly, `vlm-convert`), also the single space the join left. Section headers, list items, captions and code are never touched; the
demotion and the merge only take direct body children, while the rejoin
visits every `TEXT` or `PARAGRAPH` item, group members included.
`GRPARSE_REPAIR=off` disables the pass at
startup, `GRPARSE_REPAIR=debug` prints one line per document it changed, and
the Prometheus exposition counts what it did under
`grparse_repair_changes_total{kind=...}`, one series per `RepairTotals`
counter (`furniture_demoted`, `hyphens_rejoined`, `paragraphs_merged`,
`titles_merged`, `heading_levels_assigned`, `body_items_reordered`,
`headings_split`, `headings_demoted`, `form_rows_split`, and the structural
`furniture_tree_migrated`, `orphans_repaired`, `list_children_wrapped`,
`empty_groups_removed` below).

The docling-core structural rules (docling-core #810,
`DoclingDocument._validate_rules`) are an opt-in check on the finished
`Document`. `ConvertDocumentOptions.structure_validation` is `OFF` when
unset, so existing output does not change; `REPORT` returns one typed
`StructureFinding` per broken rule and item (`rule`, `self_ref`,
`related_ref`, docling-core's message) on
`ConvertDocumentResponse.structure_findings`, and `ENFORCE` fails the
request with `FAILED_PRECONDITION` listing them (docling-core's
`raise_on_error`). `structure_validation_rules` narrows the check to the
named rules (a list with validation off is rejected).
`StreamProcessDocument` takes the same options on `DocumentChunk`: each
collector `Document` is checked as it lands (`REPORT` on
`CollectorDocument.structure_findings`), and pages that stream with no
collector `Document` behind them (the CV path) are checked once the last one
is out, as the `Document` they fold to with the heading levels and the repair
event applied (`REPORT` on `DocumentComplete.structure_findings`); `ENFORCE`
ends the stream with the same `FAILED_PRECONDITION` either way, and
`repair_delta = false` does not switch the check off. The rules: the
deprecated furniture tree lists children; a key-value or form item exists
(docling-core migrates both to field regions); a list group (`LIST` or
`ORDERED_LIST`) lists a child that is not a list item; a list item's parent
is not a list group; a non-root group has no children; an item's parent
does not exist, or does not list it. The two orphan rules are the parent-link
findings of `docling_integrity_errors`, read from the same walk and typed
(`include/grparse/structure_rules.h`); unlike docling-core, the list rules
check every arena item, not only those reachable from the body. Two of the
rules fire on gRParse's own default output today: the furniture demotion
and the CV assembly write the furniture tree, and the office form fold
emits a `FormItem` beside its field region. `structure_repairs` turns on
the matching repairs per request, after the repair pass and before the
check (each idempotent, counted in `RepairReport`): `migrate_furniture_tree`
moves the tree's children into the body with the furniture content layer,
a located header before the first body item of its page and a footer after
the last (docling-core puts every header before the whole body and every
footer after it, which it still does here when no body item names a page;
with the migration on, the furniture demotion and the continuation merge
look past furniture-layer body items, so the migration moves references
and nothing else); `repair_referenced_orphans` lists a caption, footnote or
reference under the floating item that names it and that it names as
parent; `wrap_list_children` wraps a list group's non-list-item child in a
new empty list item at its position (enumerated like its siblings, where
docling-core always leaves it unenumerated); `remove_empty_groups` removes
unclaimed empty groups until none is left, renumbering the arena and
sending any remaining reference into a removed group to its parent. With
`GRPARSE_REPAIR=off` a request's structural repairs still run, alone. The
streaming `DocumentChunk` carries the same three fields; `REPORT` findings
ride each `CollectorDocument`, `ENFORCE` fails the stream at the first
collector document that breaks a rule, and the CV page events carry no
tree to check. The chunk surfaces honour `ENFORCE` and the repairs; their
responses have no findings field.

The same pass owns the document's shape where the producer had only
geometry to go on. A body that came entirely from the PDF text layer is
re-ordered page by page with the XY-cut the CV path uses (columns top to
bottom then left to right, footnotes after the page body, captions right
after the float they label, furniture last); a page is re-cut when at least
half of its items carry a box, the rest riding with the item before them,
and a list a figure interrupts splits into two lists around the figure. Heading levels follow the
numbering (`1`, `1.1`, `A.`, `IV`, `Appendix A`), all-caps section words sit
at depth one, unnumbered headings join the nearest size cluster, and the
first page's opening heading block becomes the `TitleItem`; run-in headings
(`4.2 CAPS WORDS Sentence...`) and checkbox or `Label: ____` rows split into
their own items with provenance cut proportionally. Pictures the office CV
enrichment detects are deduplicated against the collector's own pictures (by
place, and by size and pixels for a picture drawn away from its anchor), tables and
formulas, and placed after the paragraph they sit beside, in page order, so output is
identical run to run; spreadsheets skip that enrichment. Office charts map to
one `CHART` picture with a bound `TableItem` (series as columns, categories
as row headers, typed numeric cells, a caption from the chart title), sheet
tables carry `column_header` and `row_section` marks and merged spans, an
HTML page's `<title>` is a `TITLE` item in the furniture layer, and a deck's
first title placeholder is the title while later slide titles are section
headers. The lines of one outline placeholder are one `LIST` group. Comments on
cells are in the `NOTES` layer like speaker notes; a threaded comment under
Excel's English notice for older programs is one item for each comment of the
thread. The list items of a text document stand in `LIST` groups, one for each
run of them, nested as in the document, and keep their label as `marker`. A
numbered heading starts with its number. A paragraph that starts with a checkbox
is a `CHECKBOX_SELECTED` or `CHECKBOX_UNSELECTED` item, its mark still in the text. The text of a formula object is LaTeX, converted from the StarMath
command the office core keeps for it, and `orig` holds that command. The origin
mimetype is resolved from the declared type, then magic bytes and zip entries,
then the extension, with the evidence on the origin.
`GRPARSE_DATA_LOG=on` prints one line per data change and
`grparse_data_changes_total` counts them; the figures the office CV
enrichment added and anchored count under
`grparse_office_cv_total{kind="pictures_added"|"pictures_anchored"}`; the
exposition also carries `process_resident_memory_bytes` and
`process_cpu_seconds_total`.

Raster charts are a different story: the CV path classifies a figure as a
`bar_chart`, `line_chart` or `pie_chart` but cannot read its numbers, and
gRParse has no VLM client of its own. The opt-in chart derender leg hands
that to grpc-enrich, the fleet's VLM face: set `GRPARSE_ENRICH_TARGET`
(unset means the leg does not exist; `GRPARSE_CHART_EXTRACTION` = `on`
(default) or `off` is what a request that does not set `do_chart_extraction`
gets, and the compose stack sets `off`; `GRPARSE_ENRICH_ITEM_TIMEOUT_MS`,
default `120000`, up to `3600000`, bounds each model call, and grpc-enrich
caps it at its own `ENRICH_VLM_TIMEOUT_SECONDS`, default 300, so a longer
limit needs both; a request's `picture_description_api.timeout` replaces it;
`GRPARSE_ENRICH_TIMEOUT_MS`, default `3600000`, up to `86400000`, bounds the
whole leg of one document, and the request's own deadline wins when it is
sooner; whichever runs out first fails the request `DEADLINE_EXCEEDED` with
an error naming it; `GRPARSE_ENRICH_VLM_ENDPOINT`
optionally overrides the enrich service's VLM per request;
`GRPARSE_ENRICH_FORMULA_PROMPT` = `auto` (default: grpc-enrich picks the
`<formula>` token for a CodeFormula model and a LaTeX prompt with the text
layer as a hint for a general VLM), `codeformula` (Docling's token, for
like-for-like comparisons), `latex` or `latex_hint`) and, after the
merge and the repair pass, every picture with a chart verdict, inline pixels
(`GRPARSE_PICTURE_IMAGES=on` for CV crops) and no typed table yet is sent
through `EnrichService.EnrichDocument` with `do_chart_extraction`. Each
`ChartTable` that comes back is folded onto that picture as a
`tabular_chart` annotation and `meta.tabular_chart` (`created_by` = the
model) with a `GenerationSource` naming the model and endpoint; no items are
added, and office charts (already bound from their live model) are never
sent. Every skip is a warning on the document, and enrichment that was asked
for and not done is an error too: the rest of the document is delivered as
`PARTIAL_SUCCESS` (on the stream, a `collector_failures` entry of the CV
collector) with how many items it cost and why. That is a model server that
failed (`SKIP_REASON_VLM_ERROR`: unreachable, a non-200 answer), a refused
endpoint, a reply cut at the model's token limit, a fault in grpc-enrich, a
reason this build does not know, an enrich service that cannot be reached or
leaves items unanswered, and a request that asks for enrichment by name where
`GRPARSE_ENRICH_TARGET` is unset. It is only a warning when nothing was
lost: the item has no image, is below the caller's area threshold, or the
model answered with nothing usable (no text, no table). A timeout fails the
request: the leg's, the request's, or a VLM call grpc-enrich gave up on
(`SKIP_REASON_VLM_TIMEOUT`); the first such call ends the leg instead of
waiting for the rest. `grparse_data_changes_total` gains
`charts_derendered` and `chart_derender_skipped`. The contract is vendored
as `collectors/enrich_service.proto`; `eval/chart_derender/compare.py`
measures the derender per VLM endpoint against the chart fixtures' truth.
The scorecard corpus carries two chart fixtures for the composite
(`xlsx-charts`, `pptx-charts`, generated by `eval/scorecard/fixtures/` from
one data module, `chart_data.py`, with truth files quoting the same data),
and the scorecard's stability rule treats a derendered chart's title as
descriptive while keeping its cells in the fingerprint.

Each derendered chart can produce up to three outputs, as Docling's chart
stage does: `chart2csv` (the table above), `chart2summary` (a few sentences,
written to the picture's `meta.description`) and `chart2code` (Python that
recreates the chart, written to `meta.code`). Each output comes from its own
VLM call through grpc-enrich and carries the same attribution as the table
(`created_by` = the model, one `GenerationSource` per model and endpoint). A
failed output is a warning naming it; the chart's other outputs still land.
Which outputs run, which prompts they use (the Granite Vision special tokens
or Docling's natural-language wording) and which model and endpoint answer
come from a chart-extraction preset: the request names one with
`chart_extraction_preset` (unset or `"default"` means the server default) or,
when the server allows it, sends its own `chart_extraction_custom_config`.
The server decides what a request may use, with the same five settings
docling-serve 1.35 has:

| Variable | Default | Meaning |
|---|---|---|
| `GRPARSE_DEFAULT_CHART_EXTRACTION_PRESET` | `granite_vision_v4` | The preset an unnamed or `"default"` request gets. A custom preset of the same id wins over the built-in one. |
| `GRPARSE_ALLOWED_CHART_EXTRACTION_PRESETS` | unset (all built-ins) | Built-in presets a request may name, comma-separated (`granite_vision_v4`) or as a `ServerSettingNameList` in protobuf text format (`names: "granite_vision_v4"`). A value starting with `[` (a JSON array) stops startup with a message showing the comma form. Custom presets and `default` stay reachable. |
| `GRPARSE_CUSTOM_CHART_EXTRACTION_PRESETS` | unset | Admin presets as a `ChartExtractionPresetRegistry` (parse_types.proto) in protobuf text format, for example `presets { key: "charts" value { model: "granite-vision-4.1-4b" chart2summary: true chart2code: true } }`. Each value is a typed `ChartExtractionPresetSpec` (`model`, `url`, `engine_type`, `chart2csv`, `chart2summary`, `chart2code`, `use_natural_language_prompts`), every field optional (`chart2csv` defaults to true, `engine_type` is a `VlmEngineType` name such as `VLM_ENGINE_TYPE_API_OLLAMA` and defaults to `VLM_ENGINE_TYPE_API_OPENAI`, an empty `model` leaves the endpoint on its default model, an empty `url` uses `GRPARSE_ENRICH_VLM_ENDPOINT`). Parsed at startup by the protobuf text parser; an unknown field, a wrong type, an unknown or unspecified engine, or a preset with no output stops the process. |
| `GRPARSE_ALLOWED_CHART_EXTRACTION_ENGINES` | unset (all) | Docling engine names (`api_openai`, `api_ollama`, `transformers`, ...) a preset or custom config may use, comma-separated (`api_openai,api_ollama`) or as a `ServerSettingNameList` in protobuf text format (`names: "api_openai" names: "api_ollama"`). A value starting with `[` (a JSON array) stops startup with a message showing the comma form. |
| `GRPARSE_ALLOW_CUSTOM_CHART_EXTRACTION_CONFIG` | `false` | Whether a request may send `chart_extraction_custom_config`. |

The built-in `granite_vision_v4` preset is Docling's: `chart2csv` only,
special-token prompts, model `granite-vision-4.1-4b`. Rejections follow
upstream wording: a preset outside the registry is `INVALID_ARGUMENT`
(`Chart extraction preset 'x' is not allowed. Allowed presets: ...`); a
custom config while the switch is off (`Custom chart extraction
configuration is disabled by server policy.`) or an excluded engine
(`Engine 'x' is not allowed. Allowed engines: ...`) is `PERMISSION_DENIED`.
The policy is checked when the options are validated, whether or not the
enrich leg is configured. The compose stack defines a `stack_vlm` preset
with natural-language prompts and makes it the default, because the stack's
chart endpoint is a general VLM without the Granite tokens.

Whether every collector's data merged into the Document shape correctly is
checked on a whole corpus by the S3 eval (`eval/s3/`, see
[`eval/s3/README.md`](eval/s3/README.md)): every object of an S3-compatible
bucket goes through the unary parse (twice, plus once under a name with no
extension) and a battery of named shape checks, and the report groups the
results by file type and by parser type with every failure's key, check and
evidence. It reads the corpus into memory only and runs against whichever
bucket the environment names; `compose.stack.s3.yaml` adds a private RustFS
under the `s3` profile for a stack that brings its own.

The server registers standard gRPC health checking and reflection in addition
to the contract's `Health` RPC. SIGINT and SIGTERM initiate a bounded graceful
shutdown.

Both health surfaces report what the process holds, not that the port is
bound. `Health` answers a typed `state` (`SERVING_STATE_NOT_SERVING` until
startup has built everything the settings ask for, then `SERVING`, or
`SERVING_DEGRADED` when a part is missing) and one `ComponentHealth` per
in-process engine (loaded, disabled by its setting, or allowed and not
built), per `GRPARSE_PDF_BACKEND` target, and per collector and peer target
(not configured, configured, connected or unreachable, with the connectivity
state of each channel a parse has already opened). Nothing is probed for the
answer: `Health` never creates a channel or makes one connect, so a target no
parse has needed yet reads `COMPONENT_STATE_CONFIGURED`. Degraded means an
engine was allowed and not built, a configured target's last connection
attempt failed, or no PDF backend is configured; a switched-off engine and an
unset collector are deployment choices and do not count. The `status` string
is the text form of `state` (`starting`, `ready`, `degraded`). `grpc.health.v1`
answers for the server (`""`) and for `ai.pipestream.parse.v1.ParseService`
and `ai.pipestream.parse.v1.ParseStreamingService` by name: `NOT_SERVING`
until startup completes and `SERVING` after, degraded included.

Every `GRPARSE_METRICS_INTERVAL_SECONDS` (default 60, `0` disables) the server
prints one pipeline metrics line to stdout: document and page counters, queue
depths, per-stage busy percentages since the previous line, OCR session pool
acquire/discard/wait totals, the orientation-recovery counters, the repair and
office CV totals, and a page-latency histogram from schedule to
delivery. Render and inference busy percentages climbing together under load
is the pipeline overlap working; one stage pegged while its neighbor idles
identifies where to add workers.

The same counters are available in Prometheus text format: set
`GRPARSE_METRICS_PORT` (default `0`, off) and scrape
`http://<host>:<port>/metrics`. Counters and gauges map one to one with the
stdout line; the latency buckets become a `grparse_page_latency_seconds`
histogram, per-page layout, table, figure and encode durations export as
`grparse_page_layout_seconds`, `grparse_page_tables_seconds`,
`grparse_page_figures_seconds` and `grparse_page_encode_seconds`, and
per-stage busy time is exported as
`grparse_stage_busy_seconds_total` next to `grparse_stage_workers`, so
`rate(grparse_stage_busy_seconds_total[1m]) / grparse_stage_workers` is the
same busy fraction the stdout line prints. The listener is a minimal
in-process HTTP endpoint (no framework); a configured port that cannot be
bound fails startup loudly. The compose file wires it to `9464`.
A failed embedding batch is counted as
`grparse_embedding_failures_total{backend,stage}` (`stage` is `tokenize`,
`inference` or `output`) and the runtime's own error text goes to stderr on
one `gRParse embedding failure:` line; the RPC status stays generic, because
that text can quote the input or a path on the server.

For live local telemetry and corpus drift tracking, layer the opt-in
`compose.stack.observability.yaml` overlay with the `observability` profile:

```bash
docker compose -f compose.stack.yaml -f compose.stack.observability.yaml --profile observability up -d
```

This brings up Prometheus (`prom/prometheus:v3.3.0` on
`127.0.0.1:${PROMETHEUS_PORT:-9090}`) scraping `grparse:9464` and
`host.docker.internal:9465` every `5s`, and Grafana (`grafana/grafana:13.2.4`
on `http://127.0.0.1:${GRAFANA_PORT:-3000}`) with a pre-provisioned Prometheus
datasource (`compose/grafana/provisioning/datasources/prometheus.yaml`) and two
dashboards (`compose/grafana/dashboards/`):
- **gRParse Pipeline & Collector Telemetry** (`grparse-pipeline-overview.json`):
  document throughput, queue depth, completion/error rates and latency quantiles
  by `doctype`, downstream collector call rate/errors/warnings and p95 latency,
  PDF page scheduler stage queues and worker utilization, post-merge repair and
  data-plane counters, ORT execution-provider fallbacks, and process RSS/CPU.
- **gRParse Corpus Evaluation & Drift Tracker** (`grparse-corpus-eval.json`):
  corpus evaluation progress gauge, throughput, outcome breakdown by `doctype`
  and `parser_type`, shape-battery check failure table by `doctype` and `check`,
  and per-doctype latency quantiles filtered by `run_label`.


## CPU-only hosts (multi-arch)

`Dockerfile.cpu` builds against ONNX Runtime's plain CPU package, the only
one Microsoft publishes for both x86_64 and aarch64. It is the image for
machines with no NVIDIA or Intel accelerator, and the only gRParse image
that runs natively on arm64 (Apple Silicon under Docker Desktop included):

```bash
docker build -f Dockerfile.cpu -t grparse-cpu .
docker run --rm -v /path/to/models:/models:ro -p 50051:50051 grparse-cpu
```

The built image is published as `pipestreamai/grparse:latest-cpu`, a
manifest list of linux/amd64 and linux/arm64; each leg is built and tested
natively on its own CI runner, never under emulation, and every release adds
a `:<version>-cpu` tag beside it (see [docs/RELEASING.md](docs/RELEASING.md)).
Every published gRParse image carries provenance and SBOM attestations. The
image defaults to `GRPARSE_ORT_EP=cpu`; the `compose.stack.cpu.yaml` overlay
swaps the demo stack onto it, and `STACK_TAG=<version>` pins the whole stack
to a release.

The runtime stage is minimal-base compatible and runs as the non-root user
65532: everything the binaries load ships from the build stage, and the
base (`ubuntu:26.04` by default, `GRPARSE_RUNTIME_IMAGE` to swap it) only
has to provide glibc 2.43 or newer. See "Runtime image" above for the
pattern and for why the default is not a hardened image yet.

## NVIDIA GPUs (TensorRT)

The CUDA image (`Dockerfile`, `pipestreamai/grparse:latest`) runs every image
model on native TensorRT: OCR detection, direction and recognition, the
layout detector, table structure and the figure classifier
(`src/tensorrt/`, behind the one model interface in
`compat/grparse_inference_model.h`). Under `GRPARSE_ORT_EP=cuda` no ONNX
Runtime session is created for any of them and ONNX Runtime's CUDA provider
is never loaded. There is no second runtime behind TensorRT: a model that
does not build as an engine fails startup with the builder's own error
(`TensorRT (CUDA device 0) refused <model> (...)`), and
`GRPARSE_ORT_EP=cpu` remains what it was, an explicit choice of ONNX Runtime
on CPU.

```bash
docker run --rm --gpus all -v /path/to/models:/models:ro -p 50051:50051 \
  -v grparse-engines:/var/cache/tensorrt -e GRPARSE_TENSORRT_CACHE_DIR=/var/cache/tensorrt \
  pipestreamai/grparse:latest
```

**Jetson.** The same image is published for linux/arm64 and runs on a Jetson
with JetPack 7, whose GPU takes ordinary CUDA 13 programs. Start it with
`--runtime nvidia -e NVIDIA_VISIBLE_DEVICES=all` in place of `--gpus all`. The
GPU shares the memory of the system, so set `GRPARSE_TENSORRT_RUNS=1` on an
8 GB board. A shortage there does not fail a GPU allocation: the kernel kills
a process. So this image holds work back instead: a page starts when the
system has 768 MiB free for it and for each page under way
(`GRPARSE_PAGE_MEMORY_MIB`), and the models load when 1536 MiB are free
(`GRPARSE_STARTUP_MEMORY_MIB`). Either waits up to
`GRPARSE_MEMORY_WAIT_SECONDS` (default 300); then the request fails with
`RESOURCE_EXHAUSTED`, or the start with a message, each naming what was free
and needed. A container memory limit counts too. While less than
`GRPARSE_PAGE_MEMORY_MIB` is free, the server also hands memory it no longer
uses back to the board, for LibreOffice and the other converters. Other images
leave both settings at 0, off. The page renders of an office document, where gRParse looks
for pictures, wait the same way, `GRPARSE_OFFICE_PAGE_WINDOW` pages (default 8)
at a time. A large page asks for more, by its size in pixels
(`GRPARSE_PDF_PAGE_BYTES_PER_PIXEL`, default 44, and
`GRPARSE_IMAGE_PAGE_BYTES_PER_PIXEL`, default 16), and fails at once when it
needs more than the system has in all. `scripts/test/gpu-shared-memory-test.sh` checks this on the board. The engines take 17 minutes or more to build there on the first
start, so give the cache a volume. CI builds the image on an ARM runner; do
not build it on the Jetson, which runs out of memory.
[docs/JETSON.md](docs/JETSON.md) runs the whole stack on the board from one
Compose file and lists what each feature needs there.

**Engines and startup.** One engine per model file, shared by every worker,
built at startup from the ONNX file with explicit optimization profiles.
On an RTX 4080 SUPER the seven engines take about five minutes to build (30
to 60 s each, 2 s for the table decoder step; the builder times its kernels
on the card), and the server listens only when they are done. With a cache
the same start takes about two seconds.
`GRPARSE_TENSORRT_CACHE_DIR` names a directory to keep built engines in; a
later start loads them instead (the builder's timing cache is kept there
too). It is unset by default, so the image runs in a read-only container as
it is and builds on every start. An engine file is used only for what it was
built from: its name carries a digest of the model file's SHA-256, the
TensorRT version, the GPU's name and compute capability, and the build
recipe (TF32, profiles), so a new model, image or card builds its own and
ignores the rest. A directory that is named and cannot be written fails
startup. The image ships `/var/cache/tensorrt` owned by uid 65532, so a
named volume mounted there is writable on first use (a bind mount needs
`chown 65532`); `compose.yaml` and `compose.stack.yaml` mount one. Treat the
directory like the models directory: an engine file is code the server
loads.

**Device memory.** Every engine on a card runs on one shared set of
leases: `GRPARSE_TENSORRT_RUNS` (default `GRPARSE_PAGE_WORKERS`, else 2)
runs at once, each with one block of activation memory that grows to the
widest run it has served. Startup reserves the first lease for the widest
engine (the OCR detector, about 390 MiB) and keeps it, so one run can
always proceed; a card that cannot hold it fails startup with what was asked
for and what was free. A run that finds the card full gives its lease back
and runs on that first lease; a run there that still finds no memory frees
every idle lease and waits for memory to come back, for up to
`GRPARSE_TENSORRT_MEMORY_WAIT_SECONDS` (default 300). Only then does the
request fail, with `RESOURCE_EXHAUSTED` and the bytes it needed. Nothing
runs on the CPU in its place. On an RTX 4080 SUPER a 100-document scanned
court set at four concurrent documents peaks at about 1.75 GiB for the
server (it was 2.7 GiB when every engine kept its own memory per caller).

**Precision.** TensorRT 11 networks are strongly typed: an engine computes
in the types its ONNX file declares, and the builder has no flag that lowers
them. Every model file is FP32, so every engine is FP32, with TF32 off
(`GRPARSE_CUDA_TF32=on` allows it). For the layout detector that is the
requirement: its detections near the threshold move at lower precision.
For the others half precision would need a converted model file per model,
and a plain FP16 conversion did not hold up (the OCR detector's map differed
by up to 1.0, the recognizer and the layout detector did not import, the
figure classifier's logits moved by 0.04) for a gain of at most 2.4 ms on
calls that take 1 to 11 ms. Against ONNX Runtime's CPU provider on a real
page the FP32 engines agree to 2e-4 on the detector map, 6e-6 on the
recognizer's probabilities, and on every box the layout detector keeps to
under a hundredth of a pixel (`grparse-tensorrt-check` in the image repeats
the comparison on any GPU and allows half a pixel).

**Shapes.** The OCR nets take their inputs at their exact sizes, as before.
The detector has one profile from 32 x 32 to the configured side limit
squared (2144 at the default `GRPARSE_OCR_MAX_SIDE` and
`GRPARSE_OCR_PADDING`), tuned for a letter page; the recognizer one for
batches of up to `GRPARSE_OCR_BATCH` lines up to 2560 wide and one for
single lines up to 8192 (a wider crop is resized down to that, a crop under
16 is padded); the figure classifier takes batches of 1 through
`GRPARSE_OCR_BATCH` at 224 x 224; the direction net, the layout detector
and the two table graphs run one fixed shape each. A profile per surveyed
input size was measured and not kept: it ran no faster and multiplied the
build time (`src/tensorrt/ocr_profiles.h`).

**Table structure.** TensorRT cannot import `slanet_plus.onnx`: its decoder
is one ONNX `Loop` whose carried tensors grow each step. The same network
runs as two static graphs that `scripts/fetch-models.sh` derives from it
(`scripts/split_slanet.py`: `slanet_plus_encoder.onnx`,
`slanet_plus_step.onnx`, `slanet_plus.vocab`), the encoder once per table
crop and the decoder one step per token, driven by the server. With
`slanet_plus.onnx` present and a derived file missing, startup fails naming
the file.

**Placement.** `grparse_ort_sessions` (the name predates TensorRT) reports
each model as `requested="CUDA",actual="TensorRT",device="<index>"` with
`name` and `pci`, the card and PCI address the CUDA runtime gives for the
device the engine was built on (the startup line reads `layout on TensorRT
(0: NVIDIA GeForce RTX 4080 at PCI 0000:01:00.0), 1 session`), and
`grparse_ort_ep_fallbacks_total` counts refusals, each of which failed
startup or a rebuild. `grparse_model_runs_total{model}` counts the calls
each model has run; a model's session leaves the count when the model is
destroyed, so a pool that rebuilds an engine after a device error does not
count both. `scripts/test/gpu-placement-cuda-test.sh <image>
<models-dir>` is the receipt on a host with an NVIDIA GPU (stack suite
`gpu-placement-cuda`): startup must fail without a GPU, with a device index
that does not exist, with a model TensorRT cannot import and with an
unwritable cache directory; with the GPU, a read-only boot without a cache
and two boots with one must each match
`tests/data/gpu_placement/cuda.prom` (with `<GPU 0>` standing for the name
and PCI address `nvidia-smi` gives for GPU 0), hold GPU memory, keep ONNX
Runtime's CUDA provider library out of the process and convert a page on
which every model runs, the second cached boot building no engine; and
`grparse-tensorrt-check` must pass.

A lost device fails the call with `UNAVAILABLE` and the engines do not
rebuild in place; restart the container.

## Intel GPUs (OpenVINO)

`Dockerfile.openvino` builds an Intel variant with no CUDA anywhere: the NEO
compute runtime, whose Level Zero driver runs every image model on a GPU
device through gRParse's own graph runtime (below), plus ONNX Runtime 1.24.1
with the OpenVINO execution provider (OpenVINO 2025.4.1 and its Intel
GPU/CPU/NPU plugins, from Intel's prebuilt distribution) for the `NPU` and
`CPU` devices and the native OpenVINO embedding backend. It targets Arc discrete cards (Battlemage/Alchemist),
integrated Xe graphics, CPUs, and NPUs:

```bash
docker build -f Dockerfile.openvino -t grparse-openvino .
docker run --rm --device /dev/dri --group-add "$(stat -c %g /dev/dri/renderD128)" \
  -v /path/to/models:/models:ro -p 50051:50051 grparse-openvino
```

The built image is published as `pipestreamai/grparse:latest-openvino`
(linux/amd64; a release adds `:<version>-openvino`). It
runs as the non-root user 65532, and the render node is `0660 root:render`
on Ubuntu hosts, so the container user needs the host's render group added
(`--group-add` with the numeric gid; a named `render` group does not exist
inside the image). The `compose.stack.openvino.yaml` overlay does this with
`GRPARSE_RENDER_GID` (default 990; set it in `.env` when
`stat -c %g /dev/dri/renderD128` differs). Without it startup fails
loudly on the first model with the device error (`Level Zero
initialization ... failed`), and the server refuses to boot rather than run
anything on CPU. The image
stages the NEO compute runtime, the OpenCL loader and the graphics compiler
from the build stage; its runtime base is plain `ubuntu:26.04` behind the
`GRPARSE_RUNTIME_IMAGE` build arg ("Runtime image" above says why).

Verified on an Arc B70 (Battlemage): detection/recognition/classification,
layout, table structure and figure classification all run on the GPU.

**The image models run on no framework.** On a GPU device
(`GRPARSE_OPENVINO_DEVICE=GPU` or `GPU.<n>`, the n-th Level Zero GPU) the
three RapidOCR nets, the table structure encoder, the layout detector and
the figure classifier run on gRParse's own graph runtime (`src/levelzero/`): the ONNX file is read and lowered at
startup (`graph_ir.cpp`; a convolution with its batch norm, bias and
activation is one operation, as is a LayerNorm), and its operations are
OpenCL C kernels (`graph_kernels.cl`, `kernels_*.cl`) compiled to SPIR-V at
build time by Intel's `ocloc` and launched through Level Zero. No kernel has
a shape compiled in: shapes are arguments, worked out per call from the
input, so a text line of a new width runs at once, where the OpenVINO GPU
plugin compiled a kernel set for it (about 640 ms a width on the B70). The
launches of an input shape are recorded once and replayed. The detector and
the line crops go to the GPU as bytes and are normalized there; the
recognizer's scores are reduced there to each time step's best class, so a
call reads back four floats a step and not one per class.

Two precisions are built. In float, every net reproduces ONNX Runtime's CPU
provider: on the 96 acm-table documents (39,313 text items) the output is
identical item for item, where the OpenVINO provider's differed in 178.
`GRPARSE_OCR_FP16` (a comma list of `det`, `cls` and `rec`, or `all`; unset
is float) stores a net's activations as half and runs its convolutions and
linear layers on the matrix engines (XMX) with float sums: about 1.5 times
faster end to end with all three, for a few dozen items that read
differently. `grparse-ocr-check` in the image is the receipt on a host with
an Intel GPU (models in `GRPARSE_TEST_MODELS_DIR`, `tests/data` in
`GRPARSE_TEST_DATA_DIR`): the three nets against ONNX Runtime on CPU, with
the runtime's working memory filled with NaN before every call, so a kernel
that reads what it was not given fails the check. It runs every net and the
table encoder at several shapes, odd ones included, in float and in half.
`grparse-exact-conv-check` needs the GPU and no model: every convolution
kernel on single-convolution models with small integer weights and inputs,
where each sum is exact in float and in half and the output must equal a
plain loop's bit for bit.

`scripts/test/gpu-gate-intel-test.sh <image> <models>` wraps that check and
`grparse-table-decoder-check` for a host with an Intel GPU, and is what the
"GPU gate (Intel)" workflow runs on the runner that has one (Forgejo only,
on a pull request labelled `ci:gpu` or on a manual run): CI's other runners
have no Intel GPU and skip every test of these kernels. A kernel that faults
resets the GPU for every process on the host, so the gate runs one at a
time under a host lock, refuses to start while the kernel log shows a recent
reset by something else, reads the kernel log after each step, and stops at
the first reset without retrying. It never skips.

Table structure does not fit a graph: `slanet_plus.onnx` decodes inside one
ONNX `Loop` whose carried tensors grow each step, which OpenVINO's ONNX
frontend cannot read. The server runs it split, as on TensorRT ("Table
structure" above): the encoder (`slanet_plus_encoder.onnx`) on the graph
runtime in float, and the decoder as one kernel of its own
(`src/levelzero/slanet_decoder.cl`), one cooperative launch per batch of
tables that runs every decode step on the GPU (a lone table spreads over 16
Xe cores; tables that arrive together share a launch), with its weights read
from `slanet_plus_step.onnx`. `grparse-table-decoder-check` compares it with
the CPU path on real table crops.

The layout detector (`layout_heron.onnx`: a ResNet, a hybrid encoder and
six decoder layers of deformable attention; `layout_publaynet.onnx` under
`GRPARSE_LAYOUT_MODEL=picodet` lowers too) and the figure classifier
(`figure_classifier.onnx`, an EfficientNet) go through the same lowering.
What their exporter left around the weights and shapes is folded first
(`graph_fold.cpp`: an attention's projections written as one tensor that is
Split and Transposed, a batch size multiplied into Reshape targets), a batch
norm frozen into a Mul and an Add folds into its convolution, and the
detector's own operators are kernels of their own (`kernels_query.cl`):
GridSample, TopK as a rank count with no sort, GatherElements. The device
holds floats only: the indices TopK returns, and the floor division and
modulus the exporter wrote on them, are whole numbers held as floats (exact
up to 2^24), which is why such a graph runs in float and is refused in half.
The detector's second input, the page size its boxes are scaled to, is bound
to 1 x 1 when the graph is lowered (`src/level_zero_model.cpp`) and the
boxes are multiplied by the page's size on the host, the multiplication the
graph ends with. Both models run in float; nothing here has a half option.

Their dense convolutions and linear layers use kernels of their own
(`kernels_split.cl`). A float convolution kernel that walks a layer's terms
one after another is bound by that walk, 2048 input channels being 2048
reads in a row while most of the GPU idles, so a layer's terms are cut into
segments that are summed side by side and added at the end. On the B70 that
took the detector from 54 ms to 28 ms a page and the classifier from 8 ms to
1.8 ms a figure, at the same float results. `grparse-layout-check` and
`grparse-figure-check` in the image are the receipts, as `grparse-ocr-check`
is: each model against ONNX Runtime on CPU on real pages, the working memory
NaN before every call.

Against ONNX Runtime's CPU provider on the 101 acm-text papers (896 pages;
the 96 acm-table papers are among them), the CPU run reading 16 line crops a
call as the GPU path does: the same 39,139 text items, 442 tables, 816
pictures and 485 groups, with every text, cell and box the same. A layout
region's confidence differs by at most 3.7e-4 and a figure's class
confidence by at most 6e-6, and no picture's best class changes (on the
OpenVINO provider the class confidences were off by up to 0.023 and 3 of
the 816 pictures named another class). One text item takes another label:
on one page a `key_value_region` scored 0.5786 overlaps a `text` region
scored 0.5785 on CPU and 0.5788 here, so here `text` comes first, as it did
on the OpenVINO provider.

The detector is slower a page than the OpenVINO provider was, and the
classifier faster. Measured on krick-1 (Arc Pro B70) on 2026-11-30 with the
machine shared, its load average between 29 and 61 during the runs: the
layout engine alone on `tests/data/report_page.png` (`grparse-layout-tool`,
60 repeats, three rounds taken in turn with the previous build) takes a
median of 27.1 to 30.9 ms a page where the provider in single precision
took 20.5 to 21.2, its slowest page 38.6 to 49.2 ms where the provider's
took 135.9 to 354.1. Its session is ready in 0.8 to 1.8 s (2.2 to 4.1 s
with the provider's kernel cache warm, 14.4 s without) and the tool's
process peaks at 0.59 GB of resident memory (1.01 GB). Through the server
on the 101 acm-text papers (896 pages, the two builds run in turn, twice
each), the layout stage's median was 31.2 to 31.6 ms a page (30.8 to
36.3 ms before) and a figure took 4.9 to 5.0 ms (9.5 to 13.6 ms before).
`grparse-graph-profile` (built with the tests) prints a model's time per
call and per operation; of the detector's 26 ms on the GPU, 14 are
convolutions, which run near what the card's float arithmetic gives, and 7
its linear layers.

All of these report `actual="LevelZero"` on `grparse_ort_sessions`
(`model="OCR detection"`, `"OCR direction"`, `"OCR recognition"`,
`"layout"`, `"table structure encoder"`, `"table structure decoder"`,
`"figure classes"`), so on a GPU device no image model builds an ONNX
Runtime session and the OpenVINO provider is not loaded for them. Each
series also carries the device Level Zero opened for the model, by its
`name` and `pci` address (the startup line reads `layout on LevelZero
(GPU: <device name> at PCI 0000:03:00.0), 1 session`), and
`scripts/test/gpu-placement-test.sh` requires that address to be the render
node's card and every model to run on a page. A missing
Level Zero driver, an operator the lowering does not know or a kernel the
driver will not build fails startup, counted as a refusal, and nothing runs
in its place; a device lost mid-run fails the call with `UNAVAILABLE`. On
any other OpenVINO device (`NPU`, `CPU`) the OCR nets, layout and figure
classification stay on the OpenVINO provider and table structure refuses to
start.

The image defaults to `GRPARSE_ORT_EP=openvino` with
`GRPARSE_OPENVINO_DEVICE=GPU`; set the device to `GPU.<n>`, `NPU`, `NPU.<n>`
or `CPU`. Device lists (`AUTO:`, `HETERO:`, `MULTI:`, `BATCH:`) are refused at
startup, because they let OpenVINO move work to its CPU plugin on its own. `GRPARSE_OPENVINO_CACHE_DIR` points the plugin at a
writable directory to keep compiled blobs in, which skips the recompile on
every session create (unset by default: the container runs read-only). On a
GPU device no image model goes through the plugin any more, so nothing is
compiled into it there; on `NPU` and `CPU` it is used as before. Give
it room: the GPU plugin compiles a kernel set per input size, so OCR crops
and turned rasters add blobs continually (2400 files after a handful of
documents); the compose overlay uses a named volume, because a small tmpfs
fills up, and a truncated blob then makes the OpenCL loader abort. The
directory has to be writable by uid 65532: the image ships
`/var/cache/openvino` owned by that user, so a named volume mounted there
inherits the ownership on first use, while a bind mount needs
`chown 65532` on the host. Where
layout runs on the provider its session asks for single precision
explicitly; the plugin's default half precision loses that detector real
detections and drifts its boxes, while the figure classifier and the OCR
nets keep the plugin's own choice there.

### Intermittent IGC failures and VRAM headroom

The krick-1 evidence behind the "Program build failed" crashes turned out to
be VRAM exhaustion, not a code defect: the Arc card reports 30.3 GiB, and a
co-tenant vLLM container started with `--gpu-memory-utilization=0.98` held
29,423 MiB of it (read from `/proc/<pid>/fdinfo` `drm-total-vram0`), leaving
too little for the OpenVINO GPU plugin's on-demand kernel compiles. About
half of service starts died in the JIT compiler (IGC `clBuildProgram`), and a
warm-cache container crashed the same way when a new OCR input size forced a
fresh compile. The openvino flavor therefore needs real VRAM headroom on the
host; a GPU that is full is a configuration error, and no in-process policy
makes room.

What the code does own is the failure policy. Session builds on the
OpenVINO provider retry up to three attempts with short jittered backoff,
one attempt at a time under the process-wide compile gate, and the retries
stay on the GPU. If the build still fails, the openvino flavor fails loudly:
the OCR session build throws and takes startup down with a clear error, and
no model ever silently degrades to CPU. Each refused build is logged in full
and counted in `grparse_ort_ep_fallbacks_total` (the name predates strict
placement; every count is a failed build, not a CPU session), and the only
CPU session under OpenVINO is the table model's declared pin;
`grparse_ort_ep_build_retries_total` counts the retried builds. A rising retry line is the earliest signal that
the host is contended.

The fatal class remains fatal: heap corruption or a `longjmp` across the
stack inside the toolchain kills the process (exit 139) with no exception to
catch. The mitigations for that class are the compile gate (concurrent JIT
compiles from a cold cache are the trigger), a kernel cache on real disk,
and VRAM headroom.

Provider selection is centralized in a small patch to the
RapidOcrOnnx session setup (`patches/rapidocr-session-ep.patch`); the server
refuses to start if a stale dependency cache produced an unpatched build, so
OCR session builds always carry the same retry-and-fail-loudly policy.

The image also includes `grparse-stream-client`, a bidirectional gRPC client
that sends a PDF in chunks and prints each page event as it arrives:

```bash
docker run --rm --network host \
  -v /path/to/document.pdf:/input/document.pdf:ro \
  --entrypoint /usr/local/bin/grparse-stream-client \
  grparse-grparse /input/document.pdf localhost:50051
```

Each `page=` line ends with `ms=`, the milliseconds since the first chunk
went out, and the `complete` line adds `upload_ms`, `first_page_ms` and
`last_page_ms`, so a run shows whether pages arrived as they were recognized
or in one burst at the end. The client deadline is ten minutes; set
`GRPARSE_STREAM_CLIENT_DEADLINE_S` for longer documents.

## End-to-end suite

`e2e/` holds a Playwright suite that drives the whole demo stack through
the nginx front door: the shell and its tabs, one corpus fixture per parser
through the Document tab, the gRParse page stream, every proxied service UI
under `/ui/<name>/`, and the status endpoints. It runs against a stack that
is already up, or as the `e2e` compose profile:

```bash
cd e2e && npm ci && E2E_BASE_URL=http://127.0.0.1:8080 npx playwright test   # existing stack
scripts/stack-e2e.sh                                                          # up -d --wait, then run --rm playwright
NO_GPU=1 scripts/stack-e2e.sh                                                 # CPU overlay; INTEL=1 for OpenVINO
```

Reports land in `e2e/out/` (HTML and JUnit). The script exits with
Playwright's exit code. Details, the fixture tables, and the known red
tests are in [`e2e/README.md`](e2e/README.md).

## Development

The container is the supported build environment. It runs Ubuntu 26.04
with CUDA 13.5.0, cuDNN 9, ONNX Runtime GPU 1.30.0 for CUDA 13, OpenCV 5.0.0
(on arm64 with KleidiCV 26.12, of 2026-12-16), RapidOcrOnnx 1.2.3 C++ sources, and gRPC 1.84.1. These are the newest applicable
upstream versions as of 2026-09-16. RapidOCR 3.9.2 is the current Python package
release; its C++ entry point still directs users to RapidOcrOnnx, whose newest
C++ tag is 1.2.3. The container needs an NVIDIA Container Toolkit-enabled
Docker installation. A CUDA-capable ONNX Runtime build is required for the
provider to exist; a CPU-only runtime cannot activate the GPU.

```bash
GRPARSE_REVISION=$(scripts/revision.sh) docker compose build
scripts/build-image.sh cpu        # or one image by flavor (cuda, cpu, openvino), tagged grparse-local-<flavor>
```

`GRPARSE_REVISION` becomes the image's `org.opencontainers.image.revision`
label, the commit `eval/corpus` records for a run. `scripts/revision.sh`
prints HEAD, with `-dirty` appended when tracked files differ from it, and
nothing outside a git checkout; `scripts/build-image.sh` and
`scripts/stack-e2e.sh` pass it by themselves, and a plain `docker compose
build` without it leaves the label empty.

[docs/CI.md](docs/CI.md) says which checks run when, for a pull request, a merge
and a push to main, and what each of them tests.

Each image Dockerfile has a `seed` stage: one full build in the `deps`
toolchain, pruned to its third-party objects (`scripts/prune-seed.sh`).
`publish-deps.yml` publishes it as
`pipestreamai/grparse-deps:<flavor>-<arch>-<hash>`, where
`scripts/deps-hash.sh` hashes every input that could make a seeded build
differ (the Dockerfile above its seed marker, the cache-mount id, the
FetchContent declarations, `patches/`). The CI and publish image jobs pass
the matching seed as `GRPARSE_DEPS_IMAGE` when it exists
(`scripts/find-seed.sh`), so a fresh runner starts with gRPC and the other
fetched dependencies already built and compiles only this repository; a
change to a seed input builds them inline until its seed is published. A
local `docker build` names no seed and builds exactly as before. A seed
already in the local image store is used without asking the registry, and
Forgejo's runner passes `--no-pull`: its Docker daemon persists between jobs,
so the deps stage sits in its build cache and `/build` stays filled in its
cache mount, and the ~3.4 GB seed pull would only refill a tree that is
already warm.

The first-party sources compile through ccache (`GRPARSE_COMPILER_LAUNCHER`,
set after the last fetched dependency, so the seed's third-party objects keep
their recorded commands). Its directory is a cache mount of its own,
`grparse-ccache-<flavor>-<arch>`, shared by every `GRPARSE_BUILD_CACHE_SCOPE`:
ccache keys each object on its preprocessed source, flags and compiler, so a
fresh scope compiles from verified hits instead of from a reused tree whose
objects can be newer than their sources. A persistent daemon keeps the mount
by itself; a hosted GitHub runner starts empty, so the image jobs carry it in
the Actions cache under `ccache-<flavor>-<arch>-` keys and copy it in and out
of the builder with `scripts/ccache-mount.sh`. Only runs on main store it, and
the compile check on `develop`: what a pull request stores no other one can
restore, and it would push main's out of the 10 GB a repository gets. ccache is installed in the
build stage, below the seed marker, so no seed hash moved for it.

Image job times on GitHub's hosted runners, main, before ccache (seeded
builds; the build step is pull, seed copy, compile and the in-build ctest):

| Job (run) | Job | Build step | Seed pull + unpack | Compile + link | ctest |
|---|---|---|---|---|---|
| ci `cpu-image` (39787774980, 0802516) | 14.3 min | 11.7 min | 61 s | 9.9 min (432 edges) | 21 s |
| ci `cuda-image` (39787774980) | 23.1 min | 20.9 min | 134 s | 16.6 min (464 edges) | 22 s |
| ci `openvino-image` (39787774980) | 21.7 min | 19.6 min | 54 s | 16.7 min (464 edges) | 19 s |
| publish cpu amd64 / arm64 (39787775017) | 22.6 / 12.9 min | 16.7 / 11.7 min | | | |
| publish cuda / openvino (39787775017) | 27.2 / 13.7 min | 24.0 / 11.4 min | | | |
| ci, the same three, 3cc4014 (39774574849) | 18.2 / 22.2 / 25.6 min | | | | |

Right after the nvidia/cuda 13.4.3 bump changed the CUDA seed's inputs, and
before publish-deps.yml (39601315894) had published the new seed, the CUDA
legs took 58.7 min (ci, 39605184214, whose build-stage RUN alone ran 2,767 s)
and 65.8 min (publish, 39605184222); before seeds existed, at `-j2`, every leg
took 48 to 60 min (39362730667). Compiling gRParse is two thirds or more of a
seeded job, and that is the part ccache spares.

The build compiles with `-DGRPARSE_WERROR=ON` and runs the full `grparse`-labelled
CTest set: barcode decoder (QR fixture payload, stride-safe region views),
base64, document assembly (offsets, layout label mapping, region
items), geometry merge (including overflow bounds), layout engine (golden
against the reference detector; skips without the model file), office CV
enrichment (figure boxes scaled into twips, class-gated barcode decode over
mapped page renders), scheduler (page
credits, backpressure, partial digital→OCR merge, layout labelling, page
previews, turned scans re-read upright), orientation recovery (the turn
decision and its cost bound against a fake recognizer), PDF page
source (against a fake PDF backend: contract boxes to raster pixels under
`/Rotate` and CropBox offsets, the OCR-skip gate, the missing-backend
precondition, concurrent access, two-column reading order), Prometheus exporter (exact text rendering, cumulative
histogram, live loopback scrapes with the 404/405/500 doors), raster page
source (in-memory PNG/JPEG decode, BGR
normalization, decode-failure surfacing), reading order (XY-cut multi-column,
determinism), region geometry (center-containment binding, raster clipping,
zero-copy crops), resource pool, table structure (geometry grids, cell
binding, region crops), streaming/unary contract tests, and an anti-drift
battery: one collector input assembling to identical canonical JSON twice
over, geometry reading order and picture anchoring independent of the order
the collector reported items in, the repair pass reaching its fixed point in
one run and reaching the same one from any report order, and the office data
contract (one chart picture with exactly one bound data table and one
caption, sheet header marks with their merge spans intact, the mimetype
ladder stamped on the origin as typed fields with a typed claim behind them,
and no typed fact degraded into a colon-keyed custom field). Third-party dependencies register their own CTest
suites, so the label filter is what keeps `ctest` scoped to this project:

```bash
ctest --test-dir /build --output-on-failure -L grparse -LE "stack|eval|bench" -j 4
```

Every test in the `grparse` suite also carries exactly one tier label
(`cmake/TestTiers.cmake`; the `ctest-tiers` test fails on a test with none or
two), and `CMakePresets.json` names the filters (`ctest --preset pr` and so on
against the `default` configure preset's `build/`):

| Tier | What it needs | Where it runs | Skips to read |
|---|---|---|---|
| `unit` | nothing: pure functions on fixtures | every image build, so every pull request to main (`pr` preset) | none |
| `loopback` | an in-process gRPC server, fake backend or loopback HTTP | every image build, so every pull request to main | none |
| `models` | the files under `models/` | every image build; they pass only on `cpu-image`, which provides the models and sets `GRPARSE_TEST_REQUIRE_MODELS=1` (`models` preset) | cuda and openvino builds skip these four |
| `embeddings` | the embedding model bundle (`GRPARSE_EMBEDDING_TEST_MODELS`) | skip inside every image build; the openvino CI job runs both through the shipped binaries afterwards | all three, in-build |
| `emulators` | fake-gcs, Azurite, RustFS, grpc-enrich and an emulated VLM; a document repository for `repository-target-e2e-test` | skip inside every image build; `cpu-image` runs the storage, remote source and chart suites afterwards from the e2e image with the emulators up; `repository-target-e2e-test` runs by hand against a repository (`GRPARSE_E2E_REPOSITORY`) | all four, in-build |
| `stack` | a docker compose stack | nightly (`nightly` preset), only the suites `GRPARSE_STACK_SUITES` names (`scripts/test/stack-suite.sh`); never in an image build | every one not named |
| `eval` | a running stack and an oracle (`vlm-oracle-eval`, `structural-scorecard`) | nightly and release | without `GRPARSE_TARGET`/`VLM_ENDPOINT` |
| `bench` | timing on fixed fixtures (`grparse-bench`, below) | nightly, enforced; every image build compiles it but never runs it | without `GRPARSE_BENCH_ENFORCE=1` |

`ctest -N -L stack` lists the seven compose-stack suites (`stack-e2e`,
`s3-corpus-eval`, `ocr-presets-e2e`, `embedding-rpc`, `compose-preflight`,
`observability-compose`, `gpu-placement`); `gpu-placement` needs an Intel GPU
host (krick-1), `GRPARSE_STACK_OPENVINO_IMAGE` and `GRPARSE_STACK_MODELS_DIR`,
and fails rather than skips without a render node; each runs exactly as its script runs by hand, the
wrapper only decides whether it runs. The `release` preset sets
`EVAL_REQUIRE=1`, `GRPARSE_BENCH_ENFORCE=1`, `GRPARSE_TEST_REQUIRE_MODELS=1`
and `GRPARSE_STACK_SUITES=all`, so a skip there is a failure. Every image build
also passes its ctest JUnit file to `scripts/check-skips.sh` with the tiers it
may skip (`GRPARSE_EXPECTED_SKIPS`; cuda and openvino `models,embeddings,emulators`,
cpu `embeddings,emulators` when CI provides the models), so a test that
skips outside those tiers, by a missing fixture or a mis-set variable, fails
the build with its name.
`.github/workflows/nightly.yml` runs the stack tier every night on a
self-hosted runner that has docker compose (Forgejo's `heavy` runner; on
GitHub only once `vars.NIGHTLY_RUNS_ON` names a registered self-hosted runner
label, so no hosted minutes are spent).

Two CMake options exist for local work: `-DGRPARSE_WERROR=OFF` relaxes the
warning gate, and `-DGRPARSE_SANITIZE=address` (or `thread`, `undefined`, or a
comma-separated list) instruments the gRParse targets. ThreadSanitizer cannot
start under `docker build`, which does not allow disabling ASLR; build the test
binaries there and run them with
`docker run --security-opt seccomp=unconfined`. The scheduler, resource pool,
and PDF page source tests are the concurrency-carrying ones and are expected to
be ThreadSanitizer-clean. The whole `grparse` suite is AddressSanitizer- and
UndefinedBehaviorSanitizer-clean, with every leak reported. An
AddressSanitizer build links `tests/support/known_leaks.cpp` into its tests,
which runs `curl_global_init` before `main`, where LeakSanitizer does not
look: OpenSSL keeps the state that leaves for the life of the process, once,
not per page or per request. Under `undefined`, the tests that include
protobuf's MessageDifferencer header build without the null and nonnull
checks, which GCC otherwise rejects in abseil's constexpr code.
Generated protobuf and
gRPC sources stay inside the build directory and are not committed; the
document messages live in a single canonical `document.proto`.
`parse_types.proto` imports two vendored collector contracts for the typed
rules it carries (`ebcdic_layout`, `lol_html_options`): a client that stages
the contract protos also stages `collectors/ebcdic.proto` as
`ai/pipestream/ebcdic/v1/ebcdic.proto` and `collectors/lolhtml_types.proto`
and `collectors/lolhtml_service.proto` under `lolhtml/v1/` (as
`types.proto` and `lolhtml_service.proto`), the way `examples/clients/*/generate.sh` do.

### Benchmarks

`grparse-bench` (`tests/bench/`, #251) is the `bench` tier: seven cases over
fixed in-memory fixtures and files in the repository, with nothing to download
and no network. They are
`ttfp_inspector_fast_path` (a 200-page text PDF through
`StreamProcessDocument` against a fake PDF backend and a fake inspector;
ns/op is the time to the first `PageData`, items/s is pages per second over
the whole stream), `assembly_200_pages`, `fold_and_delta`, `render_exports`,
`sniff_corpus` (every file in `tests/golden/corpus`), `base64_10mib` and
`chunk_long_line` (the hybrid chunker over a 15,000-word line). Each case
prints one line, `name ns/op items/s` and its ratio to
`tests/bench/baseline.textproto`. That file is a typed `BenchBaseline`
(`tests/bench/bench_baseline.proto`) in protobuf text format.

```bash
ctest --test-dir build -L bench -V                           # print the numbers; skips (77)
GRPARSE_BENCH_ENFORCE=1 ctest --test-dir build -L bench -V   # fail a case slower than baseline x 1.5
```

Without `GRPARSE_BENCH_ENFORCE=1` the run prints its numbers and reports a
skip, so an unenforced run never claims that it passed. The nightly
workflow's `bench` job runs it enforced on the self-hosted runner and
uploads the printed numbers (`ctest-bench.log`) and the measured run in the
baseline's format (`measured.textproto`, from
`GRPARSE_BENCH_REPORT=<path>`). Pull requests only compile it, as part of
`grparse-tests`. `bench-baseline-test`, a unit test, fails the image build
when the baseline does not parse or misses a case.

To re-baseline, run the bench on the machine whose numbers the gate should
hold, and say why in the commit-style reason, as the scorecard's baseline
rule asks:

```bash
build/grparse-bench --record --reason "<commit>: why the numbers moved"
```

This rewrites `tests/bench/baseline.textproto` in place (`--baseline PATH`
writes another file). Commit it with the change that moved the numbers. The
first baseline came from a cloud container, which is not stable hardware.
Re-record it on the self-hosted runner (#258) before the gate's 1.5x margin
means much.
