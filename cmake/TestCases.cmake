# The tests that are more than a file. Each <name>_test.cpp holds main() and
# runs the cases of the files listed here; registering the test stays with the
# rest of its kind, and one executable is still one test.
if(NOT BUILD_TESTING)
  return()
endif()

# A case in a file of its own is no unused function when nobody runs it, so
# the compiler says nothing. The objects do, and CheckTestCases.cmake reads
# them before a split test is linked. A file that is not listed is not even
# compiled, so the list has to have every .cpp file of the directory, less
# what an editor hides there.
function(grparse_split_test test_target)
  target_sources(${test_target} PRIVATE ${ARGN})
  list(GET ARGN 0 first_file)
  cmake_path(GET first_file PARENT_PATH directory)
  file(GLOB present LIST_DIRECTORIES false CONFIGURE_DEPENDS
    RELATIVE "${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/${directory}/[!.]*.cpp")
  set(listed ${ARGN})
  list(SORT listed)
  if(NOT listed STREQUAL present)
    message(FATAL_ERROR "${test_target} lists ${listed}\n"
      "and ${directory} holds ${present}")
  endif()
  set(check "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/CheckTestCases.cmake")
  set_property(TARGET ${test_target} APPEND PROPERTY LINK_DEPENDS "${check}")
  add_custom_command(TARGET ${test_target} PRE_LINK
    COMMAND ${CMAKE_COMMAND} "-DNM=${CMAKE_NM}"
      "-DOBJECTS=$<JOIN:$<TARGET_OBJECTS:${test_target}>,$<SEMICOLON>>"
      -P "${check}"
    VERBATIM)
endfunction()

grparse_split_test(canonical-json-test
  tests/canonical_json/document_cases.cpp
  tests/canonical_json/item_cases.cpp
  tests/canonical_json/value_cases.cpp)

grparse_split_test(chart-derender-test
  tests/chart_derender/candidate_cases.cpp
  tests/chart_derender/failure_cases.cpp
  tests/chart_derender/fold_cases.cpp)

grparse_split_test(chunking-test
  tests/chunking/hybrid_cases.cpp
  tests/chunking/item_cases.cpp
  tests/chunking/metadata_cases.cpp
  tests/chunking/walk_cases.cpp)

grparse_split_test(convert-options-test
  tests/convert_options/model_option_cases.cpp
  tests/convert_options/option_check_cases.cpp
  tests/convert_options/option_result_cases.cpp)

grparse_split_test(doclang-renderer-test
  tests/doclang_renderer/archive_cases.cpp
  tests/doclang_renderer/element_cases.cpp
  tests/doclang_renderer/nested_cases.cpp)

grparse_split_test(docling-map-test
  tests/docling_map/chart_data_cases.cpp
  tests/docling_map/chart_place_cases.cpp
  tests/docling_map/document_cases.cpp
  tests/docling_map/gap_cases.cpp
  tests/docling_map/integrity_cases.cpp
  tests/docling_map/page_cases.cpp
  tests/docling_map/picture_cases.cpp
  tests/docling_map/sheet_cases.cpp
  tests/docling_map/table_cases.cpp
  tests/docling_map/text_cases.cpp
  tests/docling_map/typed_value_cases.cpp)

grparse_split_test(document-assembly-test
  tests/document_assembly/float_assembly_cases.cpp
  tests/document_assembly/text_assembly_cases.cpp)

grparse_split_test(document-collectors-test
  tests/document_collectors/asr_cases.cpp
  tests/document_collectors/calamine_cases.cpp
  tests/document_collectors/calamine_fanout_cases.cpp
  tests/document_collectors/ebcdic_cases.cpp
  tests/document_collectors/email_cases.cpp
  tests/document_collectors/epub_cases.cpp
  tests/document_collectors/fastwarc_cases.cpp
  tests/document_collectors/lol_html_cases.cpp
  tests/document_collectors/lol_html_fold_cases.cpp
  tests/document_collectors/pdf_cases.cpp
  tests/document_collectors/pdf_routing_cases.cpp
  tests/document_collectors/xml_cases.cpp)

grparse_split_test(document-render-test
  tests/document_render/grid_bound_cases.cpp
  tests/document_render/markdown_cases.cpp
  tests/document_render/markup_cases.cpp
  tests/document_render/structured_cases.cpp)

grparse_split_test(document-repair-test
  tests/document_repair/common.cpp
  tests/document_repair/continuation_cases.cpp
  tests/document_repair/furniture_cases.cpp
  tests/document_repair/hyphenation_cases.cpp)

grparse_split_test(pdf-links-test
  tests/pdf_links/cell_cases.cpp
  tests/pdf_links/line_cases.cpp)

grparse_split_test(remote-pdf-source-test
  tests/remote_pdf_source/page_cases.cpp
  tests/remote_pdf_source/password_cases.cpp
  tests/remote_pdf_source/raster_cases.cpp
  tests/remote_pdf_source/stream_cases.cpp
  tests/remote_pdf_source/upload_cases.cpp)

grparse_split_test(repository-target-test
  tests/repository_target/refusal_cases.cpp
  tests/repository_target/save_cases.cpp)

grparse_split_test(streaming-service-test
  tests/streaming_service/chunk_cases.cpp
  tests/streaming_service/collector_leg_cases.cpp
  tests/streaming_service/common.cpp
  tests/streaming_service/enrichment_cases.cpp
  tests/streaming_service/large_document_cases.cpp
  tests/streaming_service/media_route_cases.cpp
  tests/streaming_service/model_pass_cases.cpp
  tests/streaming_service/page_stream_cases.cpp
  tests/streaming_service/pdf_fast_path_cases.cpp
  tests/streaming_service/pdf_route_cases.cpp
  tests/streaming_service/remote_source_cases.cpp
  tests/streaming_service/storage_format_cases.cpp
  tests/streaming_service/stream_capacity_cases.cpp
  tests/streaming_service/stream_document_cases.cpp
  tests/streaming_service/stream_parity_cases.cpp
  tests/streaming_service/stream_repair_cases.cpp
  tests/streaming_service/target_cases.cpp
  tests/streaming_service/task_cases.cpp
  tests/streaming_service/unary_cases.cpp
  tests/streaming_service/upload_cases.cpp
  tests/streaming_service/vlm_pipeline_cases.cpp)

grparse_split_test(targets-test
  tests/targets/bundle_cases.cpp
  tests/targets/object_store_cases.cpp)

grparse_split_test(vlm-convert-test
  tests/vlm_convert/limit_cases.cpp
  tests/vlm_convert/mapping_cases.cpp
  tests/vlm_convert/stream_cases.cpp)
