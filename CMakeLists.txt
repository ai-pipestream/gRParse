cmake_minimum_required(VERSION 3.20)
project(gRParse VERSION 0.3.0 LANGUAGES CXX C)

include(CTest)

# C++23: the newest published standard with complete GCC 15 support.
# zxing-cpp 3.x requires at least C++20 in its public headers.
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
# The sources use <print> (absent from GCC 13's libstdc++) and the "{:?}"
# debug format spec (absent before GCC 15's); fail here rather than forty
# minutes into the build.
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 15)
  message(FATAL_ERROR
    "gRParse needs GCC 15 or newer (found ${CMAKE_CXX_COMPILER_VERSION}); "
    "build in the image toolchain (Dockerfile.cpu --target deps)")
endif()
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
# Everything links statically into the two binaries; the only shared libraries
# the runtime image stages are ONNX Runtime's (cmake/Dependencies.cmake).
# Pinned OFF because gRPC 1.83.0's CMake flips the default when it is left
# unset, which produced a green build whose server could not load its own
# libraries.
set(BUILD_SHARED_LIBS OFF)

option(GRPARSE_WERROR "Treat warnings in gRParse code as errors" OFF)
set(GRPARSE_SANITIZE "" CACHE STRING
  "Sanitizers for gRParse targets: address, thread, undefined (comma separated)")

# Applied to first-party targets only; fetched dependencies keep their own flags.
# gRPC pulls its own and abseil's headers in with -I rather than -isystem, so
# any warning they trip is reported against our translation units.  -Wpedantic
# (abseil's __int128), -Wshadow, and deprecation notices therefore stay off or
# non-fatal; everything -Wall/-Wextra covers is an error under GRPARSE_WERROR.
add_library(grparse_flags INTERFACE)
target_compile_options(grparse_flags INTERFACE -Wall -Wextra -Wnon-virtual-dtor)
if(GRPARSE_WERROR)
  target_compile_options(grparse_flags INTERFACE -Werror -Wno-error=deprecated-declarations)
endif()
if(GRPARSE_SANITIZE)
  target_compile_options(grparse_flags INTERFACE
    -fsanitize=${GRPARSE_SANITIZE} -fno-omit-frame-pointer -g)
  target_link_options(grparse_flags INTERFACE -fsanitize=${GRPARSE_SANITIZE})
  # GCC's null, nonnull-attribute and returns-nonnull-attribute checks imply
  # -fno-delete-null-pointer-checks, under which abseil's constexpr
  # function-pointer comparisons are "not a constant expression"; protobuf's
  # MessageDifferencer header instantiates them. Translation units that include
  # that header build without the three checks.
  if(GRPARSE_SANITIZE MATCHES "undefined")
    file(GLOB_RECURSE GRPARSE_DIFFERENCER_SOURCES
      "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/*.cpp")
    foreach(source IN LISTS GRPARSE_DIFFERENCER_SOURCES)
      file(STRINGS "${source}" uses_differencer REGEX "message_differencer\\.h")
      if(uses_differencer)
        set_source_files_properties("${source}" PROPERTIES COMPILE_OPTIONS
          "-fno-sanitize=null,nonnull-attribute,returns-nonnull-attribute")
      endif()
    endforeach()
  endif()
endif()

include(cmake/Dependencies.cmake)

include(cmake/Contracts.cmake)

