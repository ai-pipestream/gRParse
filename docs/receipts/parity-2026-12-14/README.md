# docling #5621, docling-core #1127, typed extraction contract

Date: 2026-12-14 (America/New_York). Branch parity-2026-12-14.
Checked against docling main 180f9de7 (contains 0f18deff) and docling-core 3993800.

## Change

A. docling #5621: `document.proto` `VLM_STOP_REASON_REPETITION = 6`. vLLM
`finish_reason` "repetition" maps to it in gRParse `vlm_stop_reason`,
grpc-vlm-convert (a short page: PAGE_WARNING_CODE_GENERATION_TRUNCATED) and
grpc-enrich `VlmClient`. `GenerationTruncation.REPETITION` stays the streaming
flag. The wider upstream finish_reason table is a documented follow-up in
docs/DOCLING-PARITY.md, not done.

B. docling-core #1127: `RenderOmissions.untimed_cues = 10`,
`untimed_cue_refs = 11` (on the VTT ExportOmissions entry), and
`VttCueOrderError` (INVALID_ARGUMENT) with core's message. The DocLang reader
rule does not apply: gRParse has no DocLang reader (.dclx goes to grpc-xml).

C. Typed extraction contract on ai.pipestream.parse.v1 (recursive JsonValue,
no Struct, no JSON strings, `extraction_preset_raw`, `torch_dtype_raw`) and
`ParseService.ExtractSource`, which answers UNIMPLEMENTED.

## Sibling sweep (document.proto, Forgejo PRs merged on green CI)

| repo | Forgejo PR | merge commit |
|---|---|---|
| grpc-ebcdic | #26 | 28a6743070e3569172b8e7d48a73168469b0c549 |
| grpc-email | #32 | 182cc8421757469fd5d2a4529160bb7be433cd01 |
| grpc-epub | #33 | fd851e0e3eab5b9ceadfd0aa39e3f8c3f47ddc26 |
| grpc-libreoffice | #35 | 1628e05a019f5007cacbbb22f544a310763db98c |
| grpc-markup | #35 | 38a7b0cfd2cacff98b2fb7e65157238abbd1a58f |
| grpc-lighton-ocr | #9 | 32a05681796bd10b12fffe20c22cfce9722b0587 |
| grpc-xml | #25 | 8563d2a45afadcfc279a81ed46d9f6bfdc991246 |
| grpc-pdf-inspector | #49 | 4948941bf8c67c897cee2c10d763c49fda4e4bcf |
| grpc-enrich | #29 | 7db8bf05db7989520d54f1075db13c5f007abbc9 |
| grpc-vlm-convert | #49 | b91c43b2e60956783fa4d16b67950b85689ebd4c |
| grpc-asr | #19 | 8780b53ef3d0626e3eea9db82e53ae895dd10373 |

Pinned in collectors/PINS.tsv.

## Receipts

- buf-breaking-gate.txt: gate self-test 6 passed, 0 findings vs main bd21da8b, buf build OK.
- ctest-cpu-image.txt: scripts/build-image.sh cpu on krick-1, 165 tests, 0 failed, 11 skipped (allowed tiers), check-skips passed.
- vendored-protos.txt: every vendored copy byte-equal at its pin, plus the self-test.
- grpc-vlm-convert-build.txt: local image build of the sibling branch, ctest 14/14, smoke OK.
- grpc-enrich-gradle.txt: gradle build of the sibling branch, 402 test cases, 0 failures.
