# TrackSource times optional (DoclingDocument schema 1.13.0, #551)

Date: 2026-12-07 / 2026-12-08 (America/New_York). Branch
parity/schema-1.13-tracksource-2026-12-07.

## Change

docling-core v2.110.0 (#1125) makes TrackSource start_time and end_time
optional: an untimed cue has neither, a source with only one is invalid.
document.proto now declares `optional double start_time = 1;` and
`optional double end_time = 2;`. Same tags and wire type.

- Unset means untimed everywhere; a set 0 is a timing at the origin.
- Canonical JSON leaves unset times out (docling exclude_none).
- WebVTT leaves untimed cues out, as core #1125 does.
- DocLang writes untimed cue blocks without timestamp tokens; a track with
  an untimed cue keeps document order; a block without timestamps parses to
  an untimed cue.
- Validation: both or neither; finite and order checks only when timed.

## Accepted buf breaking finding

`buf breaking` with the FILE rule reports FIELD_SAME_CARDINALITY on
TrackSource fields 1 and 2 (implicit to explicit presence). Kristian Rickert
accepted it on 2026-12-07 in #551: the change is wire-compatible, and an old
writer that omitted a 0 start reads back as unset.

buf v2 cannot ignore a single field (ignore_only is per rule and file), so
CI runs scripts/buf-breaking-gate.py instead of a bare `buf breaking`. It
keeps the FILE rule, lets through only the two exact findings listed in the
script (rule, file, message, issue), and fails on anything else, including
new findings on the same file. Output: buf-breaking-gate.txt.

Siblings vendor document.proto byte-identical (scripts/test/vendored-protos-test.sh).
Those whose CI runs buf breaking waive FIELD_SAME_CARDINALITY for the
vendored document.proto only, in buf.yaml, pointing back to this gate.

## Fleet sweep (sibling PINs)

collectors/PINS.tsv rows for document.proto now point at the sibling merge
commits that carry the optional TrackSource times. Vendored-protos against
GitHub: 57 pinned copies match.

| sibling | Forgejo PR | merge SHA | local checks |
| --- | --- | --- | --- |
| grpc-ebcdic | #22 | 9baf2c4d0d | 147 passed 0 failed |
| grpc-xml | #21 | 6759b880c2 | 284 passed 0 failed |
| grpc-epub | #24 | 44d08811d4 | 213 passed 0 failed |
| grpc-email | #30 | 2beff61391 | 274 tests 0 failures |
| grpc-enrich | #27 | ec3e1efd17 | 401 tests 0 failures |
| grpc-markup | #31 | 75b7d85269 | 422 passed 0 failed |
| grpc-pdf-inspector | #39 | 83e2afe5ba | 1445 passed 0 failed |
| grpc-vlm-convert | #40 | 9b2c184787 | 14 ctest 0 failed, smoke OK |
| grpc-asr | #16 | 8adeca5559 | 36 ctest 0 failed (models), smoke OK |
| grpc-lighton-ocr | #8 | 0ab38c2c79 | 4 ctest 0 failed, smoke OK |
| grpc-libreoffice | #33 | d4e8a33b1c | 6 ctest 0 failed, smoke OK |

## Tests

ctest-c2101aeb.txt: CPU image build at c2101aeb (Dockerfile.cpu,
GRPARSE_WERROR=ON), `ctest -L grparse -LE "stack|eval|bench"`: 153 tests,
0 failed, 11 skipped (model, embedding and emulator tiers; check-skips
passed). New track-schema-113-test: untimed round trip, timed cue at
exactly 0.0 keeps presence, mixed timed and untimed track, one time only
rejected.
449e1c0d after that build is `buf format` on document.proto, whitespace
only. ctest-449e1c0d.txt: rebuild at 449e1c0d-dirty (PINS + this receipt
only; no C++ change): 153 tests, 0 failed, 11 skipped. Gate and
vendored-protos self-tests: ok.