# STATIC explicitly: a dependency's CMake can flip the ambient
# BUILD_SHARED_LIBS default, and a shared grparse_core would be invisible to
# the Dockerfile's runtime-closure staging (its ldd pass runs without the
# build tree mounted).  gRPC 1.83.0 did exactly that: green build, image
# whose server could not load libgrparse_core.so.
add_library(grparse_core STATIC
  src/barcode_decoder.cpp
  src/base64.cpp
  src/call_executor.cpp
  src/collector_coordinator.cpp
  src/confluence_storage.cpp
  src/confluence_storage_format.cpp
  src/confluence/storage_blocks.cpp
  src/confluence/storage_fold.cpp
  src/confluence/storage_node.cpp
  src/confluence/storage_parser.cpp
  src/confluence/storage_table.cpp
  src/confluence/storage_text.cpp
  src/docling_map.cpp
  src/office_fold/anchor_index.cpp
  src/office_fold/annotation_fold.cpp
  src/office_fold/arena.cpp
  src/office_fold/table_fold.cpp
  src/office_fold/attachments.cpp
  src/office_fold/chart_fold.cpp
  src/office_fold/fold_base.cpp
  src/office_fold/form_fold.cpp
  src/office_fold/grid_cells.cpp
  src/office_fold/integrity_check.cpp
  src/office_fold/latex_accents.cpp
  src/office_fold/latex_scripts.cpp
  src/office_fold/latex_symbols.cpp
  src/office_fold/list_nesting.cpp
  src/office_fold/object_fold.cpp
  src/office_fold/page_fold.cpp
  src/office_fold/run_text.cpp
  src/office_fold/shape_fold.cpp
  src/office_fold/shape_meta.cpp
  src/office_fold/sheet_fold.cpp
  src/office_fold/sheet_header_band.cpp
  src/office_fold/starmath_latex.cpp
  src/office_fold/starmath_tokens.cpp
  src/office_fold/starmath_words.cpp
  src/office_fold/value_convert.cpp
  src/office_fold/writer_fold.cpp
  src/office_fold/writer_inline.cpp
  src/document_merge.cpp
  src/workbook_cells.cpp
  src/json_reader.cpp
  src/structured_data.cpp
  src/image_ref.cpp
  src/warning.cpp
  src/document_repair.cpp
  src/document_repair/continuations.cpp
  src/document_repair/joined_texts.cpp
  src/document_repair/hyphenation.cpp
  src/document_repair/running_furniture.cpp
  src/document_repair/text_retirement.cpp
  src/structure_repair.cpp
  src/epub_book.cpp
  src/document_render.cpp
  src/render/renderer_base.cpp
  src/render/json_key_order.cpp
  src/render/load_normalization.cpp
  src/render/display_width.cpp
  src/render/markdown_text.cpp
  src/render/text_class.cpp
  src/render/value_repr.cpp
  src/render/meta_repr.cpp
  src/render/table_markdown.cpp
  src/render/canonical_json_writer.cpp
  src/render/canonical_json_labels.cpp
  src/render/canonical_json_renderer.cpp
  src/render/markdown_walk.cpp
  src/render/markdown_renderer.cpp
  src/render/html_renderer.cpp
  src/render/gdocs_renderer.cpp
  src/render/doctags_renderer.cpp
  src/render/doclang_renderer.cpp
  src/render/doclang_track.cpp
  src/render/dclx_renderer.cpp
  src/render/picture_image.cpp
  src/render/vtt_renderer.cpp
  src/render/latex_packages.cpp
  src/render/latex_renderer.cpp
  src/render/latex_text.cpp
  src/collectors/asr_audio_fold.cpp
  src/collectors/asr_collector.cpp
  src/collectors/calamine_collector.cpp
  src/collectors/collector_support.cpp
  src/collectors/ebcdic_collector.cpp
  src/collectors/excel_serial.cpp
  src/collectors/unlimited_ocr_collector.cpp
  src/collectors/email_collector.cpp
  src/collectors/epub_collector.cpp
  src/collectors/fastwarc_collector.cpp
  src/collectors/lol_html_collector.cpp
  src/collectors/lol_html/html_text.cpp
  src/collectors/lol_html/lol_html_element.cpp
  src/collectors/lol_html/lol_html_fold.cpp
  src/collectors/lol_html/lol_html_instances.cpp
  src/collectors/lol_html/lol_html_page.cpp
  src/collectors/markup_collector.cpp
  src/collectors/pdf_collector.cpp
  src/collectors/xml_collector.cpp
  src/collector_endpoints.cpp
  src/parse_support.cpp
  src/input_format.cpp
  src/gzip_head.cpp
  src/mediawiki_input.cpp
  src/source_parse.cpp
  src/source_parse/collector_plan.cpp
  src/source_parse/cv_collector.cpp
  src/source_parse/heading_options.cpp
  src/source_parse/option_checks.cpp
  src/source_parse/option_resolution.cpp
  src/source_parse/parse_identity.cpp
  src/source_parse/parse_inputs.cpp
  src/source_parse/picture_description_options.cpp
  src/source_parse/post_merge.cpp
  src/source_parse/vlm_option_checks.cpp
  src/conversion_outputs.cpp
  src/task_registry.cpp
  src/vlm_custom_options.cpp
  src/preset_options.cpp
  src/form_field_keying.cpp
  src/asr_preset.cpp
  src/selector_types.cpp
  src/embedding_model_validation.cpp
  src/table_cell_offsets.cpp
  src/table_grid_shape.cpp
  src/track_validation.cpp
  src/iwork/cell_format.cpp
  src/iwork/iwa_stream.cpp
  src/iwork/iwa_tables.cpp
  src/iwork/legacy_tables.cpp
  src/iwork/iwork_tables.cpp
  src/option_rejection.cpp
  src/model_pass_report.cpp
  src/service_health.cpp
  src/service_identity.cpp
  src/structure_validation.cpp
  src/document_parser_service.cpp
  src/parser_service/chunk_rpcs.cpp
  src/parser_service/rpc_support.cpp
  src/parser_service/task_rpcs.cpp
  src/document_streaming_service.cpp
  src/streaming/document_stream_cv.cpp
  src/streaming/document_stream_finish.cpp
  src/streaming/document_stream_legs.cpp
  src/streaming/document_stream_pdf_route.cpp
  src/streaming/document_stream_plan.cpp
  src/streaming/document_stream_post.cpp
  src/streaming/document_stream_reactor.cpp
  src/streaming/document_stream_upload.cpp
  src/streaming/source_stream_reactor.cpp
  src/streaming/stream_support.cpp
  src/office_collector.cpp
  src/document_passwords.cpp
  src/office_cv_enrichment.cpp
  src/office_known_pictures.cpp
  src/figure_classifier.cpp
  src/document_assembly.cpp
  src/assembly_floats.cpp
  src/line_joiner.cpp
  src/list_marker.cpp
  src/assembly_blocks.cpp
  src/assembly_headings.cpp
  src/assembly_table_data.cpp
  src/confidence.cpp
  src/in_memory_document.cpp
  src/consensus_page_source.cpp
  src/remote_page_source.cpp
  src/remote_page_source/page_source_raster.cpp
  src/remote_page_source/page_source_session.cpp
  src/remote_page_source/page_source_text.cpp
  src/remote_page_source/parse_stream_session.cpp
  src/raster_adopt.cpp
  src/pdf_page_frame.cpp
  src/pdf_form_widgets.cpp
  src/pdf_catalog.cpp
  src/letter_places.cpp
  src/linked_letters.cpp
  src/pdf_links.cpp
  src/pdf_backend_trailer.cpp
  src/ocr_engine.cpp
  src/ocr_lone_glyph.cpp
  src/check_box_mark.cpp
  src/unmapped_characters.cpp
  src/layout_decode.cpp
  src/layout_engine.cpp
  src/code_formula_crops.cpp
  src/ocr_image_regions.cpp
  src/ocr_rect_render.cpp
  src/page_previews.cpp
  src/page_source_watch.cpp
  src/page_projection.cpp
  src/stream_delta.cpp
  src/host_memory_gate.cpp
  src/page_layer_route.cpp
  src/page_scheduler.cpp
  src/prometheus_metrics.cpp
  src/placement_metrics.cpp
  src/reading_order.cpp
  src/region_geometry.cpp
  src/pdf_printed_rules.cpp
  src/printed_rules.cpp
  src/ruled_table.cpp
  src/ruled_table_guards.cpp
  src/ruled_table_lattice.cpp
  src/table_column_anchor.cpp
  src/table_structure.cpp
  src/table_structure_engine.cpp
  src/targets/bundle.cpp
  src/targets/s3_client.cpp
  src/targets/s3_uploader.cpp
  src/targets/sigv4.cpp
  src/targets/target_step.cpp
  src/targets/zip_writer.cpp
  src/text_geometry.cpp
  src/document_geometry.cpp
  src/document_reading_order.cpp
  src/heading_hierarchy.cpp
  src/heading_hierarchy/bookmark_levels.cpp
  src/heading_hierarchy/heading_levels.cpp
  src/heading_hierarchy/heading_numbering.cpp
  src/heading_numbering_lexicon.cpp
  src/paragraph_split.cpp)
