# The tests that are more than a file. Each <name>_test.cpp holds main() and
# runs the cases of the files listed here; registering the test stays with the
# rest of its kind, and one executable is still one test.
if(NOT BUILD_TESTING)
  return()
endif()

target_sources(canonical-json-test PRIVATE
  tests/canonical_json/document_cases.cpp
  tests/canonical_json/item_cases.cpp
  tests/canonical_json/value_cases.cpp)

target_sources(chart-derender-test PRIVATE
  tests/chart_derender/candidate_cases.cpp
  tests/chart_derender/failure_cases.cpp
  tests/chart_derender/fold_cases.cpp)

target_sources(chunking-test PRIVATE
  tests/chunking/hybrid_cases.cpp
  tests/chunking/item_cases.cpp
  tests/chunking/metadata_cases.cpp
  tests/chunking/walk_cases.cpp)

target_sources(convert-options-test PRIVATE
  tests/convert_options/model_option_cases.cpp
  tests/convert_options/option_check_cases.cpp
  tests/convert_options/option_result_cases.cpp)

target_sources(doclang-renderer-test PRIVATE
  tests/doclang_renderer/archive_cases.cpp
  tests/doclang_renderer/element_cases.cpp
  tests/doclang_renderer/nested_cases.cpp)

target_sources(docling-map-test PRIVATE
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

target_sources(document-assembly-test PRIVATE
  tests/document_assembly/float_assembly_cases.cpp
  tests/document_assembly/text_assembly_cases.cpp)

target_sources(document-collectors-test PRIVATE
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

target_sources(document-render-test PRIVATE
  tests/document_render/grid_bound_cases.cpp
  tests/document_render/markdown_cases.cpp
  tests/document_render/markup_cases.cpp
  tests/document_render/structured_cases.cpp)

target_sources(document-repair-test PRIVATE
  tests/document_repair/common.cpp
  tests/document_repair/continuation_cases.cpp
  tests/document_repair/furniture_cases.cpp
  tests/document_repair/hyphenation_cases.cpp)

target_sources(pdf-links-test PRIVATE
  tests/pdf_links/cell_cases.cpp
  tests/pdf_links/line_cases.cpp)

target_sources(remote-pdf-source-test PRIVATE
  tests/remote_pdf_source/page_cases.cpp
  tests/remote_pdf_source/password_cases.cpp
  tests/remote_pdf_source/raster_cases.cpp
  tests/remote_pdf_source/stream_cases.cpp
  tests/remote_pdf_source/upload_cases.cpp)

target_sources(repository-target-test PRIVATE
  tests/repository_target/refusal_cases.cpp
  tests/repository_target/save_cases.cpp)

target_sources(streaming-service-test PRIVATE
  tests/streaming_service/chunk_cases.cpp
  tests/streaming_service/collector_leg_cases.cpp
  tests/streaming_service/common.cpp
  tests/streaming_service/enrichment_cases.cpp
  tests/streaming_service/large_document_cases.cpp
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

target_sources(targets-test PRIVATE
  tests/targets/bundle_cases.cpp
  tests/targets/object_store_cases.cpp)

target_sources(vlm-convert-test PRIVATE
  tests/vlm_convert/limit_cases.cpp
  tests/vlm_convert/mapping_cases.cpp
  tests/vlm_convert/stream_cases.cpp)
