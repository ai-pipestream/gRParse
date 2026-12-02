# Receipts: docling-slim 2.155.0 parity (2026-11-30)

Built on krick in `pipestreamai/grparse-deps@sha256:1da6c2835d4314ed374a8de9f7e8292d84d0a99a54d4569aea9da7e7d59597d1`:
`cmake -G Ninja -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=ON -DGRPARSE_WERROR=ON -DGRPARSE_ORT_PACKAGE=cpu -DOpenCV_DIR=/opt/opencv/lib/cmake/opencv5`,
then `ctest -L grparse -LE "stack|eval|bench" -j16` and `scripts/check-skips.sh`.

| File | Tree | Result |
|---|---|---|
| ctest-base-eb5c2bd.txt | origin/main eb5c2bd | build 0, 135 tests, 124 passed, 11 skipped, 0 failed, check-skips 0 |
| ctest-794ed7b.txt | 794ed7b (built from the working tree before commit; only docs/DOCLING-PARITY.md changed after the build started) | build 0, 137 tests, 126 passed, 11 skipped, 0 failed, check-skips 0 |
| ctest-990a230.txt | 990a230 (grpc-vlm-convert 298fcd22463d33d401778b95dea7b59b71969400 vendored; #512, #513, #519) | proto-contract 0, build 0, 137 tests, 126 passed, 11 skipped, 0 failed, check-skips 0 |
| ctest-e94cdc6.txt | e94cdc6 (StreamProcessDocument, PDF page_document slices, and enrich ChartTable TableCell offset rejection; #514) | build 0, 137 tests, 126 passed, 11 skipped, 0 failed, check-skips 0 |
| webvtt-f896b57.txt | f896b57 + grpc-markup 019713d (merged dbe97cb; WebVTT #1031, #1088, #1029, #1066, WEBVTT title promotion, live round-trip; #515) | grpc-markup cargo test 0, gRParse build 0, 138 tests, 127 passed, 11 skipped, 0 failed, check-skips 0, live e2e 0 |
| dclx-0d35650.txt | 0d35650 + grpc-xml 6a3d06f (merged 65c60f1; dclx #1080 and #993 write/load parity, live round-trip; #516) | grpc-xml cargo test 0, gRParse build 0, 139 tests, 128 passed, 11 skipped, 0 failed, check-skips 0, live e2e 0 |

The 11 skips are the model, embedding and emulator tiers (no pinned models or
emulators on krick); CI runs them.

New tests: `slim-2155-options-test` (descriptors, wire bytes, round trips,
preset and doclang validation, prompt, forward), `table-cell-offsets-test`
(offset rules, grid and unplaced cells, collector rejection), `webvtt-parity-test`
(loopback and live grpc-markup WebVTT header/block/whitespace/span-newline/sort
parity and WEBVTT title promotion), `dclx-archive-parity-test`
(dclx blank/offset/sparse page write and in-memory grpc-xml load round-trips), and
vlm-convert-test `verify_granite_v2_and_doclang_tasks_reach_the_peer`,
`verify_a_page_with_an_invalid_table_cell_fails_that_page`.