target_include_directories(grparse_core PUBLIC include)
# The served version string is "grparse-<version>-<flavor>": the version is
# the project() line at the top of this file (the one place a release bumps,
# docs/RELEASING.md) and the flavor names the accelerator this build carries.
# PUBLIC so the contract test asserts the exact string the server serves;
# both change once per release or per flavor, so they never bust ccache.
target_compile_definitions(grparse_core
  PUBLIC GRPARSE_VERSION="${PROJECT_VERSION}"
         GRPARSE_ORT_PACKAGE_NAME="${GRPARSE_ORT_PACKAGE}")
# The parse identity's build field (Document.parse.build): SHA-256 over the
# path and SHA-256 of every file that can change what a parse produces, so
# two builds that carry the same unbumped version still tell apart. Taken
# when CMake configures, which every image build does from scratch; a dev
# tree that edits sources without reconfiguring keeps its old digest.
# The digest changes on every commit, so it is a define of one translation
# unit (src/service_identity.cpp, read through grparse::source_digest()) and
# never of the target: on the command line of every object it made each
# commit miss ccache on all of grparse_core and every test (#239).
include(cmake/SourceDigest.cmake)
grparse_source_digest(GRPARSE_SOURCE_DIGEST "${CMAKE_CURRENT_SOURCE_DIR}")
set_source_files_properties(src/service_identity.cpp PROPERTIES
  COMPILE_DEFINITIONS "GRPARSE_SOURCE_DIGEST=\"${GRPARSE_SOURCE_DIGEST}\"")
target_link_libraries(grparse_core
  # grparse_curl is PUBLIC for its link options alone: they belong to every
  # executable that ends up with both TLS stacks in its link closure.
  PUBLIC grparse_proto rapidocr Threads::Threads grparse_curl
  PRIVATE ZXing::ZXing yaml-cpp::yaml-cpp simdutf::simdutf miniz tokenizers_cpp grparse_flags)

add_executable(grparse-server src/main.cpp src/server_config.cpp)
target_link_libraries(grparse-server PRIVATE grparse_core grparse_flags grpc++_reflection)

add_executable(grparse-stream-client src/stream_pdf_client.cpp)
target_link_libraries(grparse-stream-client PRIVATE grparse_proto grparse_flags)

