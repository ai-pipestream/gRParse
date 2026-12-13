# ASR registry ids and asr_preset (docling slim 2.158.0, #5546)

Date: 2026-12-11 (America/New_York). Branch parity/asr-preset-2026-12-11.

## Change

A. `AsrModelType` carries all 74 members of docling v2.158.0's AsrModelType
(the keys of its ASR preset registry). 28 were missing and are added at new
tags 49 to 76, named after the docling id in upper case. `WHISPER_NATIVE = 13`
and `WHISPER_S2T = 14` stay engine selectors. No tag moves. grpc-asr carries
the same tags (grpc-asr #18); `asr-mlx-audio-test` and `asr-preset-test`
compare the two enums name by name and number by number.

B. `ConvertDocumentOptions.asr_preset = 89` (`AsrPreset`, optional) and
`asr_preset_raw = 90` (optional string). 88 was the highest field on main
3d4d0af1. `AsrPreset`: UNSPECIFIED 0, DEFAULT 1, then the 74 registry ids in
registry order at tags 2 to 75.

- A typed preset other than DEFAULT sets `model_type`; DEFAULT forwards no
  model, the deployment model applies; a raw id goes out as `model_type_raw`.
- Rejections are INVALID_ARGUMENT with a typed OptionRejection: UNKNOWN_VALUE
  (typed UNSPECIFIED or outside the enum), INVALID (empty raw, or a raw name
  the enum has), CONFLICT (typed and raw together, or a preset beside an
  asr_options model or engine selector).
- A preset grpc-asr cannot run is UNIMPLEMENTED from grpc-asr, never another
  model. A downstream INVALID_ARGUMENT passes through the same way.
- Not done here: serve's own asr_preset field (needs the serve sync) and the
  #5621 repetition change.

Code: src/asr_preset.{h,cpp}, resolve_collector_rules in src/source_parse.cpp.

## Siblings

| repo | PR | merge SHA | local checks |
| --- | --- | --- | --- |
| grpc-asr | #18 | 6e00fe7ecf14227c1488810b53fc8478d68b76e3 (merged 2026-12-11 21:50 ET, 4 CI checks green) | 21 ctest passed 0 failed (local CUDA image grpc-asr:cuda-1211, label asr), smoke OK |

collectors/asr_service.proto and the web-demo peer copy are byte-identical to
the grpc-asr merge commit; collectors/PINS.tsv points at it.

## Tests

- ctest-cpu-image.txt: Dockerfile.cpu build with in-build ctest -L grparse:
  161 tests, 0 failed, 11 skipped (models, embeddings, emulators tiers).
- asr-preset-test (8 checks): the 74 docling ids against the descriptors and
  the 28 new tags, grpc-asr tag parity, the preset table for all 75 ids,
  field numbers, wire bytes and presence, every rejection (all 75 raw names,
  8 selectors x 3 preset kinds), resolved options for every preset, and
  forwarding through a fake grpc-asr peer (74 typed presets, default, raw,
  UNIMPLEMENTED and INVALID_ARGUMENT passthrough).
- buf-breaking-gate.txt: self-test 6 checks passed; 0 findings against main.
- vendored-protos.txt: collectors/PINS.tsv asr_service.proto row moved to the
  grpc-asr merge commit 6e00fe7e. scripts/test/vendored-protos-test.sh:
  57 pinned copies match, self-test ok. collectors/asr_service.proto and the
  web-demo peer copy were already byte-identical to 6e00fe7e (sha256
  a50cae19...), so neither was re-copied.
- ctest-cpu-image-pin.txt: Dockerfile.cpu rebuild with the pin moved:
  161 tests, 0 failed, 11 skipped (allowed tiers); asr-preset-test passed.
- grpc-asr-cuda-smoke.txt: scripts/smoke-test.sh on grpc-asr:cuda-1211
  (built from 6b00670d, the #18 head; same proto bytes as 6e00fe7e): OK.
