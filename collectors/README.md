# Vendored collector contracts

Each file here is copied byte-identical from its collector repository and is
never edited in this repo; the collector owns its wire contract. To update,
re-copy the file and rebuild.

| File | Source of truth |
|---|---|
| `asr_service.proto` | grpc-asr `proto/ai/pipestream/asr/v1/asr_service.proto` |
| `email_service.proto` | grpc-email `proto/ai/pipestream/email/v1/email_service.proto` |
| `xml.proto`, `xml_service.proto` | grpc-xml `proto/ai/pipestream/xml/v1/` |
| `ebcdic.proto`, `ebcdic_service.proto` | grpc-ebcdic `proto/ai/pipestream/ebcdic/v1/` |
| `epub_types.proto`, `epub_service.proto` | grpc-epub `proto/ai/pipestream/epub/v1/` (`types.proto` is renamed here to stay unambiguous; it stages back to `ai/pipestream/epub/v1/types.proto`) |
| `markup.proto`, `markup_service.proto` | grpc-markup `proto/ai/pipestream/markup/v1/` |
| `lolhtml_types.proto`, `lolhtml_service.proto` | grpc-lol-html `proto/lolhtml/v1/` (`types.proto` is renamed here to stay unambiguous; it stages back to `lolhtml/v1/types.proto`) |
| `warc.proto`, `warc_service.proto` | The `fastwarc-grpc` crate on crates.io, version 2.1.0, `proto/fastwarc/v1/` (published from chatnoir-resiliparse `fastwarc-grpc/`; 2.1.0 added `AUTO_DECODE_NONE` and made transfer decoding the default; the ai-pipestream fastwarc-grpc repo carries the same bytes and pins the same version in its image). Stages back to `fastwarc/v1/` |
| `pdf_types.proto`, `pdf_service.proto` | grpc-pdf-inspector `proto/ai/pipestream/pdf/v1/` (`types.proto` is renamed here to stay unambiguous; it stages back to `ai/pipestream/pdf/v1/types.proto`) |
| `calamine_types.proto`, `calamine_service.proto` | grpc-calamine `proto/calamine/v1/` (`types.proto` is renamed here to stay unambiguous; it stages back to `calamine/v1/types.proto`. The package is `calamine.v1`, not `ai.pipestream.*`. Copied from that repo's GitHub `main`, which carries the fleet port, the UiInfo block, and the `row_gap` event; `development` is behind it) |
| `enrich_service.proto` | grpc-enrich `proto/ai/pipestream/enrich/v1/enrich_service.proto` (the chart derender leg, `GRPARSE_ENRICH_TARGET`; an enrichment peer rather than a collector, dialed after the merge) |
| `vlm_convert.proto` | grpc-vlm-convert `proto/ai/pipestream/vlm/v1/vlm_convert.proto` (the `PROCESSING_PIPELINE_VLM` body producer, `GRPARSE_VLM_CONVERT_TARGET`; a peer dialed instead of the CV path) |
| `lighton_ocr.proto` | grpc-lighton-ocr `proto/ai/pipestream/lightonocr/v1/lighton_ocr.proto` (the `PROCESSING_PIPELINE_VLM` body producer for the LightOnOCR model when `GRPARSE_LIGHTON_TARGET` is set, `src/collectors/lighton_collector.cpp`). Its `document.proto` copy is this repo's, pinned like every sibling's; no second copy lives here |
| `turbo_analysis.proto`, `turbo_typed_annotations.proto`, `turbo_search_projection.proto`, `turbo_analyze_query.proto`, `turbo_rerank_highlight.proto`, `turbo_pii_policy.proto` | turboembed `server/proto/` (package `turbo.result.v1`; the embedding backend behind `GRPARSE_TURBOEMBED_TARGET`, `src/embeddings/turboembed_backend.cpp`, which calls `AnalysisService.Capabilities` and the bidirectional `AnalyzeStream`). The six files import one another by bare file name, so they keep their names here and stage at the root of the proto tree. An embedding peer, not a collector |
| `unlimited_ocr.proto` | grpc-unlimited-ocr `proto/ai/pipestream/unlimitedocr/v1/unlimited_ocr.proto` (explicit whole-document OCR, folded Document and per-page generation traces) |
| `opennlp_document.proto` | apache/opennlp-sandbox branch `OPENNLP-1833-grpc-expansion`, `opennlp-grpc/opennlp-grpc-api/src/main/proto/org/apache/opennlp/grpc/v1/opennlp_document.proto` (stages back to `org/apache/opennlp/grpc/v1/`; package `org.apache.opennlp.grpc.v1`). The reverse of the others: `document.proto` imports it, so `Document.analyses` can keep an OpenNLP analysis verbatim. Every place that stages `document.proto` stages this file beside it, and a collector that re-copies `document.proto` copies this file too |
| `opennlp_annotations.proto` | The strongly typed companion of `opennlp_document.proto`, same directory and package (draft: OpenNLP branch `OPENNLP-1833-typed-annotations`). `Document.analyses` carries its `OpenNlpAnnotations` as the `opennlp_annotations` arm; it is staged wherever `opennlp_document.proto` is |

A copy that is not byte-identical is worse than no copy: the tests dial fakes
built from these same generated stubs, so a skewed field number agrees with
itself all the way to production. `tests/warc_stub_wire_test.cpp` guards the
fastwarc pair by decoding hand-written wire bytes; a pair that carries real
traffic deserves the same.

`PINS.tsv` makes the rule a CI check (#246): one row per copy (`file`, owning
`repo`, `path` there, `commit`), the backend contract under `backends/`, the
document repository contract under `repository/` (`repository/README.md`) and
every sibling's `document.proto` copy included, and
`scripts/test/vendored-protos-test.sh` fetches each owner's file at its pinned
commit and fails with the diff on any byte of difference. Re-vendoring is two
moves in one commit: copy the file, move its pin. A `document.proto` change
moves the sibling pins as the fleet sweep lands in each repo. The two OpenNLP
files are pinned to the grpc-asr copy, the fleet's vendored copy of the
opennlp-sandbox branch above. The same CI job runs `buf breaking` over the
staged protos against the pull request's base, so a renumbered or removed
field fails even where every copy agrees. A field leaves the contract only
with both its number and its name reserved.

Every one of these except the lol-html, fastwarc, and calamine pairs
imports `ai/pipestream/document/v1/document.proto`, which
resolves to this repository's own `document.proto` — the fleet-wide source of
truth the collectors vendored in the first place. (The calamine contract
carries no document event: its typed streams fold into a Document
client-side, in `src/collectors/calamine_collector.cpp`.) If a copy stops compiling
against it, the collector's vendored document.proto has drifted; fix that
there, not here.