if(BUILD_TESTING)
  set(GRPARSE_TESTS
    barcode-decoder-test
    base64-test
    call-executor-test
    canonical-json-provenance-test
    canonical-json-test
    chunking-test
    chunk-hf-tokenizer-test
    chunk-hf-model-test
    hybrid-options-test
    collector-coordinator-test
    confidence-test
    confluence-storage-test
    docling-map-test
    document-assembly-test
    assembly-floats-test
    convert-options-test
    vlm-custom-options-test
    preset-enums-test
    selector-enums-test
    slim-2155-options-test
    form-field-keying-test
    asr-preset-test
    table-cell-offsets-test
    table-grid-shape-test
    track-schema-112-test
    track-schema-113-test
    media-overlay-cue-presence-test
    webvtt-parity-test
    dclx-archive-parity-test
    iwork-cell-values-test
    renderer-parity-518-test
    engine-model-config-wire-test
    docling-parity-golden-test
    document-collectors-test
    unlimited-ocr-test
    document-merge-test
    document-render-test
    document-repair-test
    structure-rules-test
    structure-repair-test
    arena-ref-test
    epub-book-test
    figure-classifier-test
    gdocs-renderer-test
    layout-decode-test
    layout-engine-test
    office-collector-test
    office-fallback-test
    image-bytes-e2e-test
    office-cv-enrichment-test
    office-page-memory-test
    ocr-shape-buckets-test
    ort-session-ep-test
    inference-model-test
    tensorrt-profiles-test
    tensorrt-engine-cache-test
    tensorrt-run-leases-test
    onnx-dim-names-test
    code-formula-crops-test
    ocr-image-regions-test
    ocr-rect-render-test
    page-previews-test
    time-limits-test
    page-projection-test
    stream-delta-test
    host-memory-gate-test
    page-scheduler-test
    pdf-source-test
    remote-pdf-source-test
    raster-adopt-test
    opencv-resize-test
    consensus-page-source-test
    prometheus-metrics-test
    raster-source-test
    reading-order-test
    ocr-lone-glyph-test
    check-box-mark-test
    unmapped-characters-test
    page-layer-route-test
    forced-recognition-test
    stream-steps-test
    pdf-source-unmapped-test
    assembly-blocks-test
    region-geometry-test
    resource-pool-test
    streaming-service-test
    table-structure-engine-test
    table-structure-test
    table-column-anchor-test
    ruled-table-test
    ruled-table-pass-test
    pdf-printed-rules-test
    targets-test
    text-geometry-test
    warc-stub-wire-test
    document-reading-order-test
    heading-hierarchy-test
    heading-numbering-keywords-test
    asr-keep-media-test
    asr-mlx-audio-test
    asr-audio-analysis-test
    list-marker-test
    input-format-test
    unparsed-input-test
    paragraph-split-test
    service-identity-test
    service-health-test
    ocr-box-rescue-test)
  foreach(test_name IN LISTS GRPARSE_TESTS)
    string(REPLACE "-" "_" test_source "${test_name}")
    add_executable(${test_name} "tests/${test_source}.cpp")
    target_link_libraries(${test_name} PRIVATE grparse_core grparse_flags)
    add_test(NAME ${test_name} COMMAND ${test_name})
  endforeach()
  # docling-serve 16713d5 EngineModelConfig, compiled beside gRParse's so the
  # wire test can compare tag to type and round-trip the bytes.
  set(SERVE_ENGINE_DIR "${CMAKE_CURRENT_BINARY_DIR}/serve_engine_model")
  file(MAKE_DIRECTORY "${SERVE_ENGINE_DIR}")
  add_custom_command(
    OUTPUT "${SERVE_ENGINE_DIR}/docling_serve_engine_model.pb.cc"
           "${SERVE_ENGINE_DIR}/docling_serve_engine_model.pb.h"
    COMMAND $<TARGET_FILE:protoc>
    ARGS --proto_path=${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures
         --proto_path=${protobuf_SOURCE_DIR}/src
         --cpp_out=${SERVE_ENGINE_DIR}
         ${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/docling_serve_engine_model.proto
    DEPENDS tests/fixtures/docling_serve_engine_model.proto protoc
    VERBATIM)
  add_library(grparse_serve_engine_fixture STATIC
    "${SERVE_ENGINE_DIR}/docling_serve_engine_model.pb.cc")
  target_include_directories(grparse_serve_engine_fixture PUBLIC "${SERVE_ENGINE_DIR}")
  target_link_libraries(grparse_serve_engine_fixture PUBLIC grparse_proto)
  target_link_libraries(engine-model-config-wire-test PRIVATE grparse_serve_engine_fixture)
  target_include_directories(engine-model-config-wire-test PRIVATE "${SERVE_ENGINE_DIR}")
  # The identity test compares source_digest() with the configure-time value
  # under another name, so GRPARSE_SOURCE_DIGEST stays on one command line.
  set_source_files_properties(tests/service_identity_test.cpp PROPERTIES
    COMPILE_DEFINITIONS "GRPARSE_STAMPED_DIGEST=\"${GRPARSE_SOURCE_DIGEST}\"")
  # The digest function itself, over scratch trees: stable for one tree,
  # moved by any identity source (cmake/SourceDigest.cmake, #239).
  add_test(NAME source-digest-script
    COMMAND ${CMAKE_COMMAND} -DGRPARSE_SOURCE_ROOT=${CMAKE_SOURCE_DIR}
      -DSCRATCH=${CMAKE_CURRENT_BINARY_DIR}/source-digest-test
      -P ${CMAKE_SOURCE_DIR}/tests/source_digest_test.cmake)
  set_tests_properties(source-digest-script PROPERTIES TIMEOUT 60 LABELS grparse)
  # The YAML export test loads its output back to check the scalar tags.
  target_link_libraries(document-render-test PRIVATE yaml-cpp::yaml-cpp)
  target_link_libraries(iwork-cell-values-test PRIVATE miniz)
  # The unparsed-input cases gzip their MediaWiki exports with miniz.
  target_link_libraries(unparsed-input-test PRIVATE miniz)
  # The image builds stage the runtime library closure with
  # scripts/stage-runtime-closure.sh (the runtime bases carry nothing but
  # glibc). Its own check runs with the suite, so a build stage whose ldd
  # walk would ship an incomplete closure fails at ctest, before staging.
  add_test(NAME stage-runtime-closure-script
    COMMAND sh ${CMAKE_SOURCE_DIR}/scripts/test/stage-runtime-closure-test.sh)
  set_tests_properties(stage-runtime-closure-script PROPERTIES TIMEOUT 120 LABELS grparse)
  # The CUDA GPU placement receipt (scripts/test/gpu-placement-cuda-test.sh,
  # stack suite gpu-placement-cuda) run against a fake docker: its own checks
  # are tested in every build, where there is no GPU.
  add_test(NAME gpu-placement-cuda-script
    COMMAND bash ${CMAKE_SOURCE_DIR}/scripts/test/gpu-placement-cuda-selftest.sh)
  set_tests_properties(gpu-placement-cuda-script PROPERTIES TIMEOUT 300 LABELS grparse)
  # Every service of compose.stack.yaml restarts after a crash or a reboot,
  # and the one-shot model loader does not (scripts/test/stack-restart-policy-test.sh).
  add_test(NAME stack-restart-policy
    COMMAND bash ${CMAKE_SOURCE_DIR}/scripts/test/stack-restart-policy-test.sh)
  set_tests_properties(stack-restart-policy PROPERTIES TIMEOUT 60 LABELS grparse)
  # compose.stack.embeddings.yaml requires a named embedding backend (#395,
  # scripts/test/stack-embeddings-backend-test.sh).
  add_test(NAME stack-embeddings-backend
    COMMAND bash ${CMAKE_SOURCE_DIR}/scripts/test/stack-embeddings-backend-test.sh)
  set_tests_properties(stack-embeddings-backend PROPERTIES TIMEOUT 60 LABELS grparse)
  # grpc-asr asks for the same device as gRParse in the CUDA, cpu and
  # openvino variants of the stack (scripts/test/stack-asr-device-test.sh).
  add_test(NAME stack-asr-device
    COMMAND bash ${CMAKE_SOURCE_DIR}/scripts/test/stack-asr-device-test.sh)
  set_tests_properties(stack-asr-device PROPERTIES TIMEOUT 60 LABELS grparse)
  # The checker every image build runs after ctest, over synthetic JUnit
  # files: a skip outside the allowed tiers fails it (scripts/check-skips.sh).
  add_test(NAME check-skips-script
    COMMAND sh ${CMAKE_SOURCE_DIR}/scripts/test/check-skips-test.sh)
  set_tests_properties(check-skips-script PROPERTIES TIMEOUT 60 LABELS grparse)
  # Opt-in oracle battery (eval/README.md): skips (77) unless GRPARSE_TARGET,
  # VLM_ENDPOINT and EVAL_CORPUS are set in the environment, so a green
  # build never claims it ran.
  find_package(Python3 COMPONENTS Interpreter)
  if(Python3_Interpreter_FOUND)
    add_test(NAME vlm-oracle-eval
      COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/eval/compare_vlm.py)
    set_tests_properties(vlm-oracle-eval PROPERTIES SKIP_RETURN_CODE 77 LABELS eval)
    # Structural scorecard (eval/README.md): scores a running gRParse at
    # GRPARSE_TARGET against eval/scorecard/baseline; skips (77) when the
    # service is unreachable or grpcio is absent, fails (1) on a regression.
    add_test(NAME structural-scorecard
      COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/eval/scorecard/run.py
      WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(structural-scorecard PROPERTIES SKIP_RETURN_CODE 77 LABELS eval)
  endif()
  # Development utility for the canonical JSON validation harness
  # (scripts/validate_canonical_json.py): Document in, canonical JSON out.
  # Built with the tests, never installed or staged into images.
  add_executable(grparse-canonical-json-tool tests/canonical_json_tool.cpp)
  target_link_libraries(grparse-canonical-json-tool PRIVATE grparse_core grparse_flags)
  # Development utility for the Markdown validation harness
  # (scripts/validate_markdown.py): Document in, Markdown out.  Built with the
  # tests, never installed or staged into images.
  add_executable(grparse-markdown-tool tests/markdown_tool.cpp)
  target_link_libraries(grparse-markdown-tool PRIVATE grparse_core grparse_flags)
  # Development utility for layout measurement: a document in, per-page
  # detections, label counts, and device timings out on whichever execution
  # provider the environment selects.  Built with the tests, never installed
  # or staged into images.
  add_executable(grparse-layout-tool tests/layout_tool.cpp)
  target_include_directories(grparse-layout-tool PRIVATE compat)
  target_link_libraries(grparse-layout-tool PRIVATE grparse_core grparse_ort_ep grparse_flags)
  # The umbrella target is what image builds compile.  Building it (instead of
  # naming test binaries in each Dockerfile) means a test added here can never
  # be silently absent from an image's ctest run ("Not Run" failures).
  add_custom_target(grparse-tests DEPENDS ${GRPARSE_TESTS})
  # The scheduler and streaming tests exercise multi-worker paths; keep their
  # ceiling well above the ~1s they need so a stall fails instead of hanging CI.
  # The label keeps `ctest -L grparse` clear of tests registered by fetched
  # dependencies (re2 registers ~20 of its own).  The ceiling is a cache
  # variable because emulated multi-arch image builds (arm64 under QEMU) run
  # the same suite one to two orders of magnitude slower than native.
  set(GRPARSE_TEST_TIMEOUT 120 CACHE STRING
    "Per-test ctest timeout in seconds for the grparse suite")
  set_tests_properties(${GRPARSE_TESTS} PROPERTIES
    TIMEOUT ${GRPARSE_TEST_TIMEOUT} LABELS grparse)
  set_tests_properties(docling-parity-golden-test PROPERTIES
    ENVIRONMENT "GRPARSE_SOURCE_ROOT=${CMAKE_CURRENT_SOURCE_DIR}")
  # The layout golden needs the real model file; without it the test skips
  # (exit 77) so environments that never download models stay green while any
  # environment with models proves the decode against the reference output.
  # GRPARSE_TEST_REQUIRE_MODELS=1 in the environment turns that skip into a
  # failure; the CI cpu-image job provides the models and sets it.
  set_tests_properties(figure-classifier-test layout-engine-test table-structure-engine-test PROPERTIES
    SKIP_RETURN_CODE 77
    ENVIRONMENT
      "GRPARSE_TEST_MODELS_DIR=${CMAKE_CURRENT_SOURCE_DIR}/models;GRPARSE_TEST_DATA_DIR=${CMAKE_CURRENT_SOURCE_DIR}/tests/data")
  # Same gate for the hf/1 chunk tokenizer's real-model tier: the fixture
  # tier (chunk-hf-tokenizer-test) always runs against the tiny committed
  # tokenizer.json; the model tier skips without a deployment's
  # models/chunk/tokenizer.json.
  set_tests_properties(chunk-hf-model-test PROPERTIES
    SKIP_RETURN_CODE 77
    ENVIRONMENT
      "GRPARSE_TEST_MODELS_DIR=${CMAKE_CURRENT_SOURCE_DIR}/models;GRPARSE_TEST_DATA_DIR=${CMAKE_CURRENT_SOURCE_DIR}/tests/data")
  set_tests_properties(chunk-hf-tokenizer-test hybrid-options-test streaming-service-test PROPERTIES
    ENVIRONMENT "GRPARSE_TEST_DATA_DIR=${CMAKE_CURRENT_SOURCE_DIR}/tests/data")
  # ZXing is compiled in, so the barcode tests never skip; they only need the
  # committed QR fixture.  The scheduler test loads the same fixture to prove
  # the class-triggered decode end to end, and the office enrichment test
  # runs it through a fake detector to prove the hybrid leg without models.
  set_tests_properties(barcode-decoder-test page-scheduler-test office-cv-enrichment-test PROPERTIES
    ENVIRONMENT "GRPARSE_TEST_DATA_DIR=${CMAKE_CURRENT_SOURCE_DIR}/tests/data")
endif()

install(TARGETS grparse-server grparse-stream-client RUNTIME DESTINATION bin)

# ---- data plane: content sniffing and data-change counters ------------------
# Appended as one block: the sources join grparse_core and the tests join the
# grparse suite with the same timeout and label as the list above. The
# sniffer test reads the scorecard corpus when it is present, so a signature
# the synthetic cases model wrongly fails against the real fixtures.
target_sources(grparse_core PRIVATE
  src/content_sniff.cpp
  src/data_totals.cpp)
if(BUILD_TESTING)
  set(GRPARSE_DATA_TESTS content-sniff-test unary-response-cap-test)
  foreach(test_name IN LISTS GRPARSE_DATA_TESTS)
    string(REPLACE "-" "_" test_source "${test_name}")
    add_executable(${test_name} "tests/${test_source}.cpp")
    target_link_libraries(${test_name} PRIVATE grparse_core grparse_flags)
    add_test(NAME ${test_name} COMMAND ${test_name})
  endforeach()
  add_dependencies(grparse-tests ${GRPARSE_DATA_TESTS})
  set_tests_properties(${GRPARSE_DATA_TESTS} PROPERTIES
    TIMEOUT ${GRPARSE_TEST_TIMEOUT} LABELS grparse)
  # The fuzz regressions tier replays the inputs the fuzzers found
  # (fuzz/regressions/), under the fuzzers' heap budget.
  set_tests_properties(content-sniff-test PROPERTIES
    ENVIRONMENT "GRPARSE_TEST_CORPUS_DIR=${CMAKE_CURRENT_SOURCE_DIR}/tests/golden/corpus;GRPARSE_FUZZ_REGRESSIONS_DIR=${CMAKE_CURRENT_SOURCE_DIR}/fuzz/regressions")
  # The response cap's setting lives in the server's own source, not the
  # library, like the rest of the startup configuration.
  target_sources(unary-response-cap-test PRIVATE src/server_config.cpp)
  target_include_directories(unary-response-cap-test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
endif()

# ---- anti-drift battery: determinism, idempotence, data contracts ----------
# Appended as one block, like the data plane above: these tests own no
# sources of their own, they pin what the modules already built must keep
# producing. Split by module so no single file grows into a catch-all.
if(BUILD_TESTING)
  set(GRPARSE_DRIFT_TESTS
    assembly-determinism-test
    geometry-order-determinism-test
    repair-idempotence-test
    data-contract-map-test
    data-contract-origin-test)
  foreach(test_name IN LISTS GRPARSE_DRIFT_TESTS)
    string(REPLACE "-" "_" test_source "${test_name}")
    add_executable(${test_name} "tests/${test_source}.cpp")
    target_link_libraries(${test_name} PRIVATE grparse_core grparse_flags)
    add_test(NAME ${test_name} COMMAND ${test_name})
  endforeach()
  add_dependencies(grparse-tests ${GRPARSE_DRIFT_TESTS})
  set_tests_properties(${GRPARSE_DRIFT_TESTS} PROPERTIES
    TIMEOUT ${GRPARSE_TEST_TIMEOUT} LABELS grparse)
endif()

include(cmake/Enrichment.cmake)

include(cmake/Storage.cmake)

include(cmake/VlmConvert.cmake)

include(cmake/LightonOcr.cmake)

# ---- orientation recovery: turned scans re-read upright -----------------------
# Appended as one block, like the data plane above: the source joins
# grparse_core and the test joins the grparse suite with the same timeout and
# label.  The test drives the recovery with a fake recognizer (no models).
target_sources(grparse_core PRIVATE
  src/orientation_recovery.cpp)
if(BUILD_TESTING)
  set(GRPARSE_ORIENTATION_TESTS orientation-recovery-test)
  foreach(test_name IN LISTS GRPARSE_ORIENTATION_TESTS)
    string(REPLACE "-" "_" test_source "${test_name}")
    add_executable(${test_name} "tests/${test_source}.cpp")
    target_link_libraries(${test_name} PRIVATE grparse_core grparse_flags)
    add_test(NAME ${test_name} COMMAND ${test_name})
  endforeach()
  add_dependencies(grparse-tests ${GRPARSE_ORIENTATION_TESTS})
  set_tests_properties(${GRPARSE_ORIENTATION_TESTS} PROPERTIES
    TIMEOUT ${GRPARSE_TEST_TIMEOUT} LABELS grparse)
endif()

# ---- S3 corpus eval findings: regression tests per module -------------------
# Appended as one block, like the batteries above. Each test reproduces one
# finding of eval/s3 (the bucket-driven shape battery) from a hand-built
# collector stream or document and pins the fix: value fields attributed
# whole by the merge, line-addressed provenance and page destinations in the
# integrity walk, the sheet fold's empty-sheet, formula-header and
# header-band shapes,
# routing by bytes for names that say nothing, the mimetype ladder's
# generic-text rule, a failed leg's status text, and the collector channels'
# message limits. They own no sources.
if(BUILD_TESTING)
  set(GRPARSE_S3_EVAL_TESTS
    document-merge-value-fields-test
    docling-integrity-destinations-test
    docling-map-sheet-shape-test
    sheet-header-band-test
    workbook-cells-test
    cell-pictures-test
    docling-map-trailing-pictures-test
    office-text-lists-test
    office-text-runs-test
    docling-map-office-layout-test
    office-formula-item-test
    office-formula-latex-test
    office-formula-signs-test
    office-formula-structure-test
    collector-route-by-bytes-test
    content-sniff-precedence-test
    document-collectors-status-test
    collector-channel-limits-test)
  foreach(test_name IN LISTS GRPARSE_S3_EVAL_TESTS)
    string(REPLACE "-" "_" test_source "${test_name}")
    add_executable(${test_name} "tests/${test_source}.cpp")
    target_link_libraries(${test_name} PRIVATE grparse_core grparse_flags)
    add_test(NAME ${test_name} COMMAND ${test_name})
  endforeach()
  add_dependencies(grparse-tests ${GRPARSE_S3_EVAL_TESTS})
  set_tests_properties(${GRPARSE_S3_EVAL_TESTS} PROPERTIES
    TIMEOUT ${GRPARSE_TEST_TIMEOUT} LABELS grparse)
endif()

# ---- unit coverage: geometry, render seams, per-renderer exports -----------
# Appended as one block, like the batteries above. These tests own no sources
# of their own; they cover units that had none (document geometry, display
# width, the load-time normalizations, the target step, the renderer seams),
# give each export renderer a file of its own, pin the mimetype ladder rung by
# rung for the sniffer rewrite, and hold every renderer to being a pure
# function of the document it is handed. tests/support/check.h carries the
# assertion and main() helpers the whole suite shares, so the tests directory
# joins the include path of every test target registered above.
if(BUILD_TESTING)
  set(GRPARSE_UNIT_TESTS
    content-sniff-ladder-test
    display-width-test
    doclang-renderer-test
    doctags-renderer-test
    document-geometry-test
    html-renderer-test
    image-ref-test
    json-key-order-test
    json-reader-test
    latex-renderer-test
    markdown-renderer-test
    mediawiki-input-test
    load-normalization-test
    pdf-form-widgets-test
    pdf-catalog-test
    pdf-links-test
    render-determinism-test
    render-map-order-test
    renderer-base-test
    server-config-test
    structured-data-test
    target-step-test
    vtt-renderer-test
    extraction-contract-test
    warning-test)
  foreach(test_name IN LISTS GRPARSE_UNIT_TESTS)
    string(REPLACE "-" "_" test_source "${test_name}")
    add_executable(${test_name} "tests/${test_source}.cpp")
    target_link_libraries(${test_name} PRIVATE grparse_core grparse_flags)
    add_test(NAME ${test_name} COMMAND ${test_name})
  endforeach()
  add_dependencies(grparse-tests ${GRPARSE_UNIT_TESTS})
  set_tests_properties(${GRPARSE_UNIT_TESTS} PROPERTIES
    TIMEOUT ${GRPARSE_TEST_TIMEOUT} LABELS grparse)
  # The DocLang archive cases read the packed members back with miniz's
  # ZIP reader.
  target_link_libraries(doclang-renderer-test PRIVATE miniz)
  # The MediaWiki probe cases compress their gzip inputs with miniz.
  target_link_libraries(mediawiki-input-test PRIVATE miniz)
  # The startup report lives in the server's own source, not the library.
  target_sources(server-config-test PRIVATE src/server_config.cpp)
  target_include_directories(server-config-test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
  # The shared test helpers are reached as "support/check.h" from any test
  # source, whatever subdirectory it sits in.
  foreach(test_name IN LISTS GRPARSE_TESTS GRPARSE_DATA_TESTS GRPARSE_DRIFT_TESTS
                            GRPARSE_CHART_TESTS GRPARSE_ORIENTATION_TESTS
                            GRPARSE_S3_EVAL_TESTS GRPARSE_UNIT_TESTS GRPARSE_VLM_TESTS)
    target_include_directories(${test_name} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/tests")
  endforeach()
endif()

# ---- performance regression tier (#251) --------------------------------------
# grparse-bench times seven cases over fixed fixtures, in memory or in the
# repository (nothing to download, no network), and compares them with
# tests/bench/baseline.textproto, a typed BenchBaseline in a test-only proto
# read with TextFormat, like the storage fixture's config (cmake/Storage.cmake).
# It carries the `bench` tier label (cmake/TestTiers.cmake), so the image builds
# compile it with grparse-tests but never run it; it skips (77) unless GRPARSE_BENCH_ENFORCE=1, which the
# nightly sets, turns a case slower than baseline x 1.5 into a failure.
# bench-baseline-test is a unit test: the baseline parses and names every
# case. The source tree's path is a define of those two translation units
# only, so --record knows which file to rewrite.
if(BUILD_TESTING)
  set(BENCH_PROTO_DIR "${CMAKE_CURRENT_BINARY_DIR}/bench_proto")
  file(MAKE_DIRECTORY "${BENCH_PROTO_DIR}")
  add_custom_command(
    OUTPUT "${BENCH_PROTO_DIR}/bench_baseline.pb.cc" "${BENCH_PROTO_DIR}/bench_baseline.pb.h"
    COMMAND $<TARGET_FILE:protoc>
    ARGS --proto_path=${CMAKE_CURRENT_SOURCE_DIR}/tests/bench
         --proto_path=${protobuf_SOURCE_DIR}/src
         --cpp_out=${BENCH_PROTO_DIR}
         ${CMAKE_CURRENT_SOURCE_DIR}/tests/bench/bench_baseline.proto
    DEPENDS tests/bench/bench_baseline.proto protoc
    VERBATIM)
  add_library(grparse_bench_baseline STATIC "${BENCH_PROTO_DIR}/bench_baseline.pb.cc")
  target_include_directories(grparse_bench_baseline PUBLIC "${BENCH_PROTO_DIR}")
  target_link_libraries(grparse_bench_baseline PUBLIC grparse_proto)
  set_source_files_properties(tests/bench/grparse_bench.cpp tests/bench/bench_baseline_test.cpp
    PROPERTIES COMPILE_DEFINITIONS "GRPARSE_BENCH_SOURCE_DIR=\"${CMAKE_CURRENT_SOURCE_DIR}\"")
  add_executable(grparse-bench tests/bench/grparse_bench.cpp)
  target_link_libraries(grparse-bench PRIVATE grparse_core grparse_bench_baseline grparse_flags)
  add_executable(bench-baseline-test tests/bench/bench_baseline_test.cpp)
  target_link_libraries(bench-baseline-test PRIVATE grparse_bench_baseline grparse_flags)
  foreach(target_name grparse-bench bench-baseline-test)
    target_include_directories(${target_name} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/tests")
    add_test(NAME ${target_name} COMMAND ${target_name})
  endforeach()
  add_dependencies(grparse-tests grparse-bench bench-baseline-test)
  # Serial, so a parallel ctest run does not time the cases against each
  # other; the issue's budget is under 60 s on the self-hosted runner.
  set_tests_properties(grparse-bench PROPERTIES
    LABELS grparse SKIP_RETURN_CODE 77 RUN_SERIAL TRUE TIMEOUT 300)
  set_tests_properties(bench-baseline-test PROPERTIES
    LABELS grparse TIMEOUT ${GRPARSE_TEST_TIMEOUT})
endif()

include(cmake/Chunking.cmake)
include(cmake/Embeddings.cmake)
include(cmake/Turboembed.cmake)
include(cmake/LevelZero.cmake)
include(cmake/TensorRt.cmake)
include(cmake/FormKeying.cmake)
include(cmake/FormKeyingFold.cmake)
include(cmake/GoldenCorpus.cmake)

include(cmake/RepositoryTarget.cmake)

include(cmake/TestCases.cmake)

include(cmake/KnownLeaks.cmake)

# Tier labels for every test above, the compose-stack suites, and the
# check that keeps each test in exactly one tier (#244).
include(cmake/TestTiers.cmake)
